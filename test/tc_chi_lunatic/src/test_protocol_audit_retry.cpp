#include "oracle_driver.hpp"

#include <map>
#include <set>

using namespace CHI::Lunatic;
using namespace LunaticTest;

namespace {

    using TestDriver = CheckedDriver<Config256>;

    class RetryTrace {
        void Record(const char* kind, const Event& event)
        {
            std::cout << "trace time=" << event.time << " kind=" << kind
                      << " handle=" << event.transaction << " src=" << event.source
                      << " tgt=" << event.target << " txn=" << event.txnId
                      << " opcode=" << event.opcode << " line=0x" << std::hex
                      << event.line.address << std::dec;
            if (!event.message.empty())
                std::cout << " message=" << event.message;
            std::cout << '\n';
        }

    public:
        explicit RetryTrace(TestDriver& driver)
        {
            const auto events = driver.driver.node.GetEvents();
            events->OnAcceptedRXREQ.Register(
                Gravity::MakeListener<AcceptedRXREQEvent>("audit-retry-rxreq", 0,
                    [this](AcceptedRXREQEvent& event) { Record("rxreq", event); }));
            events->OnAcceptedRXRSP.Register(
                Gravity::MakeListener<AcceptedRXRSPEvent>("audit-retry-rxrsp", 0,
                    [this](AcceptedRXRSPEvent& event) { Record("rxrsp", event); }));
            events->OnAcceptedRXDAT.Register(
                Gravity::MakeListener<AcceptedRXDATEvent>("audit-retry-rxdat", 0,
                    [this](AcceptedRXDATEvent& event) { Record("rxdat", event); }));
            events->OnEmittedTXREQ.Register(
                Gravity::MakeListener<EmittedTXREQEvent>("audit-retry-txreq", 0,
                    [this](EmittedTXREQEvent& event) { Record("txreq", event); }));
            events->OnEmittedTXRSP.Register(
                Gravity::MakeListener<EmittedTXRSPEvent>("audit-retry-txrsp", 0,
                    [this](EmittedTXRSPEvent& event) { Record("txrsp", event); }));
            events->OnEmittedTXDAT.Register(
                Gravity::MakeListener<EmittedTXDATEvent>("audit-retry-txdat", 0,
                    [this](EmittedTXDATEvent& event) { Record("txdat", event); }));
            events->OnRetired.Register(
                Gravity::MakeListener<RetiredEvent>("audit-retry-retired", 0,
                    [this](RetiredEvent& event) { Record("retired", event); }));
            events->OnError.Register(
                Gravity::MakeListener<ErrorEvent>("audit-retry-error", 0,
                    [this](ErrorEvent& event) { Record("error", event); }));
        }
    };

    void Checkpoint(TestDriver& driver, const char* step)
    {
        const auto& pmu = driver.driver.node.GetPerformanceCounters();
        std::cout << "checkpoint time=" << driver.driver.now << " step=" << step
                  << " accepted=" << pmu.acceptedRXREQ << " admitted=" << pmu.admittedTransactions
                  << " retired=" << pmu.retiredTransactions << " retryAcks=" << pmu.emittedRetryAcks
                  << " grants=" << pmu.emittedCreditGrants << " resends=" << pmu.creditedResends
                  << " returns=" << pmu.returnedCredits << " inflight=" << driver.driver.node.HasInflight()
                  << " errors=" << driver.driver.node.GetErrors().size() << '\n';
        LUNATIC_CHECK(driver.driver.node.ValidateInvariants());
    }

    ByteEnables FullBytes()
    {
        ByteEnables enables{};
        enables.fill(1);
        return enables;
    }

}

LUNATIC_TEST(ProtocolAuditRetryOrdering)
{
    Options options = MakeType7Options();
    options.backend = BackendKind::Internal;
    options.poisonEnabled = false;
    options.dataCheckEnabled = false;
    options.dmtEnabled = false;
    options.dctEnabled = false;
    options.dwtEnabled = false;
    options.directPersistEnabled = false;
    options.memoryLatency = 0;
    options.inputQueueLimit = 16;
    options.outputQueueLimit = 32;
    for (size_t& maximum : options.structure.classes.maximum)
        maximum = 16;

    TestDriver driver(options);
    RetryTrace trace(driver);
    const std::set<TransactionId> retriedTxns = { 20, 21, 30 };
    driver.driver.node.GetEvents()->OnRequestAdmission.Register(
        Gravity::MakeListener<RequestAdmissionEvent>("audit-retry-owo-force", 0,
            [&](RequestAdmissionEvent& event) {
                if (event.request.source == 4 && retriedTxns.contains(event.request.txnId) &&
                    event.request.allowRetry)
                    event.RequestRetry();
            }));

    constexpr uint64_t writeAddress = 0x50000;
    const LineKey writeLine = LineKey::FromAddress(writeAddress, false);
    auto write = driver.Request(CHI::Eb::Opcodes::REQ::WriteNoSnpFull, 4, 1, writeAddress, true);
    write.Order() = 2;
    driver.PushRequest(write);
    const auto dbid = driver.NextRSP(CHI::Eb::Opcodes::RSP::DBIDRespOrd);
    LineData writeData{};
    writeData.fill(0x6d);
    driver.WriteData(4, 1, dbid.DBID(), writeData, FullBytes(),
        CHI::Eb::Opcodes::DAT::NonCopyBackWrData);
    for (size_t cycle = 0; cycle < 8; ++cycle)
        driver.driver.Tick();
    LUNATIC_CHECK(driver.driver.node.GetMemory().Read(writeLine) == LineData{});
    LUNATIC_CHECK(!driver.driver.node.PeekTXRSP());
    Checkpoint(driver, "owo-waiting-for-compack");

    std::array<TestDriver::REQ, 3> originals = {
        driver.Request(CHI::Eb::Opcodes::REQ::WriteNoSnpFull, 4, 20, 0x51000, true),
        driver.Request(CHI::Eb::Opcodes::REQ::WriteNoSnpFull, 4, 21, 0x52000, true),
        driver.Request(CHI::Eb::Opcodes::REQ::ReadNoSnp, 4, 30, 0x53000, false)
    };
    for (size_t index = 0; index < 2; ++index)
    {
        originals[index].Order() = 2;
        originals[index].QoS() = 0;
    }
    originals[2].QoS() = 8;
    std::array<TestDriver::RSP, 3> grants;
    for (size_t index = 0; index < originals.size(); ++index)
    {
        driver.PushRequest(originals[index]);
        const auto retry = driver.NextRSP(CHI::Eb::Opcodes::RSP::RetryAck);
        LUNATIC_CHECK(retry.TxnID() == originals[index].TxnID());
        grants[index] = driver.NextRSP(CHI::Eb::Opcodes::RSP::PCrdGrant);
        LUNATIC_CHECK(grants[index].PCrdType() == retry.PCrdType());
    }
    LUNATIC_CHECK(grants[0].PCrdType() == grants[1].PCrdType());
    LUNATIC_CHECK(grants[2].PCrdType() != grants[0].PCrdType());
    Checkpoint(driver, "three-retry-generations-granted");

    auto resend = originals[0];
    resend.AllowRetry() = 0;
    resend.PCrdType() = grants[0].PCrdType();
    LUNATIC_CHECK(resend.Addr() == originals[0].Addr());
    driver.PushRequest(resend);
    TestDriver::REQ creditReturn{};
    creditReturn.SrcID() = 4;
    creditReturn.TgtID() = 2;
    creditReturn.Opcode() = CHI::Eb::Opcodes::REQ::PCrdReturn;
    creditReturn.PCrdType() = grants[1].PCrdType();
    creditReturn.QoS() = originals[1].QoS();
    driver.PushRequest(creditReturn);
    const auto held = driver.driver.node.GetPerformanceCounters();
    for (size_t cycle = 0; cycle < 8; ++cycle)
        driver.driver.Tick();
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().admittedTransactions == held.admittedTransactions);
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().creditedResends == held.creditedResends);
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().returnedCredits == held.returnedCredits);
    LUNATIC_CHECK(driver.driver.node.GetMemory().Read(writeLine) == LineData{});
    LUNATIC_CHECK(!driver.driver.node.PeekTXRSP());
    LUNATIC_CHECK(!driver.driver.node.PeekTXDAT());
    Checkpoint(driver, "resend-and-return-blocked-by-owo");

    driver.CompAck(4, dbid.DBID());
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().creditedResends == 1);
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().admittedTransactions == 2);
    driver.driver.Until([&] {
        return driver.driver.node.GetPerformanceCounters().returnedCredits == 1;
    }, 32);
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().creditedResends == 1);
    LUNATIC_CHECK(driver.driver.node.GetMemory().Read(writeLine) == writeData);
    Checkpoint(driver, "compack-released-one-resend-and-one-return");

    TestDriver::RSP secondDBID{};
    bool haveSecondDBID = false;
    bool haveFirstComp = false;
    while (!haveSecondDBID || !haveFirstComp)
    {
        driver.driver.Until([&] { return static_cast<bool>(driver.driver.node.PeekTXRSP()); });
        if (driver.driver.node.PeekTXRSP()->Opcode() == CHI::Eb::Opcodes::RSP::Comp)
        {
            const auto comp = driver.NextRSP(CHI::Eb::Opcodes::RSP::Comp);
            LUNATIC_CHECK(comp.TxnID() == write.TxnID() && comp.DBID() == dbid.DBID());
            haveFirstComp = true;
        }
        else
        {
            secondDBID = driver.NextRSP(CHI::Eb::Opcodes::RSP::DBIDRespOrd);
            LUNATIC_CHECK(secondDBID.TxnID() == resend.TxnID());
            haveSecondDBID = true;
        }
    }

    LineData secondWriteData{};
    secondWriteData.fill(0x91);
    const LineKey secondWriteLine = LineKey::FromAddress(resend.Addr(), false);
    driver.WriteData(4, resend.TxnID(), secondDBID.DBID(), secondWriteData, FullBytes(),
        CHI::Eb::Opcodes::DAT::NonCopyBackWrData);
    LUNATIC_CHECK(driver.driver.node.GetMemory().Read(secondWriteLine) == LineData{});
    driver.CompAck(4, secondDBID.DBID());
    const auto secondComp = driver.NextRSP(CHI::Eb::Opcodes::RSP::Comp);
    LUNATIC_CHECK(secondComp.TxnID() == resend.TxnID() && secondComp.DBID() == secondDBID.DBID());
    LUNATIC_CHECK(driver.driver.node.GetMemory().Read(secondWriteLine) == secondWriteData);

    creditReturn.PCrdType() = grants[2].PCrdType();
    creditReturn.QoS() = originals[2].QoS();
    driver.PushRequest(creditReturn);
    driver.driver.Until([&] {
        return driver.driver.node.GetPerformanceCounters().returnedCredits == 2;
    }, 32);
    Checkpoint(driver, "foreign-credit-returned-for-cleanup");
    driver.Quiesce();
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().retiredTransactions == 2);
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().creditedResends == 1);
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().returnedCredits == 2);
    Checkpoint(driver, "owo-retry-audit-drained");
}


namespace {

    struct BackendRetry {
        TestDriver::REQ request;
        uint8_t         creditType = 0;
    };

    TestDriver::REQ NextBackendRequest(TestDriver& driver, SNOracle<Config256>& oracle, uint16_t opcode)
    {
        auto request = driver.driver.NextREQ(opcode);
        oracle.Request(driver.driver.now, request);
        return request;
    }

    TestDriver::DAT NextBackendData(TestDriver& driver, SNOracle<Config256>& oracle, uint16_t opcode)
    {
        driver.driver.Until([&] { return static_cast<bool>(driver.driver.node.PeekTXDAT(true)); });
        auto data = driver.driver.node.PopTXDAT(true);
        LUNATIC_CHECK(data && data->Opcode() == opcode);
        LUNATIC_CHECK(data->TgtID() == 6);
        oracle.WriteData(driver.driver.now, *data);
        return *data;
    }

    void SendBackendResponse(TestDriver& driver, SNOracle<Config256>& oracle,
                             const TestDriver::REQ& request, uint16_t opcode, uint8_t creditType = 0,
                             DataBufferId dbid = 77)
    {
        TestDriver::RSP response{};
        response.SrcID() = 6;
        response.TgtID() = 2;
        response.TxnID() = request.TxnID();
        response.DBID() = opcode == CHI::Eb::Opcodes::RSP::RetryAck ? 0 : dbid;
        response.Opcode() = opcode;
        response.Resp() = CHI::Eb::Resps::Comp_I;
        response.PCrdType() = creditType;
        oracle.Response(driver.driver.now, response);
        LUNATIC_CHECK(driver.driver.node.PushRXRSP(response));
        driver.driver.Tick();
    }

    BackendRetry RetryBackend(TestDriver& driver, SNOracle<Config256>& oracle,
                              const TestDriver::REQ& request, uint8_t creditType)
    {
        SendBackendResponse(driver, oracle, request, CHI::Eb::Opcodes::RSP::RetryAck, creditType);
        std::cout << "backend-retry time=" << driver.driver.now << " txn=" << request.TxnID()
                  << " opcode=" << request.Opcode() << " creditType=" << unsigned(creditType) << '\n';
        return { request, creditType };
    }

    void GrantBackend(TestDriver& driver, SNOracle<Config256>& oracle, const BackendRetry& retry)
    {
        TestDriver::RSP grant{};
        grant.SrcID() = 6;
        grant.TgtID() = 2;
        grant.Opcode() = CHI::Eb::Opcodes::RSP::PCrdGrant;
        grant.PCrdType() = retry.creditType;
        oracle.Response(driver.driver.now, grant);
        LUNATIC_CHECK(driver.driver.node.PushRXRSP(grant));
        std::cout << "backend-grant time=" << driver.driver.now << " originalTxn=" << retry.request.TxnID()
                  << " creditType=" << unsigned(retry.creditType) << '\n';
        driver.driver.Tick();
    }

    TestDriver::REQ ResendBackend(TestDriver& driver, SNOracle<Config256>& oracle, const BackendRetry& retry)
    {
        auto resent = NextBackendRequest(driver, oracle, retry.request.Opcode());
        LUNATIC_CHECK(!resent.AllowRetry());
        LUNATIC_CHECK(resent.PCrdType() == retry.creditType);
        LUNATIC_CHECK(resent.TxnID() == retry.request.TxnID());
        LUNATIC_CHECK(resent.Addr() == retry.request.Addr());
        LUNATIC_CHECK(resent.Size() == retry.request.Size());
        LUNATIC_CHECK(resent.MemAttr() == retry.request.MemAttr());
        LUNATIC_CHECK(resent.Order() == retry.request.Order());
        LUNATIC_CHECK(resent.ReturnNID() == retry.request.ReturnNID());
        LUNATIC_CHECK(resent.ReturnTxnID() == retry.request.ReturnTxnID());
        LUNATIC_CHECK(resent.NS() == retry.request.NS());
        std::cout << "backend-resend time=" << driver.driver.now << " txn=" << resent.TxnID()
                  << " opcode=" << resent.Opcode() << " creditType=" << unsigned(resent.PCrdType()) << '\n';
        return resent;
    }

    void SendBackendReadBeat(TestDriver& driver, SNOracle<Config256>& oracle,
                             const TestDriver::REQ& request, const LineData& payload, size_t beat)
    {
        TestDriver::DAT data{};
        data.SrcID() = 6;
        data.TgtID() = 2;
        data.HomeNID() = 2;
        data.TxnID() = request.TxnID();
        data.Opcode() = CHI::Eb::Opcodes::DAT::CompData;
        data.Resp() = CHI::Eb::Resps::CompData_I;
        data.DataID() = beat * 2;
        data.CCID() = (request.Addr() >> 4) & 3;
        for (size_t index = 0; index < 32; ++index)
            data.Data()[index / 8] |= uint64_t(payload[beat * 32 + index]) << ((index % 8) * 8);
        oracle.Data(driver.driver.now, data);
        LUNATIC_CHECK(driver.driver.node.PushRXDAT(data));
        std::cout << "backend-read-data time=" << driver.driver.now << " txn=" << request.TxnID()
                  << " beat=" << beat << '\n';
        driver.driver.Tick();
    }

    void SendAtomicOperand(TestDriver& driver, const TestDriver::REQ& request, DataBufferId dbid)
    {
        TestDriver::DAT operand{};
        operand.SrcID() = request.SrcID();
        operand.TgtID() = 2;
        operand.TxnID() = dbid;
        operand.Opcode() = CHI::Eb::Opcodes::DAT::NonCopyBackWrData;
        operand.DataID() = (request.Addr() % LINE_SIZE) / 16;
        operand.CCID() = (request.Addr() >> 4) & 3;
        operand.BE() = 0xff;
        operand.Data()[0] = 7;
        driver.Oracle(request.SrcID()).WriteData(driver.driver.now, operand);
        LUNATIC_CHECK(driver.driver.node.PushRXDAT(operand));
        driver.driver.Tick();
    }

    void SendBackendAtomicResult(TestDriver& driver, SNOracle<Config256>& oracle,
                                 const TestDriver::REQ& request, DataBufferId dbid)
    {
        TestDriver::DAT result{};
        result.SrcID() = 6;
        result.TgtID() = 2;
        result.HomeNID() = 2;
        result.TxnID() = request.TxnID();
        result.DBID() = dbid;
        result.Opcode() = CHI::Eb::Opcodes::DAT::CompData;
        result.Resp() = CHI::Eb::Resps::CompData_I;
        result.DataID() = (request.Addr() % LINE_SIZE) / 16;
        result.CCID() = (request.Addr() >> 4) & 3;
        result.BE() = 0xff;
        result.Data()[0] = 9;
        oracle.Data(driver.driver.now, result);
        LUNATIC_CHECK(driver.driver.node.PushRXDAT(result));
        std::cout << "backend-atomic-early-result time=" << driver.driver.now
                  << " txn=" << request.TxnID() << " dbid=" << result.DBID() << '\n';
        driver.driver.Tick();
    }

}

LUNATIC_TEST(ProtocolAuditBackendRetryMixedCompletion)
{
    Options options;
    options.backend = BackendKind::CHI;
    options.subordinateId = 6;
    options.poisonEnabled = false;
    options.dataCheckEnabled = false;
    options.dmtEnabled = false;
    options.dctEnabled = false;
    options.dwtEnabled = false;
    options.directPersistEnabled = false;
    options.memoryLatency = 0;
    options.inputQueueLimit = 16;
    options.outputQueueLimit = 32;
    options.structure.memoryResourceLimit = 3;

    TestDriver driver(options);
    RetryTrace trace(driver);
    SNOracle<Config256> oracle(2, 6);

    auto read0 = driver.Request(CHI::Eb::Opcodes::REQ::ReadNoSnp, 4, 101, 0x60000, false);
    auto read1 = driver.Request(CHI::Eb::Opcodes::REQ::ReadNoSnp, 5, 102, 0x61000, false);
    driver.PushRequest(read0);
    const auto backendRead0 = NextBackendRequest(driver, oracle, CHI::Eb::Opcodes::REQ::ReadNoSnp);
    const auto readRetry0 = RetryBackend(driver, oracle, backendRead0, 3);
    driver.PushRequest(read1);
    const auto backendRead1 = NextBackendRequest(driver, oracle, CHI::Eb::Opcodes::REQ::ReadNoSnp);
    const auto readRetry1 = RetryBackend(driver, oracle, backendRead1, 5);

    auto write = driver.Request(CHI::Eb::Opcodes::REQ::WriteNoSnpFull, 6, 103, 0x62000, false);
    driver.PushRequest(write);
    const auto writeDBID = driver.NextRSP(CHI::Eb::Opcodes::RSP::DBIDResp);
    LineData writePayload{};
    writePayload.fill(0xa5);
    driver.WriteData(6, write.TxnID(), writeDBID.DBID(), writePayload, FullBytes(),
        CHI::Eb::Opcodes::DAT::NonCopyBackWrData);
    const auto backendWrite = NextBackendRequest(driver, oracle, CHI::Eb::Opcodes::REQ::WriteNoSnpFull);
    const auto writeRetry = RetryBackend(driver, oracle, backendWrite, 4);

    auto atomic = driver.Request(CHI::Eb::Opcodes::REQ::AtomicSwap, 7, 104, 0x63020, false);
    atomic.Size() = 3;
    driver.PushRequest(atomic);
    const auto atomicDBID = driver.NextRSP(CHI::Eb::Opcodes::RSP::DBIDResp);
    SendAtomicOperand(driver, atomic, atomicDBID.DBID());
    for (size_t cycle = 0; cycle < 8; ++cycle)
    {
        LUNATIC_CHECK(!driver.driver.node.PeekTXREQ());
        driver.driver.Tick();
    }
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().admittedTransactions == 4);
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().emittedTXREQ == 3);
    Checkpoint(driver, "atomic-blocked-by-three-backend-retries");

    GrantBackend(driver, oracle, readRetry1);
    const auto readResend1 = ResendBackend(driver, oracle, readRetry1);
    GrantBackend(driver, oracle, readRetry0);
    const auto readResend0 = ResendBackend(driver, oracle, readRetry0);
    LineData readPayload0{};
    LineData readPayload1{};
    readPayload0.fill(0x41);
    readPayload1.fill(0x82);
    SendBackendReadBeat(driver, oracle, readResend0, readPayload0, 0);
    SendBackendReadBeat(driver, oracle, readResend1, readPayload1, 0);
    SendBackendReadBeat(driver, oracle, readResend0, readPayload0, 1);
    SendBackendReadBeat(driver, oracle, readResend1, readPayload1, 1);

    const auto backendAtomic = NextBackendRequest(driver, oracle, CHI::Eb::Opcodes::REQ::AtomicSwap);
    const auto atomicRetry = RetryBackend(driver, oracle, backendAtomic, 6);
    Checkpoint(driver, "atomic-admitted-after-read-resource-release");

    std::map<TransactionId, size_t> upstreamReadBeats;
    for (size_t packet = 0; packet < 4; ++packet)
    {
        const auto data = driver.NextDAT(CHI::Eb::Opcodes::DAT::CompData);
        const LineData& expected = data.TxnID() == read0.TxnID() ? readPayload0 : readPayload1;
        const NodeId expectedTarget = data.TxnID() == read0.TxnID() ? read0.SrcID() : read1.SrcID();
        LUNATIC_CHECK(data.TxnID() == read0.TxnID() || data.TxnID() == read1.TxnID());
        LUNATIC_CHECK(data.TgtID() == expectedTarget);
        const size_t beat = data.DataID() / 2;
        LUNATIC_CHECK(beat < 2);
        for (size_t index = 0; index < 32; ++index)
        {
            const uint8_t value = uint8_t(data.Data()[index / 8] >> ((index % 8) * 8));
            LUNATIC_CHECK(value == expected[beat * 32 + index]);
        }
        ++upstreamReadBeats[data.TxnID()];
    }
    LUNATIC_CHECK(upstreamReadBeats[read0.TxnID()] == 2);
    LUNATIC_CHECK(upstreamReadBeats[read1.TxnID()] == 2);

    GrantBackend(driver, oracle, writeRetry);
    const auto writeResend = ResendBackend(driver, oracle, writeRetry);
    SendBackendResponse(driver, oracle, writeResend, CHI::Eb::Opcodes::RSP::DBIDResp);
    SendBackendResponse(driver, oracle, writeResend, CHI::Eb::Opcodes::RSP::Comp);
    auto checkWriteBeat = [&](size_t beat) {
        const auto data = NextBackendData(driver, oracle, CHI::Eb::Opcodes::DAT::NonCopyBackWrData);
        LUNATIC_CHECK(data.TxnID() == 77 && data.DataID() == beat * 2);
        LUNATIC_CHECK(uint64_t(data.BE()) == 0xffffffff);
        for (size_t index = 0; index < 32; ++index)
        {
            const uint8_t value = uint8_t(data.Data()[index / 8] >> ((index % 8) * 8));
            LUNATIC_CHECK(value == writePayload[beat * 32 + index]);
        }
    };
    checkWriteBeat(0);

    GrantBackend(driver, oracle, atomicRetry);
    const auto atomicResend = ResendBackend(driver, oracle, atomicRetry);
    SendBackendAtomicResult(driver, oracle, atomicResend, 78);
    SendBackendResponse(driver, oracle, atomicResend, CHI::Eb::Opcodes::RSP::DBIDResp, 0, 78);
    checkWriteBeat(1);
    const auto atomicOperand = NextBackendData(driver, oracle, CHI::Eb::Opcodes::DAT::NonCopyBackWrData);
    LUNATIC_CHECK(atomicOperand.TxnID() == 78);
    LUNATIC_CHECK(atomicOperand.DataID() == (atomic.Addr() % LINE_SIZE) / 16);
    LUNATIC_CHECK(uint64_t(atomicOperand.BE()) == 0xff);
    LUNATIC_CHECK(uint8_t(atomicOperand.Data()[0]) == 7);

    const auto writeComp = driver.NextRSP(CHI::Eb::Opcodes::RSP::Comp);
    LUNATIC_CHECK(writeComp.TgtID() == write.SrcID() && writeComp.TxnID() == write.TxnID());
    const auto atomicResult = driver.NextDAT(CHI::Eb::Opcodes::DAT::CompData);
    LUNATIC_CHECK(atomicResult.TgtID() == atomic.SrcID() && atomicResult.TxnID() == atomic.TxnID());
    LUNATIC_CHECK(atomicResult.RespErr() == CHI::Eb::RespErrs::OK);
    LUNATIC_CHECK(uint8_t(atomicResult.Data()[0]) == 9);
    Checkpoint(driver, "cross-operation-early-completions-joined");

    driver.Quiesce();
    LUNATIC_CHECK(!oracle.HasInflight());
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().retiredTransactions == 4);
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().emittedTXREQ == 8);
    Checkpoint(driver, "mixed-backend-retry-audit-drained");
}
