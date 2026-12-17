#include "driver.hpp"
#include "cohestra_lunatic_mock.hpp"

#include <array>
#include <optional>

using namespace CHI::Lunatic;
using namespace Cohestra;
using namespace LunaticTest;

namespace {

    void ForceFirstRetry(Driver<Config256>& driver, bool& force)
    {
        driver.node.GetEvents()->OnRequestAdmission.Register(
            Gravity::MakeListener<RequestAdmissionEvent>("retry-superset-force", 0,
                [&](RequestAdmissionEvent& event) {
                    if (force && event.request.source == 4 && event.request.txnId == 11 &&
                        event.request.allowRetry)
                    {
                        force = false;
                        event.RequestRetry();
                    }
                }));
    }

    void CompleteRead(Driver<Config256>& driver, NodeId source, TransactionId txnId)
    {
        for (size_t beat = 0; beat < 2; ++beat)
        {
            const auto data = driver.NextDAT(::CHI::Eb::Opcodes::DAT::CompData);
            LUNATIC_CHECK(data.TgtID() == source);
            LUNATIC_CHECK(data.TxnID() == txnId);
            LUNATIC_CHECK(data.DataID() == beat * 2);
        }
    }

    void ReturnCredit(Driver<Config256>& driver, NodeId source, uint8_t pCrdType)
    {
        Driver<Config256>::REQ request{};
        request.SrcID() = source;
        request.TgtID() = driver.node.GetNodeId();
        request.Opcode() = ::CHI::Eb::Opcodes::REQ::PCrdReturn;
        request.PCrdType() = pCrdType;
        LUNATIC_CHECK(driver.node.PushRXREQ(request));
    }

    void RunBufferedOrDedicatedCase(RetryModeKind mode, bool dedicated)
    {
        Options options;
        options.transactionLimit = 4;
        options.strategy.retryMode = mode;
        if (dedicated)
        {
            options.structure.classes.enabled = true;
            options.structure.classes.maximum.fill(4);
            options.structure.classes.dedicated[3] = 1;
        }
        Driver<Config256> driver(options);
        bool force = true;
        ForceFirstRetry(driver, force);

        LUNATIC_CHECK(driver.node.PushRXREQ(
            driver.Request(::CHI::Eb::Opcodes::REQ::ReadNoSnp, 4, 11, 0x10000)));
        const auto retry = driver.NextRSP(::CHI::Eb::Opcodes::RSP::RetryAck);
        LUNATIC_CHECK(retry.TgtID() == 4);
        LUNATIC_CHECK(force == false);

        LUNATIC_CHECK(driver.node.PushRXREQ(
            driver.Request(::CHI::Eb::Opcodes::REQ::ReadNoSnp, 5, 12, 0x20000)));
        CompleteRead(driver, 5, 12);

        const auto grant = driver.NextRSP(::CHI::Eb::Opcodes::RSP::PCrdGrant);
        LUNATIC_CHECK(grant.TgtID() == 4);
        ReturnCredit(driver, 4, grant.PCrdType());
        driver.Quiesce();

        const auto& pmu = driver.node.GetPerformanceCounters();
        LUNATIC_CHECK(pmu.admittedTransactions == 1);
        LUNATIC_CHECK(pmu.retiredTransactions == 1);
        LUNATIC_CHECK(pmu.creditedResends == 0);
        LUNATIC_CHECK(pmu.returnedCredits == 1);
        LUNATIC_CHECK(driver.node.ValidateInvariants());
    }

    Cohestra::CHI::REQFlit ModelRead(NodeId source, TransactionId txnId, uint64_t address)
    {
        Cohestra::CHI::REQFlit request{};
        request.SrcID() = source;
        request.TgtID() = 0;
        request.TxnID() = txnId;
        request.Opcode() = ::CHI::Eb::Opcodes::REQ::ReadNoSnp;
        request.Size() = 6;
        request.Addr() = address;
        request.AllowRetry() = 1;
        return request;
    }

    Cohestra::CHI::REQFlit ModelCreditReturn(NodeId source, uint8_t pCrdType)
    {
        Cohestra::CHI::REQFlit request{};
        request.SrcID() = source;
        request.TgtID() = 0;
        request.Opcode() = ::CHI::Eb::Opcodes::REQ::PCrdReturn;
        request.PCrdType() = pCrdType;
        return request;
    }

    void RunModelRecovery(RetryModeKind mode)
    {
        FakeCHIToRNInterface transport({ 0, 1, 2 });
        transport.outputLimit = 1;
        LunaticModel::Configuration configuration;
        configuration.homeNodeId = 0;
        configuration.rnPorts = { { 0, 1 }, { 1, 2 }, { 2, 3 } };
        configuration.options.inputQueueLimit = 1;
        configuration.options.outputQueueLimit = 1;
        configuration.options.transactionLimit = 1;
        configuration.options.structure.retrySourceLimit = 1;
        configuration.options.strategy.retryMode = mode;
        configuration.options.tagLatency = 1;
        configuration.options.dataLatency = 1;
        configuration.options.memoryLatency = 1;
        LunaticModel model(transport, configuration);

        std::array<std::optional<uint8_t>, 3> acknowledgments;
        std::array<std::optional<uint8_t>, 3> grants;
        std::array<size_t, 3> beats{};
        auto service = [&]() {
            for (size_t port = 0; port < 3; ++port)
            {
                while (const auto response = transport.TakeRSP(port))
                {
                    if (response->Opcode() == ::CHI::Eb::Opcodes::RSP::RetryAck)
                        acknowledgments[port] = response->PCrdType();
                    else
                    {
                        LUNATIC_CHECK(response->Opcode() == ::CHI::Eb::Opcodes::RSP::PCrdGrant);
                        grants[port] = response->PCrdType();
                    }
                }
                while (const auto data = transport.TakeDAT(port))
                {
                    LUNATIC_CHECK(data->Opcode() == ::CHI::Eb::Opcodes::DAT::CompData);
                    LUNATIC_CHECK(data->TgtID() == port + 1);
                    LUNATIC_CHECK(data->DataID() == beats[port] * 2);
                    ++beats[port];
                    LUNATIC_CHECK(beats[port] <= 2);
                }
                LUNATIC_CHECK(!transport.TakeSNP(port));
            }
        };

        uint64_t time = 2;
        auto step = [&]() {
            model.Tick(time);
            time += 2;
            service();
        };

        transport.InjectREQ(0, ModelRead(1, 1, 0x10000));
        step();
        transport.InjectREQ(1, ModelRead(2, 2, 0x20000));
        for (size_t count = 0; count < 128 && !(acknowledgments[1] && grants[1]); ++count)
            step();
        LUNATIC_CHECK(acknowledgments[1] && grants[1]);

        transport.InjectREQ(2, ModelRead(3, 3, 0x30000));
        step();
        LUNATIC_CHECK(!model.IsDrained());

        auto resend = ModelRead(2, 22, 0x20000);
        resend.AllowRetry() = 0;
        resend.PCrdType() = *grants[1];
        transport.InjectREQ(1, resend);

        bool returned = false;
        for (size_t count = 0; count < 256 && !returned; ++count)
        {
            step();
            if (acknowledgments[2] && grants[2])
            {
                transport.InjectREQ(2, ModelCreditReturn(3, *grants[2]));
                returned = true;
            }
        }
        LUNATIC_CHECK(returned);
        for (size_t count = 0; count < 128 && !model.IsDrained(); ++count)
            step();

        LUNATIC_CHECK(model.Drain());
        LUNATIC_CHECK(model.Validate());
        LUNATIC_CHECK(!model.HasErrors());
        LUNATIC_CHECK(beats == (std::array<size_t, 3>{ 2, 2, 0 }));
        const auto& pmu = model.GetNode().GetPerformanceCounters();
        LUNATIC_CHECK(pmu.acceptedRXREQ == 5);
        LUNATIC_CHECK(pmu.admittedTransactions == 2);
        LUNATIC_CHECK(pmu.retiredTransactions == 2);
        LUNATIC_CHECK(pmu.creditedResends == 1);
        LUNATIC_CHECK(pmu.returnedCredits == 1);
    }

}

LUNATIC_TEST(Stage6RetrySupersetConfigurationAndProfiles)
{
    Options options;
    LUNATIC_CHECK(options.strategy.retryMode == RetryModeKind::Buffered);
    LUNATIC_CHECK(options.structure.deferredRequestLimit == 1024);
    ValidateOptions(options);

    Options limited = options;
    limited.structure.retrySourceLimit = 1;
    limited.structure.deferredRequestLimit = 1023;
    LunaticTest::CheckThrows<std::invalid_argument>([&] { ValidateOptions(limited); });
    limited.structure.deferredRequestLimit = 1025;
    LunaticTest::CheckThrows<std::invalid_argument>([&] { ValidateOptions(limited); });
    limited.structure.deferredRequestLimit = 1024;
    ValidateOptions(limited);

    Options unlimited = options;
    unlimited.structure.deferredRequestLimit = 0;
    ValidateOptions(unlimited);

    Options disabled = limited;
    disabled.retryEnabled = false;
    disabled.structure.deferredRequestLimit = 0;
    ValidateOptions(disabled);

    LUNATIC_CHECK(MakeType3Options().strategy.retryMode == RetryModeKind::Buffered);
    LUNATIC_CHECK(MakeType7Options().strategy.retryMode == RetryModeKind::Immediate);
}

LUNATIC_TEST(Stage6RetryBufferedAdmitsIndependentRequest)
{
    RunBufferedOrDedicatedCase(RetryModeKind::Buffered, false);
}

LUNATIC_TEST(Stage6RetryImmediatePrioritizesPendingRetry)
{
    Options options;
    options.transactionLimit = 4;
    options.strategy.retryMode = RetryModeKind::Immediate;
    Driver<Config256> driver(options);
    bool force = true;
    ForceFirstRetry(driver, force);

    LUNATIC_CHECK(driver.node.PushRXREQ(
        driver.Request(::CHI::Eb::Opcodes::REQ::ReadNoSnp, 4, 11, 0x10000)));
    const auto firstRetry = driver.NextRSP(::CHI::Eb::Opcodes::RSP::RetryAck);
    LUNATIC_CHECK(firstRetry.TgtID() == 4);

    LUNATIC_CHECK(driver.node.PushRXREQ(
        driver.Request(::CHI::Eb::Opcodes::REQ::ReadNoSnp, 5, 12, 0x20000)));
    const auto secondRetry = driver.NextRSP(::CHI::Eb::Opcodes::RSP::RetryAck);
    LUNATIC_CHECK(secondRetry.TgtID() == 5);
    LUNATIC_CHECK(driver.node.GetPerformanceCounters().admittedTransactions == 0);

    for (size_t count = 0; count < 2; ++count)
    {
        const auto grant = driver.NextRSP(::CHI::Eb::Opcodes::RSP::PCrdGrant);
        ReturnCredit(driver, grant.TgtID(), grant.PCrdType());
    }
    driver.Quiesce();

    const auto& pmu = driver.node.GetPerformanceCounters();
    LUNATIC_CHECK(pmu.admittedTransactions == 0);
    LUNATIC_CHECK(pmu.retiredTransactions == 0);
    LUNATIC_CHECK(pmu.creditedResends == 0);
    LUNATIC_CHECK(pmu.returnedCredits == 2);
    LUNATIC_CHECK(driver.node.ValidateInvariants());
}

LUNATIC_TEST(Stage6RetryImmediateHonorsDedicatedException)
{
    RunBufferedOrDedicatedCase(RetryModeKind::Immediate, true);
}

LUNATIC_TEST(Stage9CohestraRetryBufferedFallbackRecovery)
{
    RunModelRecovery(RetryModeKind::Buffered);
}

LUNATIC_TEST(Stage9CohestraRetryImmediateFallbackRecovery)
{
    RunModelRecovery(RetryModeKind::Immediate);
}
