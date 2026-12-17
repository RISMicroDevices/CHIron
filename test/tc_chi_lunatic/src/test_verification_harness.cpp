#include "oracle_driver.hpp"

using namespace CHI::Lunatic;
using namespace LunaticTest;

LUNATIC_TEST(VerificationHarnessDetectsStalledDrain)
{
    CheckedDriver<Config256> driver;
    driver.PushRequest(driver.Request(CHI::Eb::Opcodes::REQ::ReadUnique, 4, 90, 0x1c000, true));
    DataBufferId dbid = 0;
    for (size_t beat = 0; beat < 2; ++beat)
    {
        const auto data = driver.NextDAT(CHI::Eb::Opcodes::DAT::CompData);
        LUNATIC_CHECK(data.TgtID() == 4);
        LUNATIC_CHECK(data.TxnID() == 90);
        dbid = data.DBID();
    }

    bool caught = false;
    try
    {
        driver.driver.Quiesce(4);
    }
    catch (const std::runtime_error& error)
    {
        caught = std::string(error.what()).find("failed to drain") != std::string::npos;
    }
    LUNATIC_CHECK(caught);
    LUNATIC_CHECK(driver.driver.node.HasInflight());

    driver.CompAck(4, dbid);
    driver.Quiesce();
}
