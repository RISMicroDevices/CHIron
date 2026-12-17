#include "oracle_driver.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <vector>

using namespace CHI::Lunatic;
using namespace LunaticTest;

namespace {

    using TestDriver = CheckedDriver<Config256>;

    Options AuditOptions()
    {
        Options options;
        options.backend = BackendKind::AXI;
        options.subordinateId = 6;
        options.axiIdWidth = 1;
        options.axiOutstandingLimit = 2;
        options.inputQueueLimit = 32;
        options.outputQueueLimit = 32;
        options.memoryLatency = 0;
        options.poisonEnabled = false;
        options.dataCheckEnabled = false;
        options.dmtEnabled = false;
        options.dctEnabled = false;
        options.dwtEnabled = false;
        options.directPersistEnabled = false;
        return options;
    }

    LineData Pattern(uint8_t seed)
    {
        LineData data{};
        for (size_t index = 0; index < data.size(); ++index)
            data[index] = uint8_t(seed + index * 13 + index / 7);
        return data;
    }

    ByteEnables FullBytes()
    {
        ByteEnables enables{};
        enables.fill(1);
        return enables;
    }

    class AXITrace {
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
        std::vector<std::pair<NodeId, TransactionId>> retirements;

        explicit AXITrace(TestDriver& driver)
        {
            const auto events = driver.driver.node.GetEvents();
            events->OnAcceptedRXREQ.Register(
                Gravity::MakeListener<AcceptedRXREQEvent>("audit-axi-rxreq", 0,
                    [this](AcceptedRXREQEvent& event) { Record("rxreq", event); }));
            events->OnAcceptedRXRSP.Register(
                Gravity::MakeListener<AcceptedRXRSPEvent>("audit-axi-rxrsp", 0,
                    [this](AcceptedRXRSPEvent& event) { Record("rxrsp", event); }));
            events->OnAcceptedRXDAT.Register(
                Gravity::MakeListener<AcceptedRXDATEvent>("audit-axi-rxdat", 0,
                    [this](AcceptedRXDATEvent& event) { Record("rxdat", event); }));
            events->OnEmittedTXRSP.Register(
                Gravity::MakeListener<EmittedTXRSPEvent>("audit-axi-txrsp", 0,
                    [this](EmittedTXRSPEvent& event) { Record("txrsp", event); }));
            events->OnEmittedTXDAT.Register(
                Gravity::MakeListener<EmittedTXDATEvent>("audit-axi-txdat", 0,
                    [this](EmittedTXDATEvent& event) { Record("txdat", event); }));
            events->OnRetired.Register(
                Gravity::MakeListener<RetiredEvent>("audit-axi-retired", 0,
                    [this](RetiredEvent& event) {
                        Record("retired", event);
                        retirements.emplace_back(event.source, event.txnId);
                    }));
            events->OnError.Register(
                Gravity::MakeListener<ErrorEvent>("audit-axi-error", 0,
                    [this](ErrorEvent& event) { Record("error", event); }));
        }

        size_t Retired(NodeId source, TransactionId txnId) const
        {
            return size_t(std::count(retirements.begin(), retirements.end(),
                std::pair<NodeId, TransactionId>{ source, txnId }));
        }
    };

    struct ActiveWrite {
        TestDriver::REQ request;
        DataBufferId    dbid = 0;
        LineData        data{};
    };

    class AXIAudit {
    public:
        TestDriver                     driver;
        AXITrace                       trace;
        std::map<uint64_t, LineData>   memory;

        AXIAudit()
            : driver(AuditOptions())
            , trace(driver)
        {
        }

        void Tick()
        {
            driver.driver.Tick();
        }

        void Checkpoint(const char* step)
        {
            const auto& pmu = driver.driver.node.GetPerformanceCounters();
            std::cout << "checkpoint time=" << driver.driver.now << " step=" << step
                      << " admitted=" << pmu.admittedTransactions << " retired=" << pmu.retiredTransactions
                      << " aw=" << pmu.emittedTXAW << " w=" << pmu.emittedTXW
                      << " ar=" << pmu.emittedTXAR << " b=" << pmu.acceptedRXB
                      << " r=" << pmu.acceptedRXR << " inflight=" << driver.driver.node.HasInflight()
                      << " errors=" << driver.driver.node.GetErrors().size() << '\n';
            LUNATIC_CHECK(driver.driver.node.ValidateInvariants());
        }

        AXIAddress NextAR(uint64_t address)
        {
            driver.driver.Until([&] { return static_cast<bool>(driver.driver.node.PeekTXAR()); });
            const auto expected = driver.driver.node.PeekTXAR();
            const auto actual = driver.driver.node.PopTXAR();
            LUNATIC_CHECK(expected && actual && actual == expected);
            LUNATIC_CHECK(actual->address == address && actual->len == 1 && actual->size == 5 && actual->id < 2);
            std::cout << "axi-ar time=" << driver.driver.now << " id=" << actual->id
                      << " addr=0x" << std::hex << actual->address << std::dec
                      << " len=" << unsigned(actual->len) << " size=" << unsigned(actual->size) << '\n';
            return *actual;
        }

        AXIAddress NextAW(uint64_t address)
        {
            driver.driver.Until([&] { return static_cast<bool>(driver.driver.node.PeekTXAW()); });
            const auto expected = driver.driver.node.PeekTXAW();
            const auto actual = driver.driver.node.PopTXAW();
            LUNATIC_CHECK(expected && actual && actual == expected);
            LUNATIC_CHECK(actual->address == address && actual->len == 1 && actual->size == 5 && actual->id < 2);
            std::cout << "axi-aw time=" << driver.driver.now << " id=" << actual->id
                      << " addr=0x" << std::hex << actual->address << std::dec
                      << " len=" << unsigned(actual->len) << " size=" << unsigned(actual->size) << '\n';
            return *actual;
        }

        void NextW(const ActiveWrite& write, size_t beat)
        {
            driver.driver.Until([&] { return static_cast<bool>(driver.driver.node.PeekTXW()); });
            const auto expected = driver.driver.node.PeekTXW();
            LUNATIC_CHECK(expected);
            LUNATIC_CHECK(driver.driver.node.PeekTXW() == expected);
            const auto actual = driver.driver.node.PopTXW();
            LUNATIC_CHECK(actual && actual == expected);
            LUNATIC_CHECK(actual->last == (beat == 1));
            for (size_t index = 0; index < 32; ++index)
            {
                LUNATIC_CHECK(actual->data[index] == write.data[beat * 32 + index]);
                LUNATIC_CHECK(actual->strobes[index]);
            }
            std::cout << "axi-w time=" << driver.driver.now << " addr=0x" << std::hex
                      << write.request.Addr() << std::dec << " beat=" << beat
                      << " last=" << actual->last << '\n';
            if (actual->last)
                memory[write.request.Addr()] = write.data;
        }

        ActiveWrite StartWrite(NodeId source, TransactionId txnId, uint64_t address, const LineData& data)
        {
            ActiveWrite write;
            write.request = driver.Request(CHI::Eb::Opcodes::REQ::WriteNoSnpFull, source, txnId, address, false);
            write.data = data;
            driver.PushRequest(write.request);
            write.dbid = driver.NextRSP(CHI::Eb::Opcodes::RSP::DBIDResp).DBID();
            driver.WriteData(source, txnId, write.dbid, data, FullBytes(),
                CHI::Eb::Opcodes::DAT::NonCopyBackWrData);
            return write;
        }

        void SendR(const AXIAddress& address, size_t beat, bool last, AXIResp response = AXIResp::OKAY)
        {
            AXIReadData data;
            data.id = address.id;
            data.resp = response;
            data.last = last;
            const LineData& line = memory[address.address];
            for (size_t index = 0; index < 32; ++index)
                data.data[index] = line[beat * 32 + index];
            driver.driver.Until([&] { return driver.driver.node.PushRXR(data); });
            std::cout << "axi-r time=" << driver.driver.now << " id=" << data.id
                      << " addr=0x" << std::hex << address.address << std::dec << " beat=" << beat
                      << " last=" << data.last << " resp=" << unsigned(data.resp) << '\n';
            Tick();
        }

        void SendB(const AXIAddress& address, AXIResp response = AXIResp::OKAY)
        {
            const AXIWriteResponse data{ address.id, response };
            driver.driver.Until([&] { return driver.driver.node.PushRXB(data); });
            std::cout << "axi-b time=" << driver.driver.now << " id=" << data.id
                      << " addr=0x" << std::hex << address.address << std::dec
                      << " resp=" << unsigned(data.resp) << '\n';
            Tick();
        }

        DataBufferId ReadBeat(const TestDriver::REQ& request, const LineData& expected,
                              LineData& assembled, uint64_t& beatMask, uint8_t expectedError)
        {
            const auto data = driver.NextDAT(CHI::Eb::Opcodes::DAT::CompData);
            LUNATIC_CHECK(data.TgtID() == request.SrcID() && data.TxnID() == request.TxnID());
            LUNATIC_CHECK(data.RespErr() == expectedError);
            const size_t beat = data.DataID() / 2;
            LUNATIC_CHECK(beat < 2 && data.DataID() == beat * 2);
            LUNATIC_CHECK(!(beatMask & (uint64_t(1) << beat)));
            beatMask |= uint64_t(1) << beat;
            for (size_t index = 0; index < 32; ++index)
            {
                const uint8_t value = uint8_t(data.Data()[index / 8] >> ((index % 8) * 8));
                assembled[beat * 32 + index] = value;
                if (expectedError == CHI::Eb::RespErrs::OK)
                    LUNATIC_CHECK(value == expected[beat * 32 + index]);
            }
            return data.DBID();
        }

        void Drain(bool expectError = false)
        {
            driver.driver.Quiesce();
            for (auto& [requester, oracle] : driver.oracles)
            {
                (void)requester;
                LUNATIC_CHECK(!oracle->HasInflight());
            }
            LUNATIC_CHECK(driver.driver.node.ValidateInvariants());
            LUNATIC_CHECK(driver.driver.node.GetErrors().empty() != expectError);
            LUNATIC_CHECK(!driver.driver.node.HasInflight());
        }
    };

    void CheckUniqueRetirements(const AXITrace& trace, size_t expected)
    {
        LUNATIC_CHECK(trace.retirements.size() == expected);
        const std::set<std::pair<NodeId, TransactionId>> unique(trace.retirements.begin(), trace.retirements.end());
        LUNATIC_CHECK(unique.size() == expected);
    }

}

LUNATIC_TEST(ProtocolAuditAXIMixedCompletion)
{
    AXIAudit audit;
    auto& driver = audit.driver;
    constexpr uint64_t addressA = 0x70000;
    constexpr uint64_t addressB = 0x71000;
    constexpr uint64_t addressC = 0x72000;
    constexpr uint64_t addressW0 = 0x73000;
    constexpr uint64_t addressW1 = 0x74000;
    audit.memory[addressA] = Pattern(11);
    audit.memory[addressB] = Pattern(47);
    audit.memory[addressC] = Pattern(83);

    auto readA = driver.Request(CHI::Eb::Opcodes::REQ::ReadNoSnp, 4, 201, addressA, false);
    auto readB = driver.Request(CHI::Eb::Opcodes::REQ::ReadNoSnp, 5, 202, addressB, true);
    readB.Order() = 2;
    driver.PushRequest(readA);
    const auto arA = audit.NextAR(addressA);
    driver.PushRequest(readB);
    const auto receipt = driver.NextRSP(CHI::Eb::Opcodes::RSP::ReadReceipt);
    LUNATIC_CHECK(receipt.TgtID() == readB.SrcID() && receipt.TxnID() == readB.TxnID());
    const auto arB = audit.NextAR(addressB);
    LUNATIC_CHECK(arA.id != arB.id);

    auto write0 = audit.StartWrite(6, 203, addressW0, Pattern(119));
    const auto aw0 = audit.NextAW(addressW0);
    auto write1 = audit.StartWrite(7, 204, addressW1, Pattern(151));
    const auto aw1 = audit.NextAW(addressW1);
    LUNATIC_CHECK(aw0.id != aw1.id);
    for (size_t beat = 0; beat < 2; ++beat)
        audit.NextW(write0, beat);
    for (size_t beat = 0; beat < 2; ++beat)
        audit.NextW(write1, beat);
    audit.Checkpoint("two-awaits-and-two-write-bursts-accepted");

    auto readC = driver.Request(CHI::Eb::Opcodes::REQ::ReadNoSnp, 8, 205, addressC, false);
    driver.PushRequest(readC);
    for (size_t cycle = 0; cycle < 8; ++cycle)
    {
        LUNATIC_CHECK(!driver.driver.node.PeekTXAR());
        audit.Tick();
    }
    audit.SendR(arA, 0, false);
    audit.SendR(arB, 0, false);
    for (size_t cycle = 0; cycle < 4; ++cycle)
    {
        LUNATIC_CHECK(!driver.driver.node.PeekTXAR());
        audit.Tick();
    }
    audit.Checkpoint("third-read-blocked-while-both-ids-live");

    audit.SendR(arB, 1, true);
    const auto arC = audit.NextAR(addressC);
    LUNATIC_CHECK(arC.id == arB.id && arC.id != arA.id);
    audit.SendR(arA, 1, true);
    audit.Checkpoint("completed-read-id-reused-before-compack");

    std::map<TransactionId, LineData> assembled;
    std::map<TransactionId, uint64_t> beatMasks;
    DataBufferId heldDBID = 0;
    for (size_t index = 0; index < 4; ++index)
    {
        driver.driver.Until([&] { return static_cast<bool>(driver.driver.node.PeekTXDAT()); });
        const auto txnId = driver.driver.node.PeekTXDAT()->TxnID();
        if (txnId == readA.TxnID())
            audit.ReadBeat(readA, audit.memory[addressA], assembled[txnId], beatMasks[txnId],
                CHI::Eb::RespErrs::OK);
        else
        {
            LUNATIC_CHECK(txnId == readB.TxnID());
            heldDBID = audit.ReadBeat(readB, audit.memory[addressB], assembled[txnId], beatMasks[txnId],
                CHI::Eb::RespErrs::OK);
        }
    }
    LUNATIC_CHECK(beatMasks[readA.TxnID()] == 3 && beatMasks[readB.TxnID()] == 3);
    LUNATIC_CHECK(assembled[readA.TxnID()] == audit.memory[addressA]);
    LUNATIC_CHECK(assembled[readB.TxnID()] == audit.memory[addressB]);
    audit.Checkpoint("interleaved-read-data-disambiguated");

    audit.SendB(aw1);
    audit.SendB(aw0);
    std::set<TransactionId> writeComps;
    for (size_t index = 0; index < 2; ++index)
    {
        const auto comp = driver.NextRSP(CHI::Eb::Opcodes::RSP::Comp);
        LUNATIC_CHECK(comp.RespErr() == CHI::Eb::RespErrs::OK);
        LUNATIC_CHECK(comp.TxnID() == write0.request.TxnID() || comp.TxnID() == write1.request.TxnID());
        const auto& request = comp.TxnID() == write0.request.TxnID() ? write0.request : write1.request;
        LUNATIC_CHECK(comp.TgtID() == request.SrcID());
        LUNATIC_CHECK(writeComps.insert(comp.TxnID()).second);
    }
    LUNATIC_CHECK(audit.memory[addressW0] == write0.data && audit.memory[addressW1] == write1.data);

    audit.SendR(arC, 0, false);
    audit.SendR(arC, 1, true);
    for (size_t beat = 0; beat < 2; ++beat)
        audit.ReadBeat(readC, audit.memory[addressC], assembled[readC.TxnID()], beatMasks[readC.TxnID()],
            CHI::Eb::RespErrs::OK);
    LUNATIC_CHECK(beatMasks[readC.TxnID()] == 3 && assembled[readC.TxnID()] == audit.memory[addressC]);
    audit.Checkpoint("unrelated-operations-complete-with-compack-held");
    driver.driver.Until([&] {
        return driver.driver.node.GetPerformanceCounters().retiredTransactions >= 4;
    }, 32);
    audit.Checkpoint("unrelated-operations-retired-with-compack-held");

    LUNATIC_CHECK(audit.trace.Retired(readA.SrcID(), readA.TxnID()) == 1);
    LUNATIC_CHECK(audit.trace.Retired(readC.SrcID(), readC.TxnID()) == 1);
    LUNATIC_CHECK(audit.trace.Retired(write0.request.SrcID(), write0.request.TxnID()) == 1);
    LUNATIC_CHECK(audit.trace.Retired(write1.request.SrcID(), write1.request.TxnID()) == 1);
    LUNATIC_CHECK(audit.trace.Retired(readB.SrcID(), readB.TxnID()) == 0);
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().retiredTransactions == 4);
    CheckUniqueRetirements(audit.trace, 4);

    driver.CompAck(readB.SrcID(), heldDBID);
    audit.Drain();
    LUNATIC_CHECK(audit.trace.Retired(readB.SrcID(), readB.TxnID()) == 1);
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().retiredTransactions == 5);
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().acceptedRXR == 6);
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().acceptedRXB == 2);
    CheckUniqueRetirements(audit.trace, 5);
    audit.Checkpoint("mixed-axi-audit-drained");
}

LUNATIC_TEST(ProtocolAuditAXIEarlyRLASTContainment)
{
    AXIAudit audit;
    auto& driver = audit.driver;
    constexpr uint64_t badAddress = 0x80000;
    constexpr uint64_t goodAddress = 0x81000;
    constexpr uint64_t writeAddress = 0x82000;
    audit.memory[badAddress] = Pattern(19);
    audit.memory[goodAddress] = Pattern(59);

    auto badRead = driver.Request(CHI::Eb::Opcodes::REQ::ReadNoSnp, 4, 211, badAddress, false);
    auto goodRead = driver.Request(CHI::Eb::Opcodes::REQ::ReadNoSnp, 5, 212, goodAddress, false);
    driver.PushRequest(badRead);
    const auto badAR = audit.NextAR(badAddress);
    driver.PushRequest(goodRead);
    const auto goodAR = audit.NextAR(goodAddress);
    LUNATIC_CHECK(badAR.id != goodAR.id);
    auto write = audit.StartWrite(6, 213, writeAddress, Pattern(97));
    const auto aw = audit.NextAW(writeAddress);
    audit.NextW(write, 0);
    audit.NextW(write, 1);

    audit.SendR(goodAR, 0, false);
    audit.SendR(badAR, 0, true);
    audit.SendB(aw);
    audit.SendR(goodAR, 1, true);
    audit.Checkpoint("early-rlast-injected-among-legal-responses");

    std::map<TransactionId, LineData> assembled;
    std::map<TransactionId, uint64_t> beatMasks;
    for (size_t index = 0; index < 4; ++index)
    {
        driver.driver.Until([&] { return static_cast<bool>(driver.driver.node.PeekTXDAT()); });
        const auto txnId = driver.driver.node.PeekTXDAT()->TxnID();
        if (txnId == badRead.TxnID())
            audit.ReadBeat(badRead, audit.memory[badAddress], assembled[txnId], beatMasks[txnId],
                CHI::Eb::RespErrs::NDERR);
        else
        {
            LUNATIC_CHECK(txnId == goodRead.TxnID());
            audit.ReadBeat(goodRead, audit.memory[goodAddress], assembled[txnId], beatMasks[txnId],
                CHI::Eb::RespErrs::OK);
        }
    }
    LUNATIC_CHECK(beatMasks[badRead.TxnID()] == 3 && beatMasks[goodRead.TxnID()] == 3);
    LUNATIC_CHECK(assembled[goodRead.TxnID()] == audit.memory[goodAddress]);
    const auto comp = driver.NextRSP(CHI::Eb::Opcodes::RSP::Comp);
    LUNATIC_CHECK(comp.TgtID() == write.request.SrcID() && comp.TxnID() == write.request.TxnID());
    LUNATIC_CHECK(comp.RespErr() == CHI::Eb::RespErrs::OK);
    LUNATIC_CHECK(audit.memory[writeAddress] == write.data);

    audit.Drain(true);
    const auto& errors = driver.driver.node.GetErrors();
    LUNATIC_CHECK(errors.size() == 1);
    LUNATIC_CHECK(errors.front().reason == "early AXI RLAST");
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().retiredTransactions == 3);
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().acceptedRXR == 3);
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().acceptedRXB == 1);
    LUNATIC_CHECK(audit.trace.Retired(badRead.SrcID(), badRead.TxnID()) == 1);
    LUNATIC_CHECK(audit.trace.Retired(goodRead.SrcID(), goodRead.TxnID()) == 1);
    LUNATIC_CHECK(audit.trace.Retired(write.request.SrcID(), write.request.TxnID()) == 1);
    CheckUniqueRetirements(audit.trace, 3);
    audit.Checkpoint("early-rlast-contained-and-drained");
}
