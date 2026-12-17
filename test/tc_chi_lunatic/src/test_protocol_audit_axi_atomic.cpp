#include "oracle_driver.hpp"

#include <algorithm>
#include <bit>
#include <map>
#include <set>
#include <vector>

using namespace CHI::Lunatic;
using namespace LunaticTest;

namespace {

    Options AtomicAuditOptions()
    {
        Options options;
        options.backend = BackendKind::AXI;
        options.subordinateId = 6;
        options.axiIdWidth = 2;
        options.axiOutstandingLimit = 4;
        options.inputQueueLimit = 64;
        options.outputQueueLimit = 64;
        options.memoryLatency = 0;
        options.timing.atomicExecution = 3;
        options.poisonEnabled = false;
        options.dataCheckEnabled = false;
        options.dmtEnabled = false;
        options.dctEnabled = false;
        options.dwtEnabled = false;
        options.directPersistEnabled = false;
        return options;
    }

    LineData AtomicPattern(uint8_t seed)
    {
        LineData data{};
        for (size_t index = 0; index < data.size(); ++index)
            data[index] = uint8_t(seed + index * 17 + index / 3);
        return data;
    }

    ByteEnables AtomicFullBytes()
    {
        ByteEnables enables{};
        enables.fill(1);
        return enables;
    }

    uint64_t GetInteger(const LineData& data, size_t offset, size_t bytes)
    {
        uint64_t value = 0;
        for (size_t index = 0; index < bytes; ++index)
            value |= uint64_t(data[offset + index]) << (index * 8);
        return value;
    }

    void SetInteger(LineData& data, size_t offset, size_t bytes, uint64_t value)
    {
        for (size_t index = 0; index < bytes; ++index)
            data[offset + index] = uint8_t(value >> (index * 8));
    }

    template<typename config>
    class AtomicTrace {
        using Driver = CheckedDriver<config>;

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

        explicit AtomicTrace(Driver& driver)
        {
            const auto events = driver.driver.node.GetEvents();
            events->OnAcceptedRXREQ.Register(
                Gravity::MakeListener<AcceptedRXREQEvent>("audit-axi-atomic-rxreq", 0,
                    [this](AcceptedRXREQEvent& event) { Record("rxreq", event); }));
            events->OnAcceptedRXRSP.Register(
                Gravity::MakeListener<AcceptedRXRSPEvent>("audit-axi-atomic-rxrsp", 0,
                    [this](AcceptedRXRSPEvent& event) { Record("rxrsp", event); }));
            events->OnAcceptedRXDAT.Register(
                Gravity::MakeListener<AcceptedRXDATEvent>("audit-axi-atomic-rxdat", 0,
                    [this](AcceptedRXDATEvent& event) { Record("rxdat", event); }));
            events->OnEmittedTXRSP.Register(
                Gravity::MakeListener<EmittedTXRSPEvent>("audit-axi-atomic-txrsp", 0,
                    [this](EmittedTXRSPEvent& event) { Record("txrsp", event); }));
            events->OnEmittedTXDAT.Register(
                Gravity::MakeListener<EmittedTXDATEvent>("audit-axi-atomic-txdat", 0,
                    [this](EmittedTXDATEvent& event) { Record("txdat", event); }));
            events->OnRetired.Register(
                Gravity::MakeListener<RetiredEvent>("audit-axi-atomic-retired", 0,
                    [this](RetiredEvent& event) {
                        Record("retired", event);
                        retirements.emplace_back(event.source, event.txnId);
                    }));
            events->OnError.Register(
                Gravity::MakeListener<ErrorEvent>("audit-axi-atomic-error", 0,
                    [this](ErrorEvent& event) { Record("error", event); }));
        }

        size_t Retired(NodeId source, TransactionId txnId) const
        {
            return size_t(std::count(retirements.begin(), retirements.end(),
                std::pair<NodeId, TransactionId>{ source, txnId }));
        }
    };

    template<typename config>
    struct ActiveAtomic {
        using REQ = typename CheckedDriver<config>::REQ;

        REQ          request;
        DataBufferId dbid = 0;
        LineData     initial{};
        LineData     operands{};
        LineData     expectedWrite{};
        bool         combinedCompletion = false;
        uint8_t      dbidRespErr = CHI::Eb::RespErrs::OK;
    };

    template<typename config>
    struct ActiveWrite {
        using REQ = typename CheckedDriver<config>::REQ;

        REQ          request;
        DataBufferId dbid = 0;
        LineData     data{};
        bool         combinedCompletion = false;
        uint8_t      dbidRespErr = CHI::Eb::RespErrs::OK;
    };

    template<typename config>
    class AtomicAudit {
    public:
        using Driver = CheckedDriver<config>;
        using REQ = typename Driver::REQ;
        using Atomic = ActiveAtomic<config>;
        using Write = ActiveWrite<config>;

        static constexpr size_t bytes = config::dataWidth / 8;
        static constexpr size_t beats = LINE_SIZE / bytes;

        Driver                         driver;
        AtomicTrace<config>            trace;
        std::map<uint64_t, LineData>   memory;

        AtomicAudit()
            : driver(AtomicAuditOptions())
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
            std::cout << "checkpoint width=" << config::dataWidth << " time=" << driver.driver.now
                      << " step=" << step << " admitted=" << pmu.admittedTransactions
                      << " retired=" << pmu.retiredTransactions << " aw=" << pmu.emittedTXAW
                      << " w=" << pmu.emittedTXW << " ar=" << pmu.emittedTXAR
                      << " b=" << pmu.acceptedRXB << " r=" << pmu.acceptedRXR
                      << " inflight=" << driver.driver.node.HasInflight()
                      << " errors=" << driver.driver.node.GetErrors().size() << '\n';
            LUNATIC_CHECK(driver.driver.node.ValidateInvariants());
        }

        AXIAddress NextAR(uint64_t address)
        {
            driver.driver.Until([&] { return static_cast<bool>(driver.driver.node.PeekTXAR()); });
            const auto expected = driver.driver.node.PeekTXAR();
            const auto actual = driver.driver.node.PopTXAR();
            LUNATIC_CHECK(expected && actual && actual == expected);
            LUNATIC_CHECK(actual->address == address && size_t(actual->len) + 1 == beats);
            LUNATIC_CHECK(actual->size == std::countr_zero(bytes) && actual->id < 4);
            std::cout << "axi-ar time=" << driver.driver.now << " id=" << actual->id
                      << " addr=0x" << std::hex << actual->address << std::dec
                      << " len=" << unsigned(actual->len) << " size=" << unsigned(actual->size) << '\n';
            return *actual;
        }

        AXIAddress NextAW(std::optional<uint64_t> address = std::nullopt)
        {
            driver.driver.Until([&] { return static_cast<bool>(driver.driver.node.PeekTXAW()); });
            const auto expected = driver.driver.node.PeekTXAW();
            const auto actual = driver.driver.node.PopTXAW();
            LUNATIC_CHECK(expected && actual && actual == expected);
            LUNATIC_CHECK(!address || actual->address == *address);
            LUNATIC_CHECK(size_t(actual->len) + 1 == beats);
            LUNATIC_CHECK(actual->size == std::countr_zero(bytes) && actual->id < 4);
            std::cout << "axi-aw time=" << driver.driver.now << " id=" << actual->id
                      << " addr=0x" << std::hex << actual->address << std::dec
                      << " len=" << unsigned(actual->len) << " size=" << unsigned(actual->size) << '\n';
            return *actual;
        }

        void NextW(const LineData& expectedData, uint64_t address, size_t beat)
        {
            driver.driver.Until([&] { return static_cast<bool>(driver.driver.node.PeekTXW()); });
            const auto expected = driver.driver.node.PeekTXW();
            LUNATIC_CHECK(expected);
            LUNATIC_CHECK(driver.driver.node.PeekTXW() == expected);
            const auto actual = driver.driver.node.PopTXW();
            LUNATIC_CHECK(actual && actual == expected);
            LUNATIC_CHECK(beat < beats && actual->last == (beat + 1 == beats));
            for (size_t index = 0; index < bytes; ++index)
            {
                if (actual->data[index] != expectedData[beat * bytes + index])
                    std::cout << "axi-w-mismatch time=" << driver.driver.now << " addr=0x" << std::hex
                              << address << std::dec << " beat=" << beat << " index=" << index
                              << " actual=" << unsigned(actual->data[index])
                              << " expected=" << unsigned(expectedData[beat * bytes + index]) << '\n';
                LUNATIC_CHECK(actual->data[index] == expectedData[beat * bytes + index]);
                LUNATIC_CHECK(actual->strobes[index]);
            }
            std::cout << "axi-w time=" << driver.driver.now << " addr=0x" << std::hex
                      << address << std::dec << " beat=" << beat << " last=" << actual->last << '\n';
            if (actual->last)
                memory[address] = expectedData;
        }

        Atomic StartAtomic(uint16_t opcode, NodeId source, TransactionId txnId, uint64_t address,
                           uint8_t size, const LineData& initial, const LineData& operands,
                           const LineData& expectedWrite)
        {
            Atomic atomic;
            atomic.request = driver.Request(opcode, source, txnId, address, false);
            atomic.request.Size() = size;
            atomic.initial = initial;
            atomic.operands = operands;
            atomic.expectedWrite = expectedWrite;
            driver.PushRequest(atomic.request);
            driver.driver.Until([&] { return static_cast<bool>(driver.driver.node.PeekTXRSP()); });
            const uint16_t responseOpcode = driver.driver.node.PeekTXRSP()->Opcode();
            const auto response = driver.NextRSP(responseOpcode);
            LUNATIC_CHECK(responseOpcode == CHI::Eb::Opcodes::RSP::DBIDResp ||
                          responseOpcode == CHI::Eb::Opcodes::RSP::DBIDRespOrd ||
                          responseOpcode == CHI::Eb::Opcodes::RSP::CompDBIDResp);
            LUNATIC_CHECK(response.TgtID() == source && response.TxnID() == txnId);
            atomic.dbid = response.DBID();
            atomic.combinedCompletion = responseOpcode == CHI::Eb::Opcodes::RSP::CompDBIDResp;
            atomic.dbidRespErr = response.RespErr();
            return atomic;
        }

        void SendOperands(const Atomic& atomic)
        {
            const size_t windowBytes = size_t(1) << atomic.request.Size();
            const size_t windowOffset = (atomic.request.Addr() & ~(windowBytes - 1)) % LINE_SIZE;
            const size_t first = windowOffset / bytes;
            const size_t last = (windowOffset + windowBytes - 1) / bytes;
            uint64_t beatMask = 0;
            for (size_t beat = first; beat <= last; ++beat)
                beatMask |= uint64_t(1) << beat;
            ByteEnables enables{};
            for (size_t index = windowOffset; index < windowOffset + windowBytes; ++index)
                enables[index] = 1;
            for (size_t beat = first; beat <= last; ++beat)
            {
                typename Driver::DAT data{};
                data.SrcID() = atomic.request.SrcID();
                data.TgtID() = driver.home;
                data.HomeNID() = 0;
                data.TxnID() = atomic.dbid;
                data.DBID() = 0;
                data.Opcode() = CHI::Eb::Opcodes::DAT::NonCopyBackWrData;
                data.Resp() = 0;
                data.DataID() = beat * bytes / 16;
                data.CCID() = (atomic.request.Addr() >> 4) & 3;
                uint64_t dataCheck = 0;
                for (size_t index = 0; index < bytes; ++index)
                {
                    const size_t lineOffset = beat * bytes + index;
                    const uint8_t value = enables[lineOffset] ? atomic.operands[lineOffset] : 0;
                    if (enables[lineOffset])
                    {
                        data.Data()[index / 8] |= uint64_t(value) << ((index % 8) * 8);
                        data.BE() = uint64_t(data.BE()) | (uint64_t(1) << index);
                    }
                    dataCheck |= uint64_t(!bool(std::popcount(unsigned(value)) & 1)) << index;
                }
                if constexpr (Driver::DAT::hasDataCheck)
                    data.DataCheck() = dataCheck;
                driver.Oracle(atomic.request.SrcID()).WriteData(driver.driver.now, data);
                LUNATIC_CHECK(driver.driver.node.PushRXDAT(data));
            }
            driver.driver.Tick();
            std::cout << "atomic-operands time=" << driver.driver.now << " txn=" << atomic.request.TxnID()
                      << " dbid=" << atomic.dbid << " mask=0x" << std::hex << beatMask << std::dec << '\n';
        }

        Write StartWrite(NodeId source, TransactionId txnId, uint64_t address, const LineData& data)
        {
            Write write;
            write.request = driver.Request(CHI::Eb::Opcodes::REQ::WriteNoSnpFull,
                source, txnId, address, false);
            write.data = data;
            driver.PushRequest(write.request);
            driver.driver.Until([&] { return static_cast<bool>(driver.driver.node.PeekTXRSP()); });
            const uint16_t responseOpcode = driver.driver.node.PeekTXRSP()->Opcode();
            const auto response = driver.NextRSP(responseOpcode);
            LUNATIC_CHECK(responseOpcode == CHI::Eb::Opcodes::RSP::DBIDResp ||
                          responseOpcode == CHI::Eb::Opcodes::RSP::CompDBIDResp);
            write.dbid = response.DBID();
            write.combinedCompletion = responseOpcode == CHI::Eb::Opcodes::RSP::CompDBIDResp;
            write.dbidRespErr = response.RespErr();
            driver.WriteData(source, txnId, write.dbid, data, AtomicFullBytes(),
                CHI::Eb::Opcodes::DAT::NonCopyBackWrData);
            return write;
        }

        void SendR(const AXIAddress& address, size_t beat, AXIResp response = AXIResp::OKAY)
        {
            LUNATIC_CHECK(beat < beats);
            AXIReadData data;
            data.id = address.id;
            data.resp = response;
            data.last = beat + 1 == beats;
            const LineData& line = memory[address.address];
            for (size_t index = 0; index < bytes; ++index)
                data.data[index] = line[beat * bytes + index];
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

        void ExpectRead(const REQ& request, const LineData& expected)
        {
            LineData assembled{};
            for (size_t beat = 0; beat < beats; ++beat)
            {
                const auto data = driver.NextDAT(CHI::Eb::Opcodes::DAT::CompData);
                LUNATIC_CHECK(data.TgtID() == request.SrcID() && data.TxnID() == request.TxnID());
                LUNATIC_CHECK(data.RespErr() == CHI::Eb::RespErrs::OK);
                LUNATIC_CHECK(data.DataID() == beat * bytes / 16);
                for (size_t index = 0; index < bytes; ++index)
                    assembled[beat * bytes + index] = uint8_t(data.Data()[index / 8] >> ((index % 8) * 8));
            }
            LUNATIC_CHECK(assembled == expected);
        }

        void ExpectAtomicResult(const Atomic& atomic, uint8_t expectedError = CHI::Eb::RespErrs::OK)
        {
            const auto data = driver.NextDAT(CHI::Eb::Opcodes::DAT::CompData);
            const bool compare = atomic.request.Opcode() == CHI::Eb::Opcodes::REQ::AtomicCompare;
            const size_t operandBytes = compare ? (size_t(1) << atomic.request.Size()) / 2
                                                : size_t(1) << atomic.request.Size();
            const size_t address = atomic.request.Addr() % LINE_SIZE;
            const size_t offset = address / bytes * bytes;
            LUNATIC_CHECK(data.TgtID() == atomic.request.SrcID() && data.TxnID() == atomic.request.TxnID());
            std::cout << "atomic-result-flit time=" << driver.driver.now << " txn=" << data.TxnID()
                      << " resp=" << unsigned(data.Resp()) << " respErr=" << unsigned(data.RespErr())
                      << " dataId=" << unsigned(data.DataID()) << " ccid=" << unsigned(data.CCID())
                      << " dbid=" << data.DBID() << '\n';
            LUNATIC_CHECK(data.Resp() == CHI::Eb::Resps::CompData_I && data.RespErr() == expectedError);
            LUNATIC_CHECK(data.DataID() == offset / 16);
            LUNATIC_CHECK(data.CCID() == ((atomic.request.Addr() >> 4) & 3));
            for (size_t index = 0; index < operandBytes; ++index)
            {
                const size_t packetIndex = address - offset + index;
                LUNATIC_CHECK(uint8_t(data.Data()[packetIndex / 8] >> ((packetIndex % 8) * 8)) ==
                              atomic.initial[address + index]);
            }
            std::cout << "atomic-result time=" << driver.driver.now << " txn=" << atomic.request.TxnID()
                      << " error=" << unsigned(expectedError) << " bytes=" << operandBytes << '\n';
        }

        void ExpectAtomicCompletion(const Atomic& atomic, uint8_t expectedError = CHI::Eb::RespErrs::OK)
        {
            if (atomic.combinedCompletion)
            {
                LUNATIC_CHECK(atomic.dbidRespErr == expectedError);
                return;
            }
            const auto comp = driver.NextRSP(CHI::Eb::Opcodes::RSP::Comp);
            LUNATIC_CHECK(comp.TgtID() == atomic.request.SrcID() && comp.TxnID() == atomic.request.TxnID());
            LUNATIC_CHECK(comp.RespErr() == expectedError);
        }

        void ExpectWriteCompletion(const Write& write)
        {
            if (write.combinedCompletion)
            {
                LUNATIC_CHECK(write.dbidRespErr == CHI::Eb::RespErrs::OK);
                return;
            }
            const auto comp = driver.NextRSP(CHI::Eb::Opcodes::RSP::Comp);
            LUNATIC_CHECK(comp.TgtID() == write.request.SrcID() && comp.TxnID() == write.request.TxnID());
            LUNATIC_CHECK(comp.RespErr() == CHI::Eb::RespErrs::OK);
        }

        void ExpectNoAW(size_t cycles)
        {
            for (size_t cycle = 0; cycle < cycles; ++cycle)
            {
                LUNATIC_CHECK(!driver.driver.node.PeekTXAW());
                Tick();
            }
        }

        void Drain()
        {
            driver.driver.Quiesce();
            for (auto& [requester, oracle] : driver.oracles)
            {
                (void)requester;
                LUNATIC_CHECK(!oracle->HasInflight());
            }
            LUNATIC_CHECK(driver.driver.node.ValidateInvariants());
            LUNATIC_CHECK(driver.driver.node.GetErrors().empty());
            LUNATIC_CHECK(!driver.driver.node.HasInflight());
        }
    };

    template<typename config>
    void CheckRetirements(const AtomicTrace<config>& trace, size_t expected)
    {
        LUNATIC_CHECK(trace.retirements.size() == expected);
        const std::set<std::pair<NodeId, TransactionId>> unique(trace.retirements.begin(), trace.retirements.end());
        LUNATIC_CHECK(unique.size() == expected);
    }

    template<typename config>
    void RunCompareCell(bool successful)
    {
        AtomicAudit<config> audit;
        auto& driver = audit.driver;
        constexpr uint64_t lineAddress = 0x92000;
        constexpr uint64_t address = lineAddress + 24;
        LineData initial = AtomicPattern(29);
        LineData operands = AtomicPattern(173);
        const uint64_t compareValue = 0x11223344;
        const uint64_t swapValue = 0x55667788;
        SetInteger(initial, 24, 4, compareValue);
        SetInteger(operands, 24, 4, successful ? compareValue : compareValue + 1);
        SetInteger(operands, 28, 4, swapValue);
        LineData expectedWrite = initial;
        if (successful)
            SetInteger(expectedWrite, 24, 4, swapValue);
        audit.memory[lineAddress] = initial;
        std::cout << "compare-cell width=" << config::dataWidth << " successful=" << successful << '\n';

        auto atomic = audit.StartAtomic(CHI::Eb::Opcodes::REQ::AtomicCompare, 4, 401,
            address, 3, initial, operands, expectedWrite);
        audit.SendOperands(atomic);
        const auto ar = audit.NextAR(lineAddress);
        for (size_t beat = 0; beat < audit.beats; ++beat)
            audit.SendR(ar, beat);
        audit.Checkpoint("compare-read-and-operands-complete");

        if (successful)
        {
            const auto aw = audit.NextAW(lineAddress);
            for (size_t beat = 0; beat < audit.beats; ++beat)
                audit.NextW(expectedWrite, lineAddress, beat);
            audit.SendB(aw);
        }
        else
        {
            audit.ExpectNoAW(8);
        }
        audit.ExpectAtomicResult(atomic);
        audit.Drain();
        LUNATIC_CHECK(audit.memory[lineAddress] == expectedWrite);
        LUNATIC_CHECK(audit.trace.Retired(4, 401) == 1);
        CheckRetirements(audit.trace, 1);
        audit.Checkpoint("compare-cell-drained");
    }

}

LUNATIC_TEST(ProtocolAuditAXIAtomicMixedCompletion)
{
    AtomicAudit<Config256> audit;
    auto& driver = audit.driver;
    constexpr uint64_t storeAddress = 0x90020;
    constexpr uint64_t swapAddress = 0x91008;
    constexpr uint64_t readAddress = 0x93000;
    constexpr uint64_t writeAddress = 0x94000;
    constexpr uint64_t storeLine = 0x90000;
    constexpr uint64_t swapLine = 0x91000;

    LineData storeInitial = AtomicPattern(11);
    LineData storeOperands{};
    SetInteger(storeInitial, 0x20, 4, 5);
    SetInteger(storeOperands, 0x20, 4, 7);
    LineData storeExpected = storeInitial;
    SetInteger(storeExpected, 0x20, 4, 12);
    LineData swapInitial = AtomicPattern(47);
    LineData swapOperands = AtomicPattern(181);
    LineData swapExpected = swapInitial;
    for (size_t index = 8; index < 16; ++index)
        swapExpected[index] = swapOperands[index];
    audit.memory[storeLine] = storeInitial;
    audit.memory[swapLine] = swapInitial;
    audit.memory[readAddress] = AtomicPattern(83);

    auto store = audit.StartAtomic(CHI::Eb::Opcodes::REQ::AtomicStore::ADD, 4, 301,
        storeAddress, 2, storeInitial, storeOperands, storeExpected);
    auto swap = audit.StartAtomic(CHI::Eb::Opcodes::REQ::AtomicSwap, 5, 302,
        swapAddress, 3, swapInitial, swapOperands, swapExpected);
    const auto storeAR = audit.NextAR(storeLine);
    audit.SendOperands(swap);
    const auto swapAR = audit.NextAR(swapLine);
    LUNATIC_CHECK(storeAR.id != swapAR.id);

    audit.SendR(swapAR, 0);
    audit.SendR(storeAR, 0);
    audit.ExpectNoAW(4);
    audit.Checkpoint("atomics-await-missing-read-or-operand");

    auto read = driver.Request(CHI::Eb::Opcodes::REQ::ReadNoSnp, 8, 303, readAddress, false);
    driver.PushRequest(read);
    const auto readAR = audit.NextAR(readAddress);
    audit.SendR(readAR, 0);
    audit.SendR(storeAR, 1);
    audit.ExpectNoAW(4);
    audit.Checkpoint("store-read-complete-before-operand");
    audit.SendR(swapAR, 1);
    audit.SendOperands(store);
    audit.SendR(readAR, 1);
    audit.ExpectRead(read, audit.memory[readAddress]);
    audit.Checkpoint("atomic-and-independent-reads-interleaved");

    const auto atomicAW0 = audit.NextAW();
    const auto atomicAW1 = audit.NextAW();
    LUNATIC_CHECK((atomicAW0.address == storeLine && atomicAW1.address == swapLine) ||
                  (atomicAW0.address == swapLine && atomicAW1.address == storeLine));
    const auto storeAW = atomicAW0.address == storeLine ? atomicAW0 : atomicAW1;
    const auto swapAW = atomicAW0.address == swapLine ? atomicAW0 : atomicAW1;
    auto write = audit.StartWrite(9, 304, writeAddress, AtomicPattern(127));
    const auto writeAW = audit.NextAW(writeAddress);
    LUNATIC_CHECK(storeAW.id != swapAW.id);

    for (const auto& aw : { atomicAW0, atomicAW1 })
        for (size_t beat = 0; beat < 2; ++beat)
        {
            const LineData& expected = aw.address == storeLine ? storeExpected : swapExpected;
            audit.NextW(expected, aw.address, beat);
        }
    for (size_t beat = 0; beat < 2; ++beat)
        audit.NextW(write.data, writeAddress, beat);
    audit.Checkpoint("atomic-result-writes-serialized");

    audit.SendB(writeAW);
    audit.SendB(atomicAW1);
    audit.SendB(atomicAW0);
    std::set<TransactionId> completions;
    const size_t completionCount = !store.combinedCompletion + !write.combinedCompletion;
    for (size_t index = 0; index < completionCount; ++index)
    {
        driver.driver.Until([&] { return static_cast<bool>(driver.driver.node.PeekTXRSP()); });
        const auto txnId = driver.driver.node.PeekTXRSP()->TxnID();
        if (txnId == store.request.TxnID())
            audit.ExpectAtomicCompletion(store);
        else
        {
            LUNATIC_CHECK(txnId == write.request.TxnID());
            audit.ExpectWriteCompletion(write);
        }
        LUNATIC_CHECK(completions.insert(txnId).second);
    }
    audit.ExpectAtomicResult(swap);
    audit.Drain();
    LUNATIC_CHECK(audit.memory[storeLine] == storeExpected);
    LUNATIC_CHECK(audit.memory[swapLine] == swapExpected);
    LUNATIC_CHECK(audit.memory[writeAddress] == write.data);
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().acceptedRXR == 6);
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().acceptedRXB == 3);
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().retiredTransactions == 4);
    CheckRetirements(audit.trace, 4);
    audit.Checkpoint("mixed-atomic-audit-drained");
}

LUNATIC_TEST(ProtocolAuditAXIAtomicReadErrorIsolation)
{
    for (const AXIResp error : { AXIResp::SLVERR, AXIResp::DECERR })
    {
        AtomicAudit<Config256> audit;
        constexpr uint64_t badLine = 0xa0000;
        constexpr uint64_t goodLine = 0xa1000;
        constexpr uint64_t badAddress = badLine + 8;
        constexpr uint64_t goodAddress = goodLine + 0x20;
        LineData badInitial = AtomicPattern(19);
        LineData badOperands = AtomicPattern(197);
        LineData goodInitial = AtomicPattern(59);
        LineData goodOperands{};
        SetInteger(goodInitial, 0x20, 4, 9);
        SetInteger(goodOperands, 0x20, 4, 4);
        LineData goodExpected = goodInitial;
        SetInteger(goodExpected, 0x20, 4, 13);
        audit.memory[badLine] = badInitial;
        audit.memory[goodLine] = goodInitial;
        std::cout << "atomic-read-error-cell resp=" << unsigned(error) << '\n';

        auto bad = audit.StartAtomic(CHI::Eb::Opcodes::REQ::AtomicSwap, 4, 311,
            badAddress, 3, badInitial, badOperands, badInitial);
        auto good = audit.StartAtomic(CHI::Eb::Opcodes::REQ::AtomicStore::ADD, 5, 312,
            goodAddress, 2, goodInitial, goodOperands, goodExpected);
        audit.SendOperands(bad);
        const auto badAR = audit.NextAR(badLine);
        const auto goodAR = audit.NextAR(goodLine);
        audit.SendOperands(good);
        audit.SendR(badAR, 0);
        audit.SendR(goodAR, 0);
        audit.SendR(badAR, 1, error);
        audit.SendR(goodAR, 1);

        const auto goodAW = audit.NextAW(goodLine);
        audit.ExpectNoAW(8);
        audit.Checkpoint("failed-atomic-has-no-result-write");
        for (size_t beat = 0; beat < 2; ++beat)
            audit.NextW(goodExpected, goodLine, beat);
        audit.SendB(goodAW);
        audit.ExpectAtomicResult(bad, CHI::Eb::RespErrs::NDERR);
        audit.ExpectAtomicCompletion(good);
        audit.Drain();
        LUNATIC_CHECK(audit.memory[badLine] == badInitial);
        LUNATIC_CHECK(audit.memory[goodLine] == goodExpected);
        LUNATIC_CHECK(audit.driver.driver.node.GetPerformanceCounters().retiredTransactions == 2);
        LUNATIC_CHECK(audit.trace.Retired(4, 311) == 1 && audit.trace.Retired(5, 312) == 1);
        CheckRetirements(audit.trace, 2);
        audit.Checkpoint("atomic-read-error-isolated");
    }
}

LUNATIC_TEST(ProtocolAuditAXIAtomicCompareAllWidths)
{
    for (const bool successful : { false, true })
    {
        RunCompareCell<Config128>(successful);
        RunCompareCell<Config256>(successful);
        RunCompareCell<Config512>(successful);
    }
}
