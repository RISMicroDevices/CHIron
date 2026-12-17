#include "oracle_driver.hpp"

#include <algorithm>
#include <array>

using namespace CHI::Lunatic;
using namespace LunaticTest;

namespace {

    using TestDriver = CheckedDriver<Config256>;

    LineData SnoopPattern(uint8_t seed)
    {
        LineData data{};
        for (size_t index = 0; index < data.size(); ++index)
            data[index] = uint8_t(seed + index * 17);
        return data;
    }

    ByteEnables SnoopFullBytes()
    {
        ByteEnables enables{};
        enables.fill(1);
        return enables;
    }

    void Writeback(TestDriver& driver, const LineKey& line, const LineData& data)
    {
        driver.PushRequest(driver.Request(CHI::Eb::Opcodes::REQ::WriteBackFull, 9, 90, line.address));
        const auto response = driver.NextRSP(CHI::Eb::Opcodes::RSP::CompDBIDResp);
        driver.WriteData(9, 90, response.DBID(), data, SnoopFullBytes(),
            CHI::Eb::Opcodes::DAT::CopyBackWrData, CHI::Eb::Resps::CopyBackWrData_UD_PD);
        driver.Quiesce();
    }

    LineData ReceiveExpected(TestDriver& driver, NodeId source, TransactionId txnId,
                             uint8_t expectedResp, const LineData& expected)
    {
        LineData actual{};
        DataBufferId dbid = 0;
        for (size_t beat = 0; beat < 2; ++beat)
        {
            const auto data = driver.NextDAT(CHI::Eb::Opcodes::DAT::CompData);
            LUNATIC_CHECK(data.TgtID() == source && data.TxnID() == txnId);
            LUNATIC_CHECK(data.Resp() == expectedResp);
            LUNATIC_CHECK(data.DataID() == beat * 2);
            for (size_t index = 0; index < 32; ++index)
                actual[beat * 32 + index] = uint8_t(data.Data()[index / 8] >> ((index % 8) * 8));
            dbid = data.DBID();
        }
        driver.CompAck(source, dbid);
        return actual;
    }

    void SeedSharedDirty(TestDriver& driver, const LineKey& line, const LineData& initial,
                         const LineData& dirty)
    {
        driver.driver.node.GetMemory().WriteFull(line, initial);
        Writeback(driver, line, dirty);
        LUNATIC_CHECK(driver.ReadData(4, 10, line.address,
            CHI::Eb::Opcodes::REQ::ReadUnique) == dirty);
        driver.Quiesce();

        driver.PushRequest(driver.Request(CHI::Eb::Opcodes::REQ::ReadShared, 5, 11, line.address, true));
        const auto first = driver.NextSNP(CHI::Eb::Opcodes::SNP::SnpShared);
        LUNATIC_CHECK(first.target == 4);
        driver.SnoopData(4, first.flit.TxnID(), dirty, CHI::Eb::Resps::SnpRespData_SC_PD);
        LUNATIC_CHECK(ReceiveExpected(driver, 5, 11, CHI::Eb::Resps::CompData_SD_PD, dirty) == dirty);

        driver.PushRequest(driver.Request(CHI::Eb::Opcodes::REQ::ReadShared, 6, 12, line.address, true));
        const auto second = driver.NextSNP(CHI::Eb::Opcodes::SNP::SnpShared);
        LUNATIC_CHECK(second.target == 5);
        driver.SnoopData(5, second.flit.TxnID(), dirty, CHI::Eb::Resps::SnpRespData_SD);
        LUNATIC_CHECK(ReceiveExpected(driver, 6, 12, CHI::Eb::Resps::CompData_SC, dirty) == dirty);
        driver.Quiesce();
        LUNATIC_CHECK(driver.driver.node.InspectRequester(line, 4) == CacheState::SC);
        LUNATIC_CHECK(driver.driver.node.InspectRequester(line, 5) == CacheState::SD);
        LUNATIC_CHECK(driver.driver.node.InspectRequester(line, 6) == CacheState::SC);
    }

    void SendSnoopBeat(TestDriver& driver, NodeId source, TransactionId txnId,
                       const LineData& line, uint8_t resp, size_t beat, uint8_t respErr)
    {
        TestDriver::DAT data{};
        data.SrcID() = source;
        data.TgtID() = 2;
        data.HomeNID() = 0;
        data.TxnID() = txnId;
        data.Opcode() = CHI::Eb::Opcodes::DAT::SnpRespData;
        data.Resp() = resp;
        data.RespErr() = respErr;
        data.DataID() = beat * 2;
        data.CCID() = 0;
        data.BE() = ~uint32_t(0);
        for (size_t index = 0; index < 32; ++index)
            data.Data()[index / 8] |= uint64_t(line[beat * 32 + index]) << ((index % 8) * 8);
        driver.Oracle(source).SnoopData(driver.driver.now, data);
        LUNATIC_CHECK(driver.driver.node.PushRXDAT(data));
        std::cout << "snoop-data time=" << driver.driver.now << " src=" << source
                  << " txn=" << txnId << " beat=" << beat << " resp=" << unsigned(resp)
                  << " respErr=" << unsigned(respErr) << '\n';
        driver.driver.Tick();
    }

    void RunMultiData(bool dirtyLast, bool injectError)
    {
        Options options;
        options.policy = PolicyKind::NINE;
        options.outputQueueLimit = 1;
        options.structure.responseResourceLimit = 1;
        options.structure.snoopResourceLimit = 1;
        TestDriver driver(options);
        const LineKey line = LineKey::FromAddress(0x42000, false);
        const LineData initial = SnoopPattern(23);
        const LineData dirty = SnoopPattern(131);
        SeedSharedDirty(driver, line, initial, dirty);

        auto request = driver.Request(CHI::Eb::Opcodes::REQ::ReadUnique, 7, 13, line.address, true);
        request.QoS() = 9;
        request.TraceTag() = 1;
        driver.PushRequest(request);
        const std::array snoops{
            driver.NextSNP(CHI::Eb::Opcodes::SNP::SnpUnique),
            driver.NextSNP(CHI::Eb::Opcodes::SNP::SnpUnique),
            driver.NextSNP(CHI::Eb::Opcodes::SNP::SnpUnique)
        };
        const auto byTarget = [&](NodeId target) -> const TestDriver::SNP& {
            const auto it = std::find_if(snoops.begin(), snoops.end(),
                [&](const auto& snoop) { return snoop.target == target; });
            LUNATIC_CHECK(it != snoops.end());
            return *it;
        };
        std::vector<NodeId> targets;
        for (const auto& snoop : snoops)
            targets.push_back(snoop.target);
        std::sort(targets.begin(), targets.end());
        LUNATIC_CHECK(targets == std::vector<NodeId>({ 4, 5, 6 }));
        LUNATIC_CHECK(byTarget(4).flit.RetToSrc() == 1);
        LUNATIC_CHECK(byTarget(6).flit.RetToSrc() == 0);

        driver.SnoopResponse(6, byTarget(6).flit.TxnID(), CHI::Eb::Resps::SnpResp_I);
        const NodeId first = dirtyLast ? 4 : 5;
        const NodeId second = dirtyLast ? 5 : 4;
        const uint8_t firstResp = first == 5 ? CHI::Eb::Resps::SnpRespData_I_PD
                                             : CHI::Eb::Resps::SnpRespData_I;
        const uint8_t secondResp = second == 5 ? CHI::Eb::Resps::SnpRespData_I_PD
                                               : CHI::Eb::Resps::SnpRespData_I;
        SendSnoopBeat(driver, first, byTarget(first).flit.TxnID(), dirty, firstResp, 0,
            injectError && first == 5 ? CHI::Eb::RespErrs::DERR : CHI::Eb::RespErrs::OK);
        SendSnoopBeat(driver, second, byTarget(second).flit.TxnID(), dirty, secondResp, 0,
            injectError && second == 5 ? CHI::Eb::RespErrs::DERR : CHI::Eb::RespErrs::OK);
        SendSnoopBeat(driver, first, byTarget(first).flit.TxnID(), dirty, firstResp, 1,
            CHI::Eb::RespErrs::OK);
        SendSnoopBeat(driver, second, byTarget(second).flit.TxnID(), dirty, secondResp, 1,
            CHI::Eb::RespErrs::OK);

        DataBufferId dbid = 0;
        for (size_t beat = 0; beat < 2; ++beat)
        {
            const auto data = driver.NextDAT(CHI::Eb::Opcodes::DAT::CompData);
            LUNATIC_CHECK(data.TgtID() == 7 && data.TxnID() == 13);
            LUNATIC_CHECK(data.Resp() == CHI::Eb::Resps::CompData_UD_PD);
            LUNATIC_CHECK(data.RespErr() == (injectError && beat == 0
                ? CHI::Eb::RespErrs::DERR : CHI::Eb::RespErrs::OK));
            LUNATIC_CHECK(data.DataID() == beat * 2);
            LUNATIC_CHECK(data.CCID() == ((line.address >> 4) & 3));
            LUNATIC_CHECK(data.QoS() == 9 && data.TraceTag() == 1);
            if (beat == 0)
                dbid = data.DBID();
            else
                LUNATIC_CHECK(data.DBID() == dbid);
            for (size_t index = 0; index < 32; ++index)
                LUNATIC_CHECK(uint8_t(data.Data()[index / 8] >> ((index % 8) * 8)) ==
                              dirty[beat * 32 + index]);
            std::cout << "requester-data time=" << driver.driver.now << " beat=" << beat
                      << " dbid=" << data.DBID() << " resp=" << unsigned(data.Resp())
                      << " respErr=" << unsigned(data.RespErr()) << '\n';
        }
        driver.CompAck(7, dbid);
        driver.Quiesce();
        LUNATIC_CHECK(driver.driver.node.InspectRequester(line, 4) == CacheState::I);
        LUNATIC_CHECK(driver.driver.node.InspectRequester(line, 5) == CacheState::I);
        LUNATIC_CHECK(driver.driver.node.InspectRequester(line, 6) == CacheState::I);
        LUNATIC_CHECK(driver.driver.node.InspectRequester(line, 7) == CacheState::UD);
        LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().completedSnoopTargets == 5);
        LUNATIC_CHECK(driver.driver.node.GetErrors().empty());
    }

}

LUNATIC_TEST(ProtocolAuditSnoopMultiDataOrder)
{
    RunMultiData(false, false);
    RunMultiData(true, false);
}

LUNATIC_TEST(ProtocolAuditSnoopMultiDataError)
{
    RunMultiData(false, true);
    RunMultiData(true, true);
}
