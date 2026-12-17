#include "oracle_driver.hpp"

using namespace CHI::Lunatic;
using namespace LunaticTest;

namespace {

    using TestDriver = CheckedDriver<Config256>;

    LineData DCTPattern()
    {
        LineData data{};
        for (size_t index = 0; index < data.size(); ++index)
            data[index] = uint8_t(41 + index * 19);
        return data;
    }

    ByteEnables DCTFullBytes()
    {
        ByteEnables enables{};
        enables.fill(1);
        return enables;
    }

    void ReceiveHomeData(TestDriver& driver, NodeId requester)
    {
        DataBufferId dbid = 0;
        for (size_t beat = 0; beat < 2; ++beat)
        {
            const auto data = driver.NextDAT(CHI::Eb::Opcodes::DAT::CompData);
            LUNATIC_CHECK(data.TgtID() == requester);
            dbid = data.DBID();
        }
        driver.CompAck(requester, dbid);
    }

    void SeedSharedDirtyPair(TestDriver& driver, const LineKey& line, const LineData& data)
    {
        driver.PushRequest(driver.Request(CHI::Eb::Opcodes::REQ::WriteBackFull, 6, 90, line.address));
        const auto response = driver.NextRSP(CHI::Eb::Opcodes::RSP::CompDBIDResp);
        driver.WriteData(6, 90, response.DBID(), data, DCTFullBytes(),
            CHI::Eb::Opcodes::DAT::CopyBackWrData, CHI::Eb::Resps::CopyBackWrData_UD_PD);
        driver.Quiesce();
        driver.ReadData(6, 91, line.address, CHI::Eb::Opcodes::REQ::ReadUnique);
        LUNATIC_CHECK(driver.driver.node.InspectRequester(line, 6) == CacheState::UD);

        driver.PushRequest(driver.Request(CHI::Eb::Opcodes::REQ::ReadShared, 8, 92, line.address, true));
        const auto snoop = driver.NextSNP(CHI::Eb::Opcodes::SNP::SnpShared);
        driver.SnoopData(6, snoop.flit.TxnID(), data, CHI::Eb::Resps::SnpRespData_SC_PD);
        ReceiveHomeData(driver, 8);
        driver.Quiesce();
        LUNATIC_CHECK(driver.driver.node.InspectRequester(line, 6) == CacheState::SC);
        LUNATIC_CHECK(driver.driver.node.InspectRequester(line, 8) == CacheState::SD);
    }

    void SendDirectData(TestDriver& driver, NodeId provider, NodeId requester,
                        TransactionId requestTxn, const TestDriver::SNP& snoop,
                        const LineData& line, uint8_t resp)
    {
        driver.Oracle(provider).RegisterRequester(requester);
        for (size_t beat = 0; beat < 2; ++beat)
        {
            TestDriver::DAT data{};
            data.SrcID() = provider;
            data.TgtID() = requester;
            data.HomeNID() = driver.home;
            data.TxnID() = requestTxn;
            data.DBID() = snoop.flit.TxnID();
            data.Opcode() = CHI::Eb::Opcodes::DAT::CompData;
            data.Resp() = resp;
            data.DataID() = beat * 2;
            data.CCID() = 0;
            data.BE() = ~uint32_t(0);
            for (size_t index = 0; index < 32; ++index)
                data.Data()[index / 8] |= uint64_t(line[beat * 32 + index]) << ((index % 8) * 8);
            driver.Oracle(provider).SnoopData(driver.driver.now, data);
            driver.Oracle(requester).Data(driver.driver.now, data);
        }
    }

    void SendForwardedResponse(TestDriver& driver, NodeId provider,
                               const TestDriver::SNP& snoop, uint8_t resp, uint8_t fwdState)
    {
        TestDriver::RSP response{};
        response.SrcID() = provider;
        response.TgtID() = driver.home;
        response.TxnID() = snoop.flit.TxnID();
        response.Opcode() = CHI::Eb::Opcodes::RSP::SnpRespFwded;
        response.Resp() = resp;
        response.FwdState() = fwdState;
        driver.Oracle(provider).SnoopResponse(driver.driver.now, response);
        LUNATIC_CHECK(driver.driver.node.PushRXRSP(response));
        driver.driver.Tick();
    }

    void SendOrdinaryBeat(TestDriver& driver, NodeId provider, TransactionId txnId,
                          const LineData& line, size_t beat)
    {
        TestDriver::DAT data{};
        data.SrcID() = provider;
        data.TgtID() = driver.home;
        data.HomeNID() = 0;
        data.TxnID() = txnId;
        data.Opcode() = CHI::Eb::Opcodes::DAT::SnpRespData;
        data.Resp() = CHI::Eb::Resps::SnpRespData_I_PD;
        data.RespErr() = CHI::Eb::RespErrs::OK;
        data.DataID() = beat * 2;
        data.CCID() = 0;
        data.BE() = ~uint32_t(0);
        for (size_t index = 0; index < 32; ++index)
            data.Data()[index / 8] |= uint64_t(line[beat * 32 + index]) << ((index % 8) * 8);
        driver.Oracle(provider).SnoopData(driver.driver.now, data);
        LUNATIC_CHECK(driver.driver.node.PushRXDAT(data));
        std::cout << "ordinary-snoop-data time=" << driver.driver.now << " provider=" << provider
                  << " txn=" << txnId << " beat=" << beat << '\n';
        driver.driver.Tick();
    }

}

LUNATIC_TEST(ProtocolAuditSnoopDCTEarlyCompAckBeforeOrdinaryData)
{
    Options options;
    options.dctEnabled = true;
    options.outputQueueLimit = 1;
    options.structure.responseResourceLimit = 1;
    options.structure.snoopResourceLimit = 1;
    TestDriver driver(options);
    const LineKey line = LineKey::FromAddress(0x43000, false);
    const LineData expected = DCTPattern();
    SeedSharedDirtyPair(driver, line, expected);

    auto request = driver.Request(CHI::Eb::Opcodes::REQ::ReadOnceCleanInvalid, 4, 1, line.address, true);
    request.MemAttr() = CHI::Eb::MemAttrs::WriteBack_NoAllocate;
    request.SnpAttr() = 1;
    request.QoS() = 7;
    request.TraceTag() = 1;
    driver.PushRequest(request);
    const auto forwarded = driver.NextSNP(CHI::Eb::Opcodes::SNP::SnpOnceFwd);
    const auto invalidated = driver.NextSNP(CHI::Eb::Opcodes::SNP::SnpUnique);
    LUNATIC_CHECK(forwarded.target == 6 && invalidated.target == 8);
    LUNATIC_CHECK(!forwarded.flit.RetToSrc() && invalidated.flit.RetToSrc());
    SendDirectData(driver, 6, 4, 1, forwarded, expected, CHI::Eb::Resps::CompData_I);
    SendForwardedResponse(driver, 6, forwarded, CHI::Eb::Resps::SnpResp_SC, CHI::Eb::FwdStates::I);

    driver.CompAck(4, forwarded.flit.TxnID());
    for (size_t cycle = 0; cycle < 6; ++cycle)
    {
        driver.driver.Tick();
        LUNATIC_CHECK(driver.driver.node.HasInflight());
        LUNATIC_CHECK(!driver.driver.node.PeekTXDAT());
        LUNATIC_CHECK(driver.driver.node.GetErrors().empty());
    }
    std::cout << "early-compack-complete time=" << driver.driver.now
              << " ordinaryPending=1" << '\n';

    SendOrdinaryBeat(driver, 8, invalidated.flit.TxnID(), expected, 0);
    LUNATIC_CHECK(driver.driver.node.HasInflight());
    SendOrdinaryBeat(driver, 8, invalidated.flit.TxnID(), expected, 1);
    driver.Quiesce();
    LUNATIC_CHECK(driver.driver.node.InspectRequester(line, 4) == CacheState::I);
    LUNATIC_CHECK(driver.driver.node.InspectRequester(line, 6) == CacheState::SC);
    LUNATIC_CHECK(driver.driver.node.InspectRequester(line, 8) == CacheState::I);
    LUNATIC_CHECK(driver.driver.node.GetMemory().Read(line) == expected);
    LUNATIC_CHECK(driver.driver.node.GetPerformanceCounters().completedSnoopTargets == 3);
    LUNATIC_CHECK(driver.driver.node.GetErrors().empty());
}
