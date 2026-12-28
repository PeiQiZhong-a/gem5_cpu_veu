#include "brs/memory/dut_kui_memory_model.hh"

#include <gtest/gtest.h>

namespace gem5
{
namespace brs
{
namespace
{

TEST(DutKuiMemoryModelTest, YinglongSramProfilesHaveThreeBackedBanks)
{
    for (unsigned kib : {64, 128, 192, 384, 512}) {
        DutKuiMemoryModel::Config config;
        config.bankSize = kib * 1024;
        config.bankCount = kib <= 128 ? 4 : 3;
        DutKuiMemoryModel model(config);
        for (unsigned bank = 0; bank < 3; ++bank) {
            const auto begin = config.dataBase + config.bankSize * bank;
            model.writeByte(begin, 10 + bank);
            model.writeByte(begin + config.bankSize - 1, 20 + bank);
        }
        const auto end = config.dataBase + config.bankSize * 3;
        model.writeByte(end, 0xff);
        EXPECT_EQ(model.readByte(end), 0);
        for (unsigned bank = 0; bank < 3; ++bank) {
            const auto begin = config.dataBase + config.bankSize * bank;
            EXPECT_EQ(model.readByte(begin), 10 + bank);
            EXPECT_EQ(model.readByte(begin + config.bankSize - 1), 20 + bank);
        }
    }
}

TEST(DutKuiMemoryModelTest, ControllerPortBypassesSramAndReturnsOldWord)
{
    DutKuiMemoryModel model;
    constexpr uint32_t IrqPc = 0x4001e014;
    ASSERT_TRUE(model.acceptDbus({IrqPc, 0x5, 0x12345678}, false));
    EXPECT_FALSE(model.clock(false).dbus.valid);
    const auto write = model.clock(false).dbus;
    ASSERT_TRUE(write.valid);
    EXPECT_TRUE(write.isWrite);
    EXPECT_EQ(write.readData, 0x100u);

    ASSERT_TRUE(model.acceptDbus({IrqPc}, false));
    EXPECT_FALSE(model.clock(false).dbus.valid);
    const auto read = model.clock(false).dbus;
    ASSERT_TRUE(read.valid);
    EXPECT_FALSE(read.isWrite);
    EXPECT_EQ(read.readData, 0x00340178u);

    ASSERT_TRUE(model.acceptDbus({IrqPc}, false));
    model.clockEdge(false);
    model.reset();
    EXPECT_FALSE(model.clock(false).dbus.valid);
}

TEST(DutKuiMemoryModelTest, EvaluateIsStableUntilClockEdge)
{
    DutKuiMemoryModel model;
    model.writeWord(0, 0x12345678);
    ASSERT_TRUE(model.acceptIbus({0}));

    const DutKuiMemoryOutputs before = model.evaluate();
    EXPECT_FALSE(before.ibus.valid);
    EXPECT_FALSE(model.evaluate().ibus.valid);

    model.clockEdge(false);
    EXPECT_FALSE(model.evaluate().ibus.valid);
    EXPECT_FALSE(model.evaluate().ibus.valid);

    model.clockEdge(false);
    EXPECT_FALSE(model.evaluate().ibus.valid);

    model.clockEdge(false);
    ASSERT_TRUE(model.evaluate().ibus.valid);
    EXPECT_EQ(model.evaluate().ibus.readData[0], 0x12345678u);
}

TEST(DutKuiMemoryModelTest, KeepsIbusOnIndependent128BitPath)
{
    DutKuiMemoryModel model;
    for (uint32_t word = 0; word < 4; ++word) {
        model.writeWord(word * 4, 0x100u + word);
    }
    ASSERT_TRUE(model.acceptIbus({0x6u}));
    EXPECT_FALSE(model.acceptIbus({0x10u}));

    DutKuiMemoryOutputs outputs = model.clock(false);
    EXPECT_FALSE(outputs.ibus.valid);
    outputs = model.clock(false);
    EXPECT_FALSE(outputs.ibus.valid);
    outputs = model.clock(false);
    ASSERT_TRUE(outputs.ibus.valid);
    EXPECT_EQ(outputs.ibus.readData[0], 0x100u);
    EXPECT_EQ(outputs.ibus.readData[3], 0x103u);
}

TEST(DutKuiMemoryModelTest, BootRomAndFlashAreSeparateFromApplicationSram)
{
    DutKuiMemoryModel::Config config;
    config.bootRom = true;
    config.instBase = 0x29110000;
    config.instSize = 65536;
    DutKuiMemoryModel model(config);
    model.writeWord(0, 0x29150137);
    model.writeWord(0x60000000, 240);
    EXPECT_EQ(model.readWord(config.instBase), 0);
    ASSERT_TRUE(model.acceptIbus({0}));
    for (int i = 0; i < 6; ++i)
        EXPECT_FALSE(model.clock(false).ibus.valid);
    auto resp = model.clock(false);
    ASSERT_TRUE(resp.ibus.valid);
    EXPECT_EQ(resp.ibus.readData[0], 0x29150137u);
    ASSERT_TRUE(model.acceptDbus({0x60000000, 0, 0}, false));
    EXPECT_FALSE(model.clock(false).dbus.valid);
    EXPECT_FALSE(model.clock(false).dbus.valid);
    resp = model.clock(false);
    ASSERT_TRUE(resp.dbus.valid);
    EXPECT_EQ(resp.dbus.readData, 240u);
}

TEST(DutKuiMemoryModelTest, DmaCopiesOnlyAfterSubmissionAndDrainsLastBurst)
{
    DutKuiMemoryModel::Config config;
    config.bootRom = true;
    config.instBase = 0x29110000;
    config.instSize = 65536;
    DutKuiMemoryModel model(config);
    constexpr unsigned bytes = 8256; // Two full bursts and four beats.
    for (unsigned i = 0; i < bytes; ++i)
        model.writeByte(0x60010000 + i, (i * 7 + 1) & 255);
    auto configure = [&](uint32_t offset, uint32_t value) {
        ASSERT_TRUE(model.acceptDbus({0x4001a000 + offset, 15, value}, false));
        for (int i = 0; i < 3; ++i)
            EXPECT_FALSE(model.clock(false).dbus.valid);
        ASSERT_TRUE(model.clock(false).dbus.valid);
    };
    configure(0xd0, config.dataBase);
    configure(0xd8, 0x60010000);
    configure(0xe0, bytes);
    EXPECT_EQ(model.readWord(config.dataBase), 0);
    ASSERT_TRUE(model.acceptDbus({0x4001a044, 0, 0}, false));
    unsigned reads = 0, writes = 0, last = 0;
    for (unsigned edge = 1; edge <= 575; ++edge) {
        if (edge == 552)
            ASSERT_TRUE(model.acceptDbus({0x4001a004, 0, 0}, false));
        auto out = model.clock(false);
        if (edge == 555) {
            ASSERT_TRUE(out.dbus.valid);
            EXPECT_EQ(out.dbus.readData, 0xa2u);
        }
        reads += out.dmaRead;
        writes += out.dmaWrite;
        last += out.dmaLast;
        EXPECT_GE(reads, writes);
        EXPECT_EQ(out.dmaDone, edge == 575);
        if (edge < 10)
            EXPECT_EQ(model.readWord(config.dataBase), 0);
    }
    EXPECT_EQ(reads, bytes / 16);
    EXPECT_EQ(writes, reads);
    EXPECT_EQ(last, 3u);
    for (unsigned i = 0; i < bytes; ++i)
        ASSERT_EQ(model.readByte(config.dataBase + i), (i * 7 + 1) & 255);
    EXPECT_EQ(model.readByte(config.dataBase + bytes), 0);
}

TEST(DutKuiMemoryModelTest, MapsRtlApplicationInstructionWindow)
{
    DutKuiMemoryModel::Config config;
    config.instBase = 0x29110000u;
    config.instSize = 0x00010000u;
    DutKuiMemoryModel model(config);

    model.writeWord(0x29110000u, 0x00001000u);
    model.writeWord(0x29110004u, 0x00001000u);
    model.writeWord(0x29110008u, 0x29150137u);
    ASSERT_TRUE(model.acceptIbus({0x29110008u}));

    EXPECT_FALSE(model.clock(false).ibus.valid);
    EXPECT_FALSE(model.clock(false).ibus.valid);
    const DutKuiMemoryOutputs outputs = model.clock(false);
    ASSERT_TRUE(outputs.ibus.valid);
    EXPECT_EQ(outputs.ibus.readData[0], 0x00001000u);
    EXPECT_EQ(outputs.ibus.readData[1], 0x00001000u);
    EXPECT_EQ(outputs.ibus.readData[2], 0x29150137u);
}

TEST(DutKuiMemoryModelTest, DbusTraversesRegistered32To256AndRvActivePath)
{
    DutKuiMemoryModel model;
    constexpr uint32_t address = 0x29120014;
    ASSERT_TRUE(model.acceptDbus({address, 0xf, 0xaabbccdd}, false));

    auto outputs = model.clock(false);
    EXPECT_EQ(model.converterState(), SramConverter32To256::State::WaitAck);
    EXPECT_EQ(model.crossbarState(), DutKuiDataCrossbar::State::Idle);
    EXPECT_FALSE(outputs.dbus.valid);

    outputs = model.clock(false);
    EXPECT_EQ(model.crossbarState(), DutKuiDataCrossbar::State::RvActive);
    EXPECT_EQ(model.readWord(address), 0);

    outputs = model.clock(false);
    EXPECT_EQ(model.readWord(address), 0xaabbccddu);
    EXPECT_FALSE(outputs.dbus.valid);

    EXPECT_FALSE(model.clock(false).dbus.valid);
    EXPECT_FALSE(model.clock(false).dbus.valid);
    EXPECT_FALSE(model.clock(false).dbus.valid);
    outputs = model.clock(false);
    ASSERT_TRUE(outputs.dbus.valid);
    EXPECT_TRUE(outputs.dbus.isWrite);
    EXPECT_EQ(model.converterState(), SramConverter32To256::State::Idle);

    ASSERT_TRUE(model.acceptDbus({address, 0, 0}, false));
    for (int cycle = 0; cycle < 6; ++cycle) {
        EXPECT_FALSE(model.clock(false).dbus.valid) << "cycle=" << cycle;
    }
    outputs = model.clock(false);
    ASSERT_TRUE(outputs.dbus.valid);
    EXPECT_FALSE(outputs.dbus.isWrite);
    EXPECT_EQ(outputs.dbus.readData, 0xaabbccddu);
}

TEST(DutKuiMemoryModelTest, VeuUsesNative256BitMasterPath)
{
    DutKuiMemoryModel model;
    DutKuiVeuRequest request;
    request.transactionId = 7;
    request.address = 0x29120020;
    request.isWrite = true;
    request.writeStrobe = (uint32_t{1} << 0) | (uint32_t{1} << 31);
    request.data[0] = 0x12;
    request.data[31] = 0xfe;
    ASSERT_TRUE(model.acceptVeu(request));

    EXPECT_FALSE(model.clock(true).veuWrite.valid);
    EXPECT_EQ(model.crossbarState(), DutKuiDataCrossbar::State::Active);
    EXPECT_FALSE(model.clock(true).veuWrite.valid);
    EXPECT_EQ(model.readByte(0x29120020), 0x12);
    EXPECT_EQ(model.readByte(0x2912003f), 0xfe);
    EXPECT_EQ(model.readByte(0x29120021), 0);
    EXPECT_FALSE(model.clock(true).veuWrite.valid);
    const auto outputs = model.clock(true);
    ASSERT_TRUE(outputs.veuWrite.valid);
    EXPECT_TRUE(outputs.veuWrite.isWrite);
    EXPECT_EQ(outputs.veuWrite.transactionId, 7u);
}

TEST(DutKuiMemoryModelTest, ReturnsPipelinedVeuReadsInIssueOrder)
{
    DutKuiMemoryModel model;
    model.writeByte(0x29120020, 0x11);
    model.writeByte(0x29120040, 0x22);

    ASSERT_TRUE(model.acceptVeu({1, 0x29120020, false, 0, {}}));
    EXPECT_FALSE(model.clock(true).veuRead.valid);
    ASSERT_TRUE(model.acceptVeu({2, 0x29120040, false, 0, {}}));
    EXPECT_FALSE(model.clock(true).veuRead.valid);
    EXPECT_FALSE(model.clock(true).veuRead.valid);
    auto outputs = model.clock(true);
    ASSERT_TRUE(outputs.veuRead.valid);
    EXPECT_EQ(outputs.veuRead.transactionId, 1u);
    EXPECT_EQ(outputs.veuRead.readData[0], 0x11);
    outputs = model.clock(true);
    ASSERT_TRUE(outputs.veuRead.valid);
    EXPECT_EQ(outputs.veuRead.transactionId, 2u);
    EXPECT_EQ(outputs.veuRead.readData[0], 0x22);
}

TEST(DutKuiMemoryModelTest, SauAndVeuShareTheSameThreeRealBanks)
{
    DutKuiMemoryModel model;
    DutKuiVeuRequest veu;
    veu.transactionId = 1;
    veu.address = 0x29130020;
    veu.isWrite = true;
    veu.writeStrobe = 1;
    veu.data[0] = 0x5a;
    ASSERT_TRUE(model.acceptVeu(veu));

    SauMemoryOutput sau;
    sau.crossbarStart = true;
    model.clock(true, sau);

    sau.crossbarStart = false;
    sau.request.valid = true;
    sau.request.address = 0x29120020;
    sau.request.writeStrobe = 1;
    sau.request.writeData[0] = 0xa5;
    model.clock(true, sau);

    EXPECT_EQ(model.readByte(0x29120020), 0xa5);
    EXPECT_EQ(model.readByte(0x29130020), 0x5a);

    // The fourth decoded dut_kui port is tied to the wrapper dummy.
    model.writeByte(0x29150000, 0xff);
    EXPECT_EQ(model.readByte(0x29150000), 0);
}

TEST(DutKuiMemoryModelTest, ReportsRtlSameBankWinnerAndDroppedSauBeat)
{
    DutKuiMemoryModel model;
    DutKuiVeuRequest veu;
    veu.transactionId = 1;
    veu.address = 0x29120020;
    veu.isWrite = true;
    veu.writeStrobe = 1;
    veu.data[0] = 0x5a;
    ASSERT_TRUE(model.acceptVeu(veu));

    SauMemoryOutput sau;
    sau.crossbarStart = true;
    model.clock(true, sau);

    sau.crossbarStart = false;
    sau.request.valid = true;
    sau.request.address = 0x29120040;
    sau.request.writeStrobe = 1;
    sau.request.writeData[0] = 0xa5;
    const DutKuiMemoryOutputs outputs = model.clock(true, sau);

    EXPECT_TRUE(outputs.sameBankCollision);
    EXPECT_FALSE(outputs.masterAccepted[
        static_cast<uint8_t>(DutKuiDataMaster::Sau)]);
    EXPECT_TRUE(outputs.masterDropped[
        static_cast<uint8_t>(DutKuiDataMaster::Sau)]);
    EXPECT_TRUE(outputs.masterAccepted[
        static_cast<uint8_t>(DutKuiDataMaster::Veu)]);
    EXPECT_EQ(model.readByte(0x29120020), 0x5a);
    EXPECT_EQ(model.readByte(0x29120040), 0);
}

TEST(DutKuiMemoryModelTest, LimitsVeuOutstandingButQueuesDbusDuringLock)
{
    DutKuiMemoryModel::Config config;
    config.crossbarMasterResponseLatency = 8;
    DutKuiMemoryModel model(config);
    for (uint64_t id = 1; id <= 4; ++id) {
        ASSERT_TRUE(model.acceptVeu({id, 0x29120000, false, 0, {}}));
        model.clock(true);
    }
    EXPECT_EQ(model.veuOutstandingCount(), 4u);
    EXPECT_FALSE(model.acceptVeu({5, 0x29120000, false, 0, {}}));

    // The RTL converter may capture DBUS while the crossbar is ACTIVE; the
    // request waits until the subcore lock ends instead of being rejected.
    EXPECT_TRUE(model.acceptDbus({0x29120000, 0, 0}, true));
    EXPECT_TRUE(model.dbusHasOutstanding());
    for (int cycle = 0; cycle < 4; ++cycle) {
        EXPECT_FALSE(model.clock(true).dbus.valid);
    }

    DutKuiMemoryOutputs outputs;
    for (int cycle = 0; cycle < 12 && !outputs.dbus.valid; ++cycle) {
        outputs = model.clock(false);
    }
    EXPECT_TRUE(outputs.dbus.valid);
}

} // namespace
} // namespace brs
} // namespace gem5
