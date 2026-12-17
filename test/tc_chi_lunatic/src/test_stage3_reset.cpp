#include "driver.hpp"

#include <array>

using namespace CHI::Lunatic;
using namespace LunaticTest;

namespace {

    void CheckResetState(Driver<Config256>& driver)
    {
        driver.node.Reset();
        driver.now = 0;
        LUNATIC_CHECK(driver.node.GetTime() == 0);
        LUNATIC_CHECK(!driver.node.HasInflight());
        LUNATIC_CHECK(driver.node.GetErrors().empty());
        LUNATIC_CHECK(driver.node.ValidateInvariants());
        LUNATIC_CHECK(driver.node.GetPerformanceCounters() == PerformanceCounters{});
        LUNATIC_CHECK(!driver.node.PeekTXREQ());
        LUNATIC_CHECK(!driver.node.PeekTXRSP());
        LUNATIC_CHECK(!driver.node.PeekTXDAT());
        LUNATIC_CHECK(!driver.node.PeekTXSNP());
        LUNATIC_CHECK(!driver.node.PeekTXAW());
        LUNATIC_CHECK(!driver.node.PeekTXW());
        LUNATIC_CHECK(!driver.node.PeekTXAR());
        LUNATIC_CHECK(driver.node.Drain());
    }

    void CheckInternalRestart(Driver<Config256>& driver, const LineKey& line)
    {
        CheckResetState(driver);
        LUNATIC_CHECK(driver.node.InspectRequester(line, 5) == CacheState::I);
        LUNATIC_CHECK(driver.node.GetMemory().Read(line) == LineData{});
        const auto data = driver.ReadData(5, 61, line.address, CHI::Eb::Opcodes::REQ::ReadUnique);
        LUNATIC_CHECK(data == LineData{});
        driver.Quiesce();
        LUNATIC_CHECK(driver.node.GetErrors().empty());
        LUNATIC_CHECK(driver.node.ValidateInvariants());
    }

    void ResetAtPhase(Phase phase)
    {
        Options options;
        options.commitDelay = 4;
        Driver<Config256> driver(options);
        const LineKey line = LineKey::FromAddress(0x38000, false);
        if (phase == Phase::WaitSnoop)
        {
            driver.ReadData(6, 60, line.address, CHI::Eb::Opcodes::REQ::ReadUnique);
            driver.Quiesce();
        }

        bool observed = false;
        size_t resetEvents = 0;
        driver.node.GetEvents()->OnTransactionSchedule.Register(
            Gravity::MakeListener<TransactionScheduleEvent>("reset-phase", 0,
                [&](TransactionScheduleEvent& event) {
                    if (!observed && event.phase == phase)
                    {
                        observed = true;
                        std::cout << "reset_phase=" << unsigned(phase) << " time=" << event.time << '\n';
                    }
                }));
        driver.node.GetEvents()->OnReset.Register(
            Gravity::MakeListener<ResetEvent>("reset-count", 0,
                [&](ResetEvent&) { ++resetEvents; }));

        if (phase == Phase::WaitWriteData)
            LUNATIC_CHECK(driver.node.PushRXREQ(
                driver.Request(CHI::Eb::Opcodes::REQ::WriteNoSnpFull, 5, 61, line.address)));
        else
            LUNATIC_CHECK(driver.node.PushRXREQ(
                driver.Request(CHI::Eb::Opcodes::REQ::ReadUnique, 5, 61, line.address, true)));

        DataBufferId dbid = 0;
        size_t readBeats = 0;
        bool acknowledged = false;
        for (size_t cycle = 0; cycle < 500 && !observed; ++cycle)
        {
            driver.Tick();
            if (phase == Phase::WaitWriteData)
            {
                if (driver.node.PeekTXRSP())
                    dbid = driver.NextRSP(CHI::Eb::Opcodes::RSP::DBIDResp).DBID();
                continue;
            }
            while (driver.node.PeekTXDAT())
            {
                const auto data = driver.NextDAT(CHI::Eb::Opcodes::DAT::CompData);
                dbid = data.DBID();
                ++readBeats;
            }
            if (phase == Phase::Commit && readBeats == 2 && !acknowledged)
            {
                driver.CompAck(5, dbid);
                acknowledged = true;
            }
        }
        LUNATIC_CHECK(observed);
        LUNATIC_CHECK(driver.node.GetErrors().empty());
        CheckInternalRestart(driver, line);
        LUNATIC_CHECK(resetEvents == 1);
    }

    void SendBackendReadData(Driver<Config256>& driver, const Driver<Config256>::REQ& downstream)
    {
        for (size_t beat = 0; beat < 2; ++beat)
        {
            Driver<Config256>::DAT data{};
            data.SrcID() = 6;
            data.TgtID() = 2;
            data.HomeNID() = 2;
            data.TxnID() = downstream.TxnID();
            data.Opcode() = CHI::Eb::Opcodes::DAT::CompData;
            data.Resp() = CHI::Eb::Resps::CompData_I;
            data.DataID() = beat * 2;
            data.CCID() = (downstream.Addr() >> 4) & 3;
            data.BE() = ~uint64_t(0);
            LUNATIC_CHECK(driver.node.PushRXDAT(data));
        }
        driver.Tick();
    }

    void ResetBackendCHI()
    {
        Options options;
        options.backend = BackendKind::CHI;
        options.subordinateId = 6;
        options.retryEnabled = false;
        Driver<Config256> driver(options);
        auto request = driver.Request(CHI::Eb::Opcodes::REQ::ReadNoSnp, 5, 61, 0x39000);
        request.AllowRetry() = 0;
        LUNATIC_CHECK(driver.node.PushRXREQ(request));
        const auto original = driver.NextREQ(CHI::Eb::Opcodes::REQ::ReadNoSnp);
        LUNATIC_CHECK(original.TgtID() == 6);
        LUNATIC_CHECK(driver.node.HasInflight());

        CheckResetState(driver);
        request.AllowRetry() = 0;
        LUNATIC_CHECK(driver.node.PushRXREQ(request));
        const auto restarted = driver.NextREQ(CHI::Eb::Opcodes::REQ::ReadNoSnp);
        LUNATIC_CHECK(restarted.TxnID() == 0);
        SendBackendReadData(driver, restarted);
        for (size_t beat = 0; beat < 2; ++beat)
            LUNATIC_CHECK(driver.NextDAT(CHI::Eb::Opcodes::DAT::CompData).TxnID() == 61);
        driver.Quiesce();
        LUNATIC_CHECK(driver.node.GetErrors().empty());
    }

    void ResetBackendAXI()
    {
        Options options;
        options.backend = BackendKind::AXI;
        options.axiIdWidth = 1;
        Driver<Config256> driver(options);
        auto request = driver.Request(CHI::Eb::Opcodes::REQ::ReadNoSnp, 5, 61, 0x39100);
        LUNATIC_CHECK(driver.node.PushRXREQ(request));
        driver.Until([&] { return static_cast<bool>(driver.node.PeekTXAR()); });
        const auto original = driver.node.PopTXAR();
        LUNATIC_CHECK(original && driver.node.HasInflight());

        CheckResetState(driver);
        LUNATIC_CHECK(driver.node.PushRXREQ(request));
        driver.Until([&] { return static_cast<bool>(driver.node.PeekTXAR()); });
        const auto restarted = driver.node.PopTXAR();
        LUNATIC_CHECK(restarted && restarted->id == 0);
        for (size_t beat = 0; beat < 2; ++beat)
        {
            AXIReadData data;
            data.id = restarted->id;
            data.last = beat == 1;
            LUNATIC_CHECK(driver.node.PushRXR(data));
        }
        driver.Tick();
        for (size_t beat = 0; beat < 2; ++beat)
            LUNATIC_CHECK(driver.NextDAT(CHI::Eb::Opcodes::DAT::CompData).TxnID() == 61);
        driver.Quiesce();
        LUNATIC_CHECK(driver.node.GetErrors().empty());
    }

}

LUNATIC_TEST(Stage3ResetEveryTransactionPhase)
{
    constexpr std::array phases = {
        Phase::Receive,
        Phase::Decode,
        Phase::Admit,
        Phase::Hazard,
        Phase::Lookup,
        Phase::Resolve,
        Phase::Action,
        Phase::WaitMemory,
        Phase::WaitWriteData,
        Phase::WaitSnoop,
        Phase::Return,
        Phase::WaitCompAck,
        Phase::Commit
    };
    for (const Phase phase : phases)
        ResetAtPhase(phase);
}

LUNATIC_TEST(Stage3ResetWithOutstandingRetryCredit)
{
    Driver<Config256> driver;
    bool forceRetry = true;
    driver.node.GetEvents()->OnRequestAdmission.Register(
        Gravity::MakeListener<RequestAdmissionEvent>("reset-retry", 0,
            [&](RequestAdmissionEvent& event) {
                if (forceRetry && event.request.allowRetry)
                    event.RequestRetry();
            }));
    LUNATIC_CHECK(driver.node.PushRXREQ(
        driver.Request(CHI::Eb::Opcodes::REQ::ReadNoSnp, 5, 61, 0x39200)));
    driver.NextRSP(CHI::Eb::Opcodes::RSP::RetryAck);
    driver.NextRSP(CHI::Eb::Opcodes::RSP::PCrdGrant);
    LUNATIC_CHECK(driver.node.HasInflight());
    forceRetry = false;
    CheckInternalRestart(driver, LineKey::FromAddress(0x39200, false));
}

LUNATIC_TEST(Stage3ResetWithOutstandingBackendOperations)
{
    ResetBackendCHI();
    ResetBackendAXI();
}
