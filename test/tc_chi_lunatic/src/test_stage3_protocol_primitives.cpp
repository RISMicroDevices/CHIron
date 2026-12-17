#include "oracle_driver.hpp"

#include <algorithm>
#include <bit>
#include <vector>

using namespace CHI::Lunatic;
using namespace LunaticTest;

namespace {

    void CheckZeroGeometry(const TransferGeometry& geometry)
    {
        LUNATIC_CHECK(geometry.alignedAddress == 0);
        LUNATIC_CHECK(geometry.windowOffset == 0);
        LUNATIC_CHECK(geometry.rawOffset == 0);
        LUNATIC_CHECK(geometry.transferBytes == 0);
        LUNATIC_CHECK(geometry.validOffset == 0);
        LUNATIC_CHECK(geometry.validBytes == 0);
        LUNATIC_CHECK(geometry.beatMask == 0);
        LUNATIC_CHECK(geometry.ccid == 0);
    }

    template<typename config>
    void CheckCriticalChunkOrder(uint8_t chunk)
    {
        Options options;
        options.backend = BackendKind::CHI;
        options.subordinateId = 6;
        options.retryEnabled = false;
        Driver<config> driver(options);
        SNOracle<config> oracle(2, 6);
        constexpr size_t bytes = config::dataWidth / 8;
        constexpr size_t beats = LINE_SIZE / bytes;
        const LineKey line = LineKey::FromAddress(0x36000, false);
        const uint64_t address = line.address + chunk * 16;
        LineData expected{};
        for (size_t index = 0; index < expected.size(); ++index)
            expected[index] = uint8_t(0x41 + index * 7 + config::dataWidth + chunk);

        auto request = driver.Request(CHI::Eb::Opcodes::REQ::ReadNoSnp, 4, 1, address);
        request.AllowRetry() = 0;
        LUNATIC_CHECK(driver.node.PushRXREQ(request));
        const auto downstream = driver.NextREQ(CHI::Eb::Opcodes::REQ::ReadNoSnp);
        LUNATIC_CHECK(downstream.Addr() == address);
        oracle.Request(driver.now, downstream);

        std::vector<size_t> order;
        const size_t first = (address % LINE_SIZE) / bytes;
        for (size_t beat = first; beat < beats; ++beat)
            order.push_back(beat);
        for (size_t beat = 0; beat < first; ++beat)
            order.push_back(beat);
        LUNATIC_CHECK(order.size() == beats);
        for (const size_t beat : order)
        {
            typename Driver<config>::DAT data{};
            data.SrcID() = 6;
            data.TgtID() = 2;
            data.HomeNID() = 2;
            data.TxnID() = downstream.TxnID();
            data.Opcode() = CHI::Eb::Opcodes::DAT::CompData;
            data.Resp() = CHI::Eb::Resps::CompData_I;
            data.DataID() = beat * bytes / 16;
            data.CCID() = chunk;
            data.BE() = ~uint64_t(0);
            for (size_t index = 0; index < bytes; ++index)
                data.Data()[index / 8] |= uint64_t(expected[beat * bytes + index]) << ((index % 8) * 8);
            LUNATIC_CHECK(data.CCID() == chunk);
            oracle.Data(driver.now, data);
            LUNATIC_CHECK(driver.node.PushRXDAT(data));
        }
        driver.Tick();

        for (size_t beat = 0; beat < beats; ++beat)
        {
            const auto data = driver.NextDAT(CHI::Eb::Opcodes::DAT::CompData);
            LUNATIC_CHECK(data.TgtID() == 4 && data.TxnID() == 1);
            LUNATIC_CHECK(data.DataID() == beat * bytes / 16);
            LUNATIC_CHECK(data.CCID() == chunk);
            LUNATIC_CHECK(data.CBusy() == 0);
            for (size_t index = 0; index < bytes; ++index)
                LUNATIC_CHECK(uint8_t(data.Data()[index / 8] >> ((index % 8) * 8)) ==
                    expected[beat * bytes + index]);
        }
        driver.Quiesce();
        LUNATIC_CHECK(!oracle.HasInflight());
        LUNATIC_CHECK(driver.node.GetErrors().empty());
        std::cout << "ccf_width=" << config::dataWidth << " chunk=" << unsigned(chunk) << '\n';
    }

}

LUNATIC_TEST(Stage3TransferGeometryExhaustiveNormalAndDevice)
{
    constexpr uint64_t base = 0x40000;
    size_t cells = 0;
    for (const size_t width : { size_t(128), size_t(256), size_t(512) })
    {
        Options options;
        options.dataWidth = width;
        const size_t bytes = BytesPerBeat(options);
        for (const bool device : { false, true })
        {
            for (uint8_t size = 0; size <= 6; ++size)
            {
                const size_t transferBytes = size_t(1) << size;
                for (size_t offset = 0; offset < transferBytes; ++offset)
                {
                    Request request;
                    request.address = base + offset;
                    request.size = size;
                    request.memAttr = device ? uint8_t(CHI::Eb::MemAttrs::Device_nEWA)
                                             : uint8_t(CHI::Eb::MemAttrs::WriteBack_Allocate);
                    const auto geometry = GetTransferGeometry(request, options);
                    const uint64_t aligned = base + offset / transferBytes * transferBytes;
                    const size_t window = aligned - base;
                    const size_t validOffset = device ? offset : window;
                    const size_t validBytes = device ? window + transferBytes - offset : transferBytes;
                    const size_t first = window / bytes;
                    const size_t count = std::max<size_t>(1, (transferBytes + bytes - 1) / bytes);
                    uint64_t mask = 0;
                    for (size_t beat = first; beat < first + count; ++beat)
                        mask |= uint64_t(1) << beat;

                    LUNATIC_CHECK(geometry.alignedAddress == aligned);
                    LUNATIC_CHECK(geometry.windowOffset == window);
                    LUNATIC_CHECK(geometry.rawOffset == offset);
                    LUNATIC_CHECK(geometry.transferBytes == transferBytes);
                    LUNATIC_CHECK(geometry.validOffset == validOffset);
                    LUNATIC_CHECK(geometry.validBytes == validBytes);
                    LUNATIC_CHECK(geometry.beatMask == mask);
                    LUNATIC_CHECK(geometry.ccid == ((request.address >> 4) & 3));
                    LUNATIC_CHECK(TransferBeatMask(request, options) == mask);
                    ++cells;
                }
            }
        }

        Request reserved;
        reserved.address = base + 63;
        reserved.size = 7;
        CheckZeroGeometry(GetTransferGeometry(reserved, options));
        LUNATIC_CHECK(TransferBeatMask(reserved, options) == 0);
        ++cells;
    }
    LUNATIC_CHECK(cells == 765);
    std::cout << "geometry_cells=" << cells << '\n';
}

LUNATIC_TEST(Stage3CriticalChunkOrderAcrossWidths)
{
    for (uint8_t chunk = 0; chunk < 4; ++chunk)
    {
        CheckCriticalChunkOrder<Config128>(chunk);
        CheckCriticalChunkOrder<Config256>(chunk);
        CheckCriticalChunkOrder<Config512>(chunk);
    }
}

LUNATIC_TEST(Stage3CBusyDownstreamWriteDataZero)
{
    Options options;
    options.backend = BackendKind::CHI;
    options.subordinateId = 6;
    options.retryEnabled = false;
    Driver<Config256> driver(options);
    auto request = driver.Request(CHI::Eb::Opcodes::REQ::WriteNoSnpFull, 4, 10, 0x37000);
    request.AllowRetry() = 0;
    LUNATIC_CHECK(driver.node.PushRXREQ(request));
    const auto requesterDBID = driver.NextRSP(CHI::Eb::Opcodes::RSP::DBIDResp);
    LUNATIC_CHECK(requesterDBID.CBusy() == 0);

    LineData payload{};
    for (size_t index = 0; index < payload.size(); ++index)
        payload[index] = uint8_t(index * 11 + 3);
    ByteEnables enables{};
    enables.fill(1);
    driver.WriteData(4, 10, requesterDBID.DBID(), payload, enables,
        CHI::Eb::Opcodes::DAT::NonCopyBackWrData);
    const auto downstream = driver.NextREQ(CHI::Eb::Opcodes::REQ::WriteNoSnpFull);

    Driver<Config256>::RSP response{};
    response.SrcID() = 6;
    response.TgtID() = 2;
    response.TxnID() = downstream.TxnID();
    response.DBID() = 77;
    response.Opcode() = CHI::Eb::Opcodes::RSP::DBIDResp;
    LUNATIC_CHECK(driver.node.PushRXRSP(response));
    driver.Tick();
    for (size_t beat = 0; beat < 2; ++beat)
    {
        driver.Until([&] { return static_cast<bool>(driver.node.PeekTXDAT(true)); });
        const auto data = driver.node.PopTXDAT(true);
        LUNATIC_CHECK(data);
        LUNATIC_CHECK(data->Opcode() == CHI::Eb::Opcodes::DAT::NonCopyBackWrData);
        LUNATIC_CHECK(data->TxnID() == 77);
        LUNATIC_CHECK(data->DataID() == beat * 2);
        LUNATIC_CHECK(data->CBusy() == 0);
        for (size_t index = 0; index < 32; ++index)
            LUNATIC_CHECK(uint8_t(data->Data()[index / 8] >> ((index % 8) * 8)) == payload[beat * 32 + index]);
    }

    response.Opcode() = CHI::Eb::Opcodes::RSP::Comp;
    response.Resp() = CHI::Eb::Resps::Comp_I;
    LUNATIC_CHECK(driver.node.PushRXRSP(response));
    driver.Tick();
    LUNATIC_CHECK(driver.NextRSP(CHI::Eb::Opcodes::RSP::Comp).CBusy() == 0);
    driver.Quiesce();
    LUNATIC_CHECK(driver.node.GetErrors().empty());
}
