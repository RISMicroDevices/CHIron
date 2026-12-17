#include "oracle_driver.hpp"

#include <algorithm>
#include <limits>
#include <map>

using namespace CHI::Lunatic;
using namespace LunaticTest;

namespace {

    using TestDriver = CheckedDriver<Config256>;

    LineData VictimPattern(uint8_t seed)
    {
        LineData data{};
        for (size_t index = 0; index < data.size(); ++index)
            data[index] = uint8_t(seed + index * 13);
        return data;
    }

    ByteEnables VictimFullBytes()
    {
        ByteEnables enables{};
        enables.fill(1);
        return enables;
    }

    class AuditBackend {
        std::map<LineKey, LineData> lines;
        SNOracle<Config256>         oracle{ 2, 6 };
        bool                        retryNext = false;
        bool                        delayGrant = false;
        uint8_t                     retryCreditType = 0;

        void SendResponse(TestDriver& driver, TestDriver::RSP response)
        {
            oracle.Response(driver.driver.now, response);
            LUNATIC_CHECK(driver.driver.node.PushRXRSP(response));
            driver.driver.Tick();
        }

        void SendRead(TestDriver& driver, const TestDriver::REQ& request)
        {
            const LineKey line = LineKey::FromAddress(request.Addr(), request.NS());
            const LineData data = Read(line);
            for (size_t beat = 0; beat < 2; ++beat)
            {
                TestDriver::DAT response{};
                response.SrcID() = 6;
                response.TgtID() = 2;
                response.HomeNID() = 2;
                response.TxnID() = request.TxnID();
                response.Opcode() = CHI::Eb::Opcodes::DAT::CompData;
                response.Resp() = CHI::Eb::Resps::CompData_I;
                response.DataID() = beat * 2;
                response.CCID() = (request.Addr() >> 4) & 3;
                for (size_t index = 0; index < 32; ++index)
                    response.Data()[index / 8] |= uint64_t(data[beat * 32 + index]) << ((index % 8) * 8);
                oracle.Data(driver.driver.now, response);
                LUNATIC_CHECK(driver.driver.node.PushRXDAT(response));
            }
            driver.driver.Tick();
        }

        void HandleWrite(TestDriver& driver, const TestDriver::REQ& request)
        {
            const LineKey line = LineKey::FromAddress(request.Addr(), request.NS());
            TestDriver::RSP response{};
            response.SrcID() = 6;
            response.TgtID() = 2;
            response.TxnID() = request.TxnID();
            response.DBID() = 77;
            response.Opcode() = CHI::Eb::Opcodes::RSP::DBIDResp;
            SendResponse(driver, response);

            LineData update = Read(line);
            for (size_t beat = 0; beat < 2; ++beat)
            {
                const auto data = driver.driver.NextDAT(CHI::Eb::Opcodes::DAT::NonCopyBackWrData);
                oracle.WriteData(driver.driver.now, data);
                LUNATIC_CHECK(data.TgtID() == 6 && data.TxnID() == 77 && data.DBID() == 0);
                const size_t offset = size_t(data.DataID()) * 16;
                LUNATIC_CHECK(offset == beat * 32);
                std::cout << "backend-write-data time=" << driver.driver.now << " line=0x" << std::hex
                          << line.address << std::dec << " beat=" << beat << " be=0x" << std::hex
                          << uint64_t(data.BE()) << std::dec << " bytes="
                          << unsigned(uint8_t(data.Data()[0])) << ','
                          << unsigned(uint8_t(data.Data()[0] >> 8)) << ','
                          << unsigned(uint8_t(data.Data()[0] >> 16)) << ','
                          << unsigned(uint8_t(data.Data()[0] >> 24)) << '\n';
                for (size_t index = 0; index < 32; ++index)
                {
                    if ((uint64_t(data.BE()) >> index) & 1)
                        update[offset + index] = uint8_t(data.Data()[index / 8] >> ((index % 8) * 8));
                }
            }
            lines[line] = update;
            ++writeCompletions[line];
            std::cout << "backend-write-complete time=" << driver.driver.now
                      << " line=0x" << std::hex << line.address << std::dec
                      << " txn=" << request.TxnID() << '\n';
            response.Opcode() = CHI::Eb::Opcodes::RSP::Comp;
            SendResponse(driver, response);
        }

    public:
        std::map<LineKey, size_t> writeAttempts;
        std::map<LineKey, size_t> writeCompletions;

        LineData Read(const LineKey& line) const
        {
            const auto it = lines.find(line);
            return it == lines.end() ? LineData{} : it->second;
        }

        void Write(const LineKey& line, const LineData& data) { lines[line] = data; }

        void RetryNextWrite() { retryNext = true; }

        void Step(TestDriver& driver)
        {
            if (!driver.driver.node.PeekTXREQ())
                return;
            const auto request = driver.driver.node.PopTXREQ();
            LUNATIC_CHECK(request);
            oracle.Request(driver.driver.now, *request);
            const LineKey line = LineKey::FromAddress(request->Addr(), request->NS());
            std::cout << "backend-request time=" << driver.driver.now << " line=0x" << std::hex
                      << line.address << std::dec << " opcode=" << request->Opcode()
                      << " txn=" << request->TxnID() << " allowRetry=" << unsigned(request->AllowRetry())
                      << " creditType=" << unsigned(request->PCrdType()) << '\n';

            if (request->Opcode() == CHI::Eb::Opcodes::REQ::ReadNoSnp)
            {
                SendRead(driver, *request);
                return;
            }
            LUNATIC_CHECK(request->Opcode() == CHI::Eb::Opcodes::REQ::WriteNoSnpFull ||
                          request->Opcode() == CHI::Eb::Opcodes::REQ::WriteNoSnpPtl);
            ++writeAttempts[line];
            if (retryNext)
            {
                retryNext = false;
                delayGrant = true;
                retryCreditType = request->PCrdType();
                TestDriver::RSP retry{};
                retry.SrcID() = 6;
                retry.TgtID() = 2;
                retry.TxnID() = request->TxnID();
                retry.Opcode() = CHI::Eb::Opcodes::RSP::RetryAck;
                retry.PCrdType() = request->PCrdType();
                std::cout << "backend-retry time=" << driver.driver.now << " line=0x" << std::hex
                          << line.address << std::dec << " txn=" << request->TxnID() << '\n';
                SendResponse(driver, retry);
                return;
            }
            HandleWrite(driver, *request);
        }

        void Grant(TestDriver& driver)
        {
            LUNATIC_CHECK(delayGrant);
            delayGrant = false;
            TestDriver::RSP grant{};
            grant.SrcID() = 6;
            grant.TgtID() = 2;
            grant.Opcode() = CHI::Eb::Opcodes::RSP::PCrdGrant;
            grant.PCrdType() = retryCreditType;
            oracle.Response(driver.driver.now, grant);
            LUNATIC_CHECK(driver.driver.node.PushRXRSP(grant));
            std::cout << "backend-grant time=" << driver.driver.now
                      << " creditType=" << unsigned(retryCreditType) << '\n';
            driver.driver.Tick();
        }

        bool HasInflight() const noexcept { return oracle.HasInflight(); }
    };

    void Copyback(TestDriver& driver, NodeId source, TransactionId txnId,
                  const LineKey& line, const LineData& data)
    {
        driver.PushRequest(driver.Request(CHI::Eb::Opcodes::REQ::WriteBackFull, source, txnId, line.address));
        const auto response = driver.NextRSP(CHI::Eb::Opcodes::RSP::CompDBIDResp);
        driver.WriteData(source, txnId, response.DBID(), data, VictimFullBytes(),
            CHI::Eb::Opcodes::DAT::CopyBackWrData, CHI::Eb::Resps::CopyBackWrData_UD_PD);
    }

    LineData ReceiveRead(TestDriver& driver, NodeId source)
    {
        LineData result{};
        DataBufferId dbid = 0;
        for (size_t beat = 0; beat < 2; ++beat)
        {
            const auto data = driver.NextDAT(CHI::Eb::Opcodes::DAT::CompData);
            LUNATIC_CHECK(data.DataID() == beat * 2);
            for (size_t index = 0; index < 32; ++index)
                result[beat * 32 + index] = uint8_t(data.Data()[index / 8] >> ((index % 8) * 8));
            dbid = data.DBID();
        }
        driver.CompAck(source, dbid);
        return result;
    }

    void DrainFull(TestDriver& driver, AuditBackend& backend,
                   std::map<NodeId, LineData>& readData)
    {
        std::map<NodeId, uint8_t> readMasks;
        for (size_t cycle = 0; cycle < 1000; ++cycle)
        {
            while (driver.driver.node.PeekTXSNP())
            {
                const auto snoop = driver.NextSNP(driver.driver.node.PeekTXSNP()->flit.Opcode());
                LUNATIC_CHECK(snoop.flit.Opcode() == CHI::Eb::Opcodes::SNP::SnpCleanInvalid ||
                              snoop.flit.Opcode() == CHI::Eb::Opcodes::SNP::SnpUnique);
                const LineKey line = LineKey::FromAddress(uint64_t(snoop.flit.Addr()) << 3, snoop.flit.NS());
                const LineData responseData = backend.Read(line);
                const auto home = driver.driver.node.InspectHome(line);
                std::cout << "victim-snoop time=" << driver.driver.now << " target=" << snoop.target
                          << " line=0x" << std::hex << line.address << std::dec
                          << " homeValid=" << home.valid << " homeDirty=" << home.dirty
                          << " backendBytes=" << unsigned(responseData[0]) << ','
                          << unsigned(responseData[1]) << ',' << unsigned(responseData[2]) << ','
                          << unsigned(responseData[3]) << " homeBytes=" << unsigned(home.data[0]) << ','
                          << unsigned(home.data[1]) << ',' << unsigned(home.data[2]) << ','
                          << unsigned(home.data[3]) << '\n';
                driver.SnoopData(snoop.target, snoop.flit.TxnID(), responseData,
                    CHI::Eb::Resps::SnpRespData_I_PD);
            }
            backend.Step(driver);
            while (driver.driver.node.PeekTXDAT())
            {
                const auto data = driver.NextDAT(CHI::Eb::Opcodes::DAT::CompData);
                const size_t offset = size_t(data.DataID()) * 16;
                LUNATIC_CHECK(offset == 0 || offset == 32);
                LineData& line = readData[data.TgtID()];
                for (size_t index = 0; index < 32; ++index)
                    line[offset + index] = uint8_t(data.Data()[index / 8] >> ((index % 8) * 8));
                uint8_t& mask = readMasks[data.TgtID()];
                const uint8_t bit = offset == 0 ? 1 : 2;
                LUNATIC_CHECK(!(mask & bit));
                mask |= bit;
                if (mask == 3)
                    driver.CompAck(data.TgtID(), data.DBID());
            }
            if (driver.driver.node.Drain())
            {
                LUNATIC_CHECK(!backend.HasInflight());
                LUNATIC_CHECK(driver.driver.node.ValidateInvariants());
                LUNATIC_CHECK(driver.driver.node.GetErrors().empty());
                return;
            }
            driver.driver.Tick();
        }
        throw std::runtime_error("full-core victim audit failed to drain");
    }

    Response InternalResponse(TransactionId txnId, uint16_t opcode)
    {
        Response response{};
        response.source = 6;
        response.target = 2;
        response.txnId = txnId;
        response.dbid = 77;
        response.opcode = opcode;
        return response;
    }

}

LUNATIC_TEST(ProtocolAuditVictimFullCoreDelayedSpillCredit)
{
    Options options;
    options.backend = BackendKind::CHI;
    options.subordinateId = 6;
    options.policy = PolicyKind::Inclusive;
    options.slcSets = 1;
    options.slcWays = 1;
    options.structure.memoryResourceLimit = 1;
    options.structure.refillResourceLimit = 1;
    options.structure.snoopResourceLimit = 1;
    options.structure.responseResourceLimit = 1;
    TestDriver driver(options);
    AuditBackend backend;
    const LineKey a = LineKey::FromAddress(0x40000, false);
    const LineKey b = LineKey::FromAddress(0x40040, false);
    const LineKey c = LineKey::FromAddress(0x40080, false);
    const LineData dataA = VictimPattern(17);
    const LineData dataB = VictimPattern(83);
    const LineData dataC = VictimPattern(149);
    backend.Write(a, VictimPattern(3));
    backend.Write(b, VictimPattern(5));
    backend.Write(c, dataC);

    Copyback(driver, 9, 40, a, dataA);
    driver.Quiesce();
    driver.PushRequest(driver.Request(CHI::Eb::Opcodes::REQ::ReadUnique, 5, 41, a.address, true));
    LUNATIC_CHECK(ReceiveRead(driver, 5) == dataA);
    driver.Quiesce();

    Copyback(driver, 6, 42, b, dataB);
    const auto victimSnoop = driver.NextSNP(CHI::Eb::Opcodes::SNP::SnpCleanInvalid);
    LUNATIC_CHECK(victimSnoop.target == 5);
    driver.PushRequest(driver.Request(CHI::Eb::Opcodes::REQ::ReadUnique, 7, 43, a.address, true));
    driver.PushRequest(driver.Request(CHI::Eb::Opcodes::REQ::ReadUnique, 8, 44, c.address, true));
    driver.SnoopData(5, victimSnoop.flit.TxnID(), dataA, CHI::Eb::Resps::SnpRespData_I_PD);
    driver.driver.Until([&] {
        return driver.driver.node.GetPerformanceCounters().admittedTransactions == 5;
    }, 32);

    backend.RetryNextWrite();
    backend.Step(driver);
    LUNATIC_CHECK(backend.writeAttempts[a] == 1);
    for (size_t cycle = 0; cycle < 8; ++cycle)
        driver.driver.Tick();
    LUNATIC_CHECK(!driver.driver.node.PeekTXREQ());
    LUNATIC_CHECK(!driver.driver.node.PeekTXDAT());
    LUNATIC_CHECK(!driver.driver.node.PeekTXSNP());
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().retiredTransactions == 2);
    LUNATIC_CHECK(driver.driver.node.ValidateInvariants());
    LUNATIC_CHECK(driver.driver.node.GetErrors().empty());
    std::cout << "delayed-credit-state time=" << driver.driver.now
              << " admitted=" << driver.driver.node.GetPerformanceCounters().admittedTransactions
              << " retired=" << driver.driver.node.GetPerformanceCounters().retiredTransactions << '\n';

    backend.Grant(driver);
    std::map<NodeId, LineData> readData;
    DrainFull(driver, backend, readData);
    LUNATIC_CHECK(backend.writeAttempts[a] == 2);
    LUNATIC_CHECK(backend.writeCompletions[a] == 1);
    LUNATIC_CHECK(backend.Read(a) == dataA);
    LUNATIC_CHECK(readData[7] == dataA);
    LUNATIC_CHECK(readData[8] == dataC);
    LUNATIC_CHECK(driver.driver.node.InspectRequester(a, 5) == CacheState::I);
    LUNATIC_CHECK(driver.driver.node.InspectRequester(a, 7) == CacheState::UC);
    LUNATIC_CHECK(driver.driver.node.InspectRequester(c, 8) == CacheState::I);
    LUNATIC_CHECK(!driver.driver.node.InspectHome(c).valid);
    LUNATIC_CHECK(backend.writeCompletions[c] == 1);
    const LineData actualC = backend.Read(c);
    if (actualC != dataC)
    {
        for (size_t index = 0; index < actualC.size(); ++index)
            std::cout << "c-data index=" << index << " actual=" << unsigned(actualC[index])
                      << " expected=" << unsigned(dataC[index])
                      << " returned=" << unsigned(readData[8][index]) << '\n';
    }
    LUNATIC_CHECK(actualC == dataC);
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().retiredTransactions == 5);
}

LUNATIC_TEST(ProtocolAuditVictimSecondGenerationSpillRetry)
{
    Options options;
    options.backend = BackendKind::CHI;
    options.subordinateId = 6;
    options.policy = PolicyKind::Inclusive;
    options.slcSets = 1;
    options.slcWays = 1;
    options.structure.memoryResourceLimit = 1;
    options.structure.refillResourceLimit = 1;
    options.structure.snoopResourceLimit = 1;
    Core::Impl impl(2, options, std::make_shared<EventHub>());
    const LineKey first = LineKey::FromAddress(0x41000, false);
    const LineKey second = LineKey::FromAddress(0x41080, false);
    const LineKey incoming = LineKey::FromAddress(0x41040, false);
    const LineData firstData = VictimPattern(31);
    const LineData secondData = VictimPattern(97);
    const LineData incomingData = VictimPattern(163);
    impl.InstallHome(first, 0, firstData, true, 0);
    impl.Bank(first).snoopFilter.Track(first, 4, CacheState::SC, 0);

    Request request{};
    request.source = 6;
    request.target = 2;
    request.txnId = 50;
    request.address = incoming.address;
    request.opcode = CHI::Eb::Opcodes::REQ::WriteBackFull;
    request.memAttr = CHI::Eb::MemAttrs::WriteBack_Allocate;
    request.snpAttr = 1;
    request.allowRetry = true;
    impl.AdmitRequest(request, std::numeric_limits<size_t>::max());
    Transaction& transaction = *impl.tracker.FindRequest(6, 50);
    transaction.data = incomingData;
    transaction.byteEnables = VictimFullBytes();
    transaction.Mark(COMPLETE_WRITE_DATA);
    transaction.phase = Phase::Action;
    transaction.readyTime = 0;

    LUNATIC_CHECK(!impl.PrepareVictim(transaction));
    FlowState& flow = impl.flows.at(transaction.handle);
    LUNATIC_CHECK(flow.victimPending && flow.victimLinked && flow.victimLine == first);
    LUNATIC_CHECK(impl.EmitSnoops(transaction));
    const auto firstSnoop = impl.Pop(impl.txsnp, EventKind::EmittedTXSNP);
    LUNATIC_CHECK(firstSnoop && firstSnoop->target == 4);

    impl.Bank(first).directory.Invalidate(impl.Bank(first).directory.SetIndex(first), 0);
    impl.InstallHome(second, 0, secondData, true, 0);
    impl.Bank(second).snoopFilter.Track(second, 5, CacheState::SC, 0);
    Response firstResponse{};
    firstResponse.source = 4;
    firstResponse.target = 2;
    firstResponse.txnId = firstSnoop->txnId;
    firstResponse.opcode = CHI::Eb::Opcodes::RSP::SnpResp;
    firstResponse.resp = CHI::Eb::Resps::SnpResp_I;
    impl.ProcessSnoopRSP(transaction, firstResponse);
    impl.ActionCoherent(transaction);
    LUNATIC_CHECK(flow.victimPending && flow.victimLinked && flow.victimLine == second);
    LUNATIC_CHECK(!impl.Bank(first).hazards.Has(first));
    LUNATIC_CHECK(impl.Bank(second).hazards.Has(second));

    LUNATIC_CHECK(impl.EmitSnoops(transaction));
    const auto secondSnoop = impl.Pop(impl.txsnp, EventKind::EmittedTXSNP);
    LUNATIC_CHECK(secondSnoop && secondSnoop->target == 5);
    Response secondResponse = firstResponse;
    secondResponse.source = 5;
    secondResponse.txnId = secondSnoop->txnId;
    impl.ProcessSnoopRSP(transaction, secondResponse);
    LUNATIC_CHECK(transaction.pendingSnoops.empty());
    LUNATIC_CHECK(!impl.CompleteVictim(transaction));
    LUNATIC_CHECK(flow.spillPending && flow.victimPending && flow.victimLinked);
    LUNATIC_CHECK(flow.backendOperationOwned && flow.spillLine == second);

    const auto initial = impl.Pop(impl.txreq, EventKind::EmittedTXREQ);
    LUNATIC_CHECK(initial && initial->opcode == CHI::Eb::Opcodes::REQ::WriteNoSnpFull);
    Response retry = InternalResponse(initial->txnId, CHI::Eb::Opcodes::RSP::RetryAck);
    retry.pCrdType = initial->pCrdType;
    LUNATIC_CHECK(impl.HandleBackendRetry(transaction, retry));
    LUNATIC_CHECK(flow.backendOperationOwned && flow.victimLinked);
    LUNATIC_CHECK(impl.backendRetries.contains(transaction.handle));

    Request successorRequest = request;
    successorRequest.source = 8;
    successorRequest.txnId = 51;
    successorRequest.address = second.address;
    successorRequest.opcode = CHI::Eb::Opcodes::REQ::ReadClean;
    successorRequest.expCompAck = true;
    impl.AdmitRequest(successorRequest, std::numeric_limits<size_t>::max());
    Transaction* successor = impl.tracker.FindRequest(8, 51);
    LUNATIC_CHECK(successor);
    LUNATIC_CHECK(impl.Bank(second).hazards.Next(second) == transaction.handle);
    const auto order = impl.Bank(second).hazards.Order(second);
    LUNATIC_CHECK(std::find(order.begin(), order.end(), successor->handle) != order.end());

    impl.AdvanceBackendRetries();
    LUNATIC_CHECK(impl.txreq.empty());
    LUNATIC_CHECK(flow.backendOperationOwned && flow.victimLinked);
    std::cout << "second-victim-credit-wait handle=" << transaction.handle
              << " victim=0x" << std::hex << second.address << std::dec
              << " hazardCount=" << impl.Bank(second).hazards.Order(second).size() << '\n';

    impl.backendCredits[{ 6, initial->pCrdType }] = 1;
    impl.AdvanceBackendRetries();
    LUNATIC_CHECK(impl.txreq.size() == 1);
    const auto resent = impl.Pop(impl.txreq, EventKind::EmittedTXREQ);
    LUNATIC_CHECK(resent && resent->opcode == CHI::Eb::Opcodes::REQ::WriteNoSnpFull);
    LUNATIC_CHECK(resent->address == initial->address);
    Response dbid = InternalResponse(resent->txnId, CHI::Eb::Opcodes::RSP::DBIDResp);
    LUNATIC_CHECK(impl.HandleBackendRSP(transaction, dbid));
    impl.AdvanceBackendWrite(transaction);
    impl.AdvanceBackendWrite(transaction);
    size_t dataBeats = 0;
    while (impl.Pop(impl.txdat, EventKind::EmittedTXDAT))
        ++dataBeats;
    LUNATIC_CHECK(dataBeats == 2);
    LUNATIC_CHECK(flow.backendOperationOwned && flow.victimLinked);
    Response comp = InternalResponse(resent->txnId, CHI::Eb::Opcodes::RSP::Comp);
    comp.resp = CHI::Eb::Resps::Comp_I;
    LUNATIC_CHECK(impl.HandleBackendRSP(transaction, comp));
    impl.ActionCoherent(transaction);
    impl.ActionCoherent(transaction);

    LUNATIC_CHECK(!flow.spillPending && !flow.victimPending && !flow.victimLinked);
    LUNATIC_CHECK(!flow.backendOperationOwned);
    LUNATIC_CHECK(impl.memory.Read(second) == secondData);
    LUNATIC_CHECK(impl.Bank(second).hazards.Next(second) == successor->handle);
    LUNATIC_CHECK(impl.Bank(incoming).directory.Find(incoming));
    LUNATIC_CHECK(impl.Bank(incoming).directory.Find(incoming)->data == incomingData);
    LUNATIC_CHECK(impl.errors.empty());
    LUNATIC_CHECK(impl.ValidateInvariants());

    while (impl.Pop(impl.txrsp, EventKind::EmittedTXRSP))
    {
    }
    impl.Retire(transaction.handle);
    impl.Retire(successor->handle);
    LUNATIC_CHECK(impl.tracker.Empty());
    LUNATIC_CHECK(!impl.HasInflight());
    LUNATIC_CHECK(impl.ValidateInvariants());
}
