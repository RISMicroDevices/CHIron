#include "oracle_driver.hpp"

#include <algorithm>
#include <vector>

using namespace CHI::Lunatic;
using namespace LunaticTest;

namespace {

    using TestDriver = CheckedDriver<Config256>;

    class LifetimeTrace {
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
        std::vector<TransactionHandle> requestHandles;
        std::vector<TransactionHandle> responseHandles;
        std::vector<TransactionHandle> dataHandles;
        std::vector<TransactionHandle> retiredHandles;

        explicit LifetimeTrace(TestDriver& driver)
        {
            const auto events = driver.driver.node.GetEvents();
            events->OnAcceptedRXREQ.Register(
                Gravity::MakeListener<AcceptedRXREQEvent>("audit-lifetime-rxreq", 0,
                    [this](AcceptedRXREQEvent& event) { Record("rxreq", event); }));
            events->OnAcceptedRXRSP.Register(
                Gravity::MakeListener<AcceptedRXRSPEvent>("audit-lifetime-rxrsp", 0,
                    [this](AcceptedRXRSPEvent& event) { Record("rxrsp", event); }));
            events->OnEmittedTXREQ.Register(
                Gravity::MakeListener<EmittedTXREQEvent>("audit-lifetime-txreq", 0,
                    [this](EmittedTXREQEvent& event) {
                        requestHandles.push_back(event.transaction);
                        Record("txreq", event);
                    }));
            events->OnEmittedTXRSP.Register(
                Gravity::MakeListener<EmittedTXRSPEvent>("audit-lifetime-txrsp", 0,
                    [this](EmittedTXRSPEvent& event) {
                        responseHandles.push_back(event.transaction);
                        Record("txrsp", event);
                    }));
            events->OnEmittedTXDAT.Register(
                Gravity::MakeListener<EmittedTXDATEvent>("audit-lifetime-txdat", 0,
                    [this](EmittedTXDATEvent& event) {
                        dataHandles.push_back(event.transaction);
                        Record("txdat", event);
                    }));
            events->OnRetired.Register(
                Gravity::MakeListener<RetiredEvent>("audit-lifetime-retired", 0,
                    [this](RetiredEvent& event) {
                        retiredHandles.push_back(event.transaction);
                        Record("retired", event);
                    }));
            events->OnError.Register(
                Gravity::MakeListener<ErrorEvent>("audit-lifetime-error", 0,
                    [this](ErrorEvent& event) { Record("error", event); }));
        }
    };

    Options LifetimeOptions()
    {
        Options options;
        options.memoryLatency = 0;
        options.structure.responseResourceLimit = 1;
        return options;
    }

    void RequireAdmitted(TestDriver& driver, size_t count)
    {
        driver.driver.Until([&] {
            return driver.driver.node.GetPerformanceCounters().admittedTransactions >= count;
        }, 32);
        LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().admittedTransactions == count);
        LUNATIC_CHECK(driver.driver.node.ValidateInvariants());
    }

    DataBufferId ReceiveRead(TestDriver& driver, NodeId source, TransactionId txnId, uint64_t address)
    {
        DataBufferId dbid = 0;
        for (size_t beat = 0; beat < 2; ++beat)
        {
            const auto data = driver.NextDAT(CHI::Eb::Opcodes::DAT::CompData);
            LUNATIC_CHECK(data.TgtID() == source);
            LUNATIC_CHECK(data.TxnID() == txnId);
            LUNATIC_CHECK(data.DataID() == beat * 2);
            LUNATIC_CHECK(data.CCID() == ((address >> 4) & 3));
            LUNATIC_CHECK(data.RespErr() == CHI::Eb::RespErrs::OK);
            if (beat == 0)
                dbid = data.DBID();
            else
                LUNATIC_CHECK(data.DBID() == dbid);
            std::cout << "read-data time=" << driver.driver.now << " src=" << source
                      << " txn=" << txnId << " dbid=" << data.DBID() << " beat=" << beat
                      << " resp=" << unsigned(data.Resp()) << '\n';
        }
        return dbid;
    }

    ByteEnables FullBytes()
    {
        ByteEnables enables{};
        enables.fill(1);
        return enables;
    }

    void SendAtomicOperand(TestDriver& driver, const TestDriver::REQ& request, DataBufferId dbid)
    {
        TestDriver::DAT data{};
        data.SrcID() = 4;
        data.TgtID() = 2;
        data.TxnID() = dbid;
        data.Opcode() = CHI::Eb::Opcodes::DAT::NonCopyBackWrData;
        data.DataID() = ((request.Addr() % LINE_SIZE) / 32) * 2;
        data.CCID() = (request.Addr() >> 4) & 3;
        data.BE() = 0b1111;
        for (size_t index = 0; index < 4; ++index)
            data.Data()[0] |= uint64_t(index + 1) << (index * 8);
        driver.Oracle(4).WriteData(driver.driver.now, data);
        LUNATIC_CHECK(driver.driver.node.PushRXDAT(data));
        driver.driver.Tick();
    }

    void SendDirectDMTData(TestDriver& driver, SNOracle<Config256>& oracle,
                           TransactionId originalTxnId, TransactionId downstreamTxnId)
    {
        for (size_t beat = 0; beat < 2; ++beat)
        {
            TestDriver::DAT data{};
            data.SrcID() = 6;
            data.TgtID() = 4;
            data.HomeNID() = 2;
            data.TxnID() = originalTxnId;
            data.DBID() = downstreamTxnId;
            data.Opcode() = CHI::Eb::Opcodes::DAT::DataSepResp;
            data.Resp() = CHI::Eb::Resps::DataSepResp_UC;
            data.DataID() = beat * 2;
            data.CCID() = 0;
            data.BE() = ~uint32_t(0);
            oracle.Data(driver.driver.now, data);
            driver.Oracle(4).Data(driver.driver.now, data);
        }
    }

    void SendBackendReceipt(TestDriver& driver, SNOracle<Config256>& oracle,
                            TransactionId downstreamTxnId)
    {
        TestDriver::RSP receipt{};
        receipt.SrcID() = 6;
        receipt.TgtID() = 2;
        receipt.TxnID() = downstreamTxnId;
        receipt.Opcode() = CHI::Eb::Opcodes::RSP::ReadReceipt;
        oracle.Response(driver.driver.now, receipt);
        LUNATIC_CHECK(driver.driver.node.PushRXRSP(receipt));
        driver.driver.Tick();
    }

}

LUNATIC_TEST(ProtocolAuditLifetimeSameLineReadReplacement)
{
    TestDriver driver(LifetimeOptions());
    LifetimeTrace trace(driver);
    constexpr uint64_t address = 0x30000;
    driver.PushRequest(driver.Request(CHI::Eb::Opcodes::REQ::ReadNoSnp, 4, 7, address, true));
    const DataBufferId oldDBID = ReceiveRead(driver, 4, 7, address);
    const TransactionHandle oldHandle = trace.dataHandles.back();

    driver.PushRequest(driver.Request(CHI::Eb::Opcodes::REQ::ReadNoSnp, 4, 7, address, true));
    RequireAdmitted(driver, 2);
    for (size_t cycle = 0; cycle < 4; ++cycle)
        driver.driver.Tick();
    LUNATIC_CHECK(!driver.driver.node.PeekTXDAT());
    LUNATIC_CHECK(trace.retiredHandles.empty());
    LUNATIC_CHECK(driver.driver.node.GetErrors().empty());

    driver.CompAck(4, oldDBID);
    LUNATIC_CHECK(trace.retiredHandles.size() == 1 && trace.retiredHandles.front() == oldHandle);
    const DataBufferId newDBID = ReceiveRead(driver, 4, 7, address);
    const TransactionHandle newHandle = trace.dataHandles.back();
    LUNATIC_CHECK(newHandle != oldHandle);
    driver.CompAck(4, newDBID);
    driver.Quiesce();
    LUNATIC_CHECK(trace.retiredHandles.size() == 2 && trace.retiredHandles.back() == newHandle);
}

LUNATIC_TEST(ProtocolAuditLifetimeHandleWrapDelayedCompAck)
{
    Options options = LifetimeOptions();
    options.transactionLimit = 4;
    options.structure.responseResourceLimit = 0;
    TestDriver driver(options);
    LifetimeTrace trace(driver);
    driver.PushRequest(driver.Request(CHI::Eb::Opcodes::REQ::ReadNoSnp, 4, 40, 0x31000, true));
    const DataBufferId oldDBID = ReceiveRead(driver, 4, 40, 0x31000);
    const TransactionHandle oldHandle = trace.dataHandles.back();
    std::vector<TransactionHandle> replacementHandles;
    DataBufferId lastDBID = 0;

    for (size_t index = 0; index < 4; ++index)
    {
        const uint64_t address = 0x31100 + index * LINE_SIZE;
        const TransactionId txnId = 100 + index;
        driver.PushRequest(driver.Request(CHI::Eb::Opcodes::REQ::ReadNoSnp, 5, txnId, address, true));
        lastDBID = ReceiveRead(driver, 5, txnId, address);
        replacementHandles.push_back(trace.dataHandles.back());
        if (index != 3)
        {
            driver.CompAck(5, lastDBID);
            driver.driver.Until([&] {
                return driver.driver.node.GetPerformanceCounters().retiredTransactions == index + 1;
            }, 32);
        }
    }

    LUNATIC_CHECK(replacementHandles[3] == replacementHandles[0]);
    LUNATIC_CHECK(std::find(replacementHandles.begin(), replacementHandles.end(), oldHandle) ==
                  replacementHandles.end());
    driver.CompAck(4, oldDBID);
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().retiredTransactions == 4);
    LUNATIC_CHECK(trace.retiredHandles.back() == oldHandle);
    LUNATIC_CHECK(driver.driver.node.HasInflight());
    driver.CompAck(5, lastDBID);
    driver.Quiesce();
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().retiredTransactions == 5);
    LUNATIC_CHECK(trace.retiredHandles.back() == replacementHandles.back());
}

LUNATIC_TEST(ProtocolAuditLifetimeOrderedDMTSameLineReplacement)
{
    Options options = LifetimeOptions();
    options.backend = BackendKind::CHI;
    options.subordinateId = 6;
    options.dmtEnabled = true;
    options.separatedReadResponse = true;
    options.separatedBackendRead = true;
    TestDriver driver(options);
    LifetimeTrace trace(driver);
    SNOracle<Config256> oracle(2, 6);
    oracle.RegisterRequester(4);
    constexpr uint64_t address = 0x32000;

    auto first = driver.Request(CHI::Eb::Opcodes::REQ::ReadNoSnp, 4, 7, address, true);
    first.Order() = 2;
    driver.PushRequest(first);
    const auto oldDownstream = driver.driver.NextREQ(CHI::Eb::Opcodes::REQ::ReadNoSnpSep);
    const TransactionHandle oldHandle = trace.requestHandles.back();
    oracle.Request(driver.driver.now, oldDownstream);
    SendDirectDMTData(driver, oracle, 7, oldDownstream.TxnID());
    const auto oldResponse = driver.NextRSP(CHI::Eb::Opcodes::RSP::RespSepData);

    driver.PushRequest(first);
    RequireAdmitted(driver, 2);
    for (size_t cycle = 0; cycle < 4; ++cycle)
        driver.driver.Tick();
    LUNATIC_CHECK(!driver.driver.node.PeekTXREQ());
    driver.CompAck(4, oldResponse.DBID());
    LUNATIC_CHECK(trace.retiredHandles.empty());
    LUNATIC_CHECK(driver.driver.node.HasInflight());

    SendBackendReceipt(driver, oracle, oldDownstream.TxnID());
    LUNATIC_CHECK(trace.retiredHandles.size() == 1 && trace.retiredHandles.front() == oldHandle);
    const auto newDownstream = driver.driver.NextREQ(CHI::Eb::Opcodes::REQ::ReadNoSnpSep);
    const TransactionHandle newHandle = trace.requestHandles.back();
    LUNATIC_CHECK(newHandle != oldHandle);
    LUNATIC_CHECK(newDownstream.TxnID() != oldDownstream.TxnID());
    oracle.Request(driver.driver.now, newDownstream);
    SendDirectDMTData(driver, oracle, 7, newDownstream.TxnID());
    const auto newResponse = driver.NextRSP(CHI::Eb::Opcodes::RSP::RespSepData);
    driver.CompAck(4, newResponse.DBID());
    LUNATIC_CHECK(trace.retiredHandles.size() == 1);
    SendBackendReceipt(driver, oracle, newDownstream.TxnID());
    driver.Quiesce();
    LUNATIC_CHECK(!oracle.HasInflight());
    LUNATIC_CHECK(trace.retiredHandles.size() == 2 && trace.retiredHandles.back() == newHandle);
}

LUNATIC_TEST(ProtocolAuditLifetimeSameLineDatalessReplacement)
{
    TestDriver driver(LifetimeOptions());
    LifetimeTrace trace(driver);
    constexpr uint64_t address = 0x33000;
    driver.PushRequest(driver.Request(CHI::Eb::Opcodes::REQ::MakeUnique, 4, 11, address, true));
    const auto oldComp = driver.NextRSP(CHI::Eb::Opcodes::RSP::Comp);
    const TransactionHandle oldHandle = trace.responseHandles.back();

    driver.PushRequest(driver.Request(CHI::Eb::Opcodes::REQ::MakeUnique, 4, 11, address, true));
    RequireAdmitted(driver, 2);
    for (size_t cycle = 0; cycle < 4; ++cycle)
        driver.driver.Tick();
    LUNATIC_CHECK(!driver.driver.node.PeekTXRSP());
    driver.CompAck(4, oldComp.DBID());
    LUNATIC_CHECK(trace.retiredHandles.size() == 1 && trace.retiredHandles.front() == oldHandle);

    const auto newComp = driver.NextRSP(CHI::Eb::Opcodes::RSP::Comp);
    const TransactionHandle newHandle = trace.responseHandles.back();
    LUNATIC_CHECK(newHandle != oldHandle);
    driver.CompAck(4, newComp.DBID());
    driver.Quiesce();
    LUNATIC_CHECK(trace.retiredHandles.size() == 2 && trace.retiredHandles.back() == newHandle);
}

LUNATIC_TEST(ProtocolAuditLifetimeSameLineCopybackReplacement)
{
    TestDriver driver(LifetimeOptions());
    LifetimeTrace trace(driver);
    constexpr uint64_t address = 0x34000;
    const LineKey line = LineKey::FromAddress(address, false);
    auto request = driver.Request(CHI::Eb::Opcodes::REQ::WriteBackFull, 4, 13, address);
    driver.PushRequest(request);
    const auto oldDBID = driver.NextRSP(CHI::Eb::Opcodes::RSP::CompDBIDResp);
    const TransactionHandle oldHandle = trace.responseHandles.back();

    driver.PushRequest(request);
    RequireAdmitted(driver, 2);
    for (size_t cycle = 0; cycle < 4; ++cycle)
        driver.driver.Tick();
    LUNATIC_CHECK(!driver.driver.node.PeekTXRSP());
    LineData oldData{};
    oldData.fill(0x35);
    driver.WriteData(4, 13, oldDBID.DBID(), oldData, FullBytes(),
        CHI::Eb::Opcodes::DAT::CopyBackWrData, CHI::Eb::Resps::CopyBackWrData_UD_PD);
    driver.driver.Until([&] {
        return driver.driver.node.GetPerformanceCounters().retiredTransactions == 1;
    }, 32);
    LUNATIC_CHECK(trace.retiredHandles.size() == 1 && trace.retiredHandles.front() == oldHandle);

    const auto newDBID = driver.NextRSP(CHI::Eb::Opcodes::RSP::CompDBIDResp);
    const TransactionHandle newHandle = trace.responseHandles.back();
    LUNATIC_CHECK(newHandle != oldHandle);
    LineData newData{};
    newData.fill(0xa7);
    driver.WriteData(4, 13, newDBID.DBID(), newData, FullBytes(),
        CHI::Eb::Opcodes::DAT::CopyBackWrData, CHI::Eb::Resps::CopyBackWrData_UD_PD);
    driver.Quiesce();
    LUNATIC_CHECK(driver.driver.node.InspectHome(line).data == newData);
    LUNATIC_CHECK(trace.retiredHandles.size() == 2 && trace.retiredHandles.back() == newHandle);
}

LUNATIC_TEST(ProtocolAuditLifetimeSameLineAtomicReplacement)
{
    TestDriver driver(LifetimeOptions());
    LifetimeTrace trace(driver);
    constexpr uint64_t address = 0x35020;
    auto request = driver.Request(CHI::Eb::Opcodes::REQ::AtomicSwap, 4, 17, address);
    request.Size() = 2;
    driver.PushRequest(request);
    const auto oldDBID = driver.NextRSP(CHI::Eb::Opcodes::RSP::DBIDResp);
    SendAtomicOperand(driver, request, oldDBID.DBID());
    const auto oldResult = driver.NextDAT(CHI::Eb::Opcodes::DAT::CompData);
    LUNATIC_CHECK(oldResult.DBID() == oldDBID.DBID());
    const TransactionHandle oldHandle = trace.dataHandles.back();

    driver.PushRequest(request);
    RequireAdmitted(driver, 2);
    LUNATIC_CHECK(trace.retiredHandles.size() == 1 && trace.retiredHandles.front() == oldHandle);
    const auto newDBID = driver.NextRSP(CHI::Eb::Opcodes::RSP::DBIDResp);
    const TransactionHandle newHandle = trace.responseHandles.back();
    LUNATIC_CHECK(newHandle != oldHandle);
    SendAtomicOperand(driver, request, newDBID.DBID());
    const auto newResult = driver.NextDAT(CHI::Eb::Opcodes::DAT::CompData);
    LUNATIC_CHECK(newResult.DBID() == newDBID.DBID());
    driver.Quiesce();
    LUNATIC_CHECK(trace.retiredHandles.size() == 2 && trace.retiredHandles.back() == newHandle);
}
