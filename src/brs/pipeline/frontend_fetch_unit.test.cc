#include "brs/pipeline/frontend_fetch_unit.hh"

#include <gtest/gtest.h>

namespace gem5
{
namespace
{

uint32_t
word(uint16_t high, uint16_t low)
{
    return (static_cast<uint32_t>(high) << 16) | low;
}

void
advanceResetEnd(FrontendFetchUnit &frontend, uint32_t textEnd)
{
    FrontendFetchUnit::Input input;
    input.textEnd = textEnd;
    frontend.step(input);
    frontend.step(input);
}

FrontendAligner::Input
alignerInput(bool valid, uint32_t bits, uint32_t addr)
{
    FrontendAligner::Input input;
    input.fetchInstrValid = valid;
    input.fetchInstrBits = bits;
    input.fetchInstrAddr = addr;
    return input;
}

FrontendFetchUnit::Input
responseInput(uint32_t textEnd, const FetchBlock &block, bool stall = false)
{
    FrontendFetchUnit::Input input;
    input.stall = stall;
    input.textEnd = textEnd;
    input.responseValid = true;
    input.response = block;
    return input;
}

TEST(FrontendAlignerTest, EmitsAlignedRv32Instruction)
{
    FrontendAligner aligner;
    aligner.reset(0);

    const auto out = aligner.step(alignerInput(true, 0x00500093, 0));

    EXPECT_TRUE(out.alignedInstrValid);
    EXPECT_EQ(out.alignedInstrBits, 0x00500093);
    EXPECT_EQ(out.nextInstrAddr, 4);
    EXPECT_FALSE(out.stopFetch);
}

TEST(FrontendAlignerTest, DoesNotReplayRv32InstructionWithoutNewWord)
{
    FrontendAligner aligner;
    aligner.reset(0);

    const auto first = aligner.step(
        alignerInput(true, 0x00500093, 0));
    ASSERT_TRUE(first.alignedInstrValid);

    const auto waiting = aligner.step(
        alignerInput(false, 0, first.nextInstrAddr));
    EXPECT_FALSE(waiting.alignedInstrValid);
}

TEST(FrontendAlignerTest, EmitsTwoCompressedInstructionsFromOneWord)
{
    FrontendAligner aligner;
    aligner.reset(0);

    const auto first = aligner.step(
        alignerInput(true, word(0x0001, 0x0001), 0));

    EXPECT_TRUE(first.alignedInstrValid);
    EXPECT_EQ(first.alignedInstrBits, 0x0001);
    EXPECT_EQ(first.nextInstrAddr, 2);
    EXPECT_TRUE(first.stopFetch);

    const auto second = aligner.step(alignerInput(false, 0, 2));

    EXPECT_TRUE(second.alignedInstrValid);
    EXPECT_EQ(second.alignedInstrBits, 0x0001);
    EXPECT_EQ(second.nextInstrAddr, 4);
    EXPECT_FALSE(second.stopFetch);
}

TEST(FrontendAlignerTest, ConcatenatesRv32InstructionAcrossWords)
{
    FrontendAligner aligner;
    aligner.reset(0);

    aligner.step(alignerInput(true, word(0x567b, 0x0001), 0));

    const auto out = aligner.step(
        alignerInput(true, word(0x0001, 0x1234), 2));

    EXPECT_TRUE(out.alignedInstrValid);
    EXPECT_EQ(out.alignedInstrBits, 0x1234567b);
    EXPECT_EQ(out.nextInstrAddr, 6);
    EXPECT_TRUE(out.stopFetch);
}

TEST(FetchFifoTest, PushesOnlyValidWordsForMisalignedFetch)
{
    FetchFifo fifo(12);
    FetchBlock block;
    block.fetchAddr = 8;
    block.blockAddr = 8;
    block.words = {0, 1, 2, 3};

    EXPECT_TRUE(fifo.pushBlock(block));
    ASSERT_EQ(fifo.count(), 2);
    EXPECT_EQ(fifo.front().addr, 16);
    EXPECT_EQ(fifo.front().word, 2);
    fifo.pop();
    EXPECT_EQ(fifo.front().addr, 20);
    EXPECT_EQ(fifo.front().word, 3);
}

TEST(FetchFifoTest, UpdatesCountForSameCyclePushAndPop)
{
    FetchFifo fifo(12);
    FetchFifo::CycleInput first;
    first.pushCount = 4;
    first.pushEntries = {{
        {0, 10}, {4, 11}, {8, 12}, {12, 13}
    }};
    fifo.step(first);
    ASSERT_EQ(fifo.count(), 4);

    FetchFifo::CycleInput second;
    second.pop = true;
    second.pushCount = 4;
    second.pushEntries = {{
        {16, 14}, {20, 15}, {24, 16}, {28, 17}
    }};
    fifo.step(second);

    EXPECT_EQ(fifo.count(), 7);
    EXPECT_EQ(fifo.front().addr, 4);
    EXPECT_EQ(fifo.front().word, 11);
}

TEST(FetchFifoTest, FlushAllClearsPointersAndCount)
{
    FetchFifo fifo(12);
    FetchFifo::CycleInput push;
    push.pushCount = 2;
    push.pushEntries = {{
        {0, 10}, {4, 11}, {}, {}
    }};
    fifo.step(push);
    ASSERT_EQ(fifo.count(), 2);

    FetchFifo::CycleInput flush;
    flush.flushAll = true;
    fifo.step(flush);

    EXPECT_TRUE(fifo.empty());
    EXPECT_EQ(fifo.count(), 0);

    fifo.step(push);
    EXPECT_EQ(fifo.front().addr, 0);
    EXPECT_EQ(fifo.front().word, 10);
}

TEST(FetchBusUnitTest, DiscardsFlushedInFlightResponse)
{
    FetchBusUnit ibu;
    ibu.reset(0);
    EXPECT_EQ(ibu.requestBlockAddr(), 0);
    ibu.markRequestIssued();
    ibu.flush(0x40);

    FetchBlock oldBlock;
    oldBlock.blockAddr = 0;
    oldBlock.fetchAddr = 0;
    EXPECT_FALSE(ibu.acceptResponse(oldBlock));
    EXPECT_EQ(ibu.requestBlockAddr(), 0x40);
}

TEST(FetchBusUnitTest, TracksExactRequestAndWordAlignedResponse)
{
    FetchBusUnit ibu;
    ibu.reset(6);

    EXPECT_EQ(ibu.requestFetchAddr(), 6);
    EXPECT_EQ(ibu.requestBlockAddr(), 4);
    ibu.markRequestIssued();

    FetchBlock block;
    block.fetchAddr = 6;
    block.blockAddr = 4;
    EXPECT_TRUE(ibu.acceptResponse(block));
    EXPECT_EQ(ibu.requestFetchAddr(), 16);
}

TEST(FrontendFetchUnitTest, WaitsTwoActiveCyclesAfterReset)
{
    FrontendFetchUnit frontend;
    frontend.reset(0);

    FrontendFetchUnit::Input input;
    input.textEnd = 16;

    EXPECT_FALSE(frontend.step(input).requestValid);
    EXPECT_FALSE(frontend.step(input).requestValid);

    const auto out = frontend.step(input);
    EXPECT_TRUE(out.requestValid);
    EXPECT_EQ(out.requestAddr, 0);
    EXPECT_EQ(out.requestFetchAddr, 0);
    EXPECT_EQ(frontend.getIbusReqCount(), 0);
}

TEST(FrontendFetchUnitTest, DoesNotEmitPastTextEnd)
{
    FrontendFetchUnit frontend;
    frontend.reset(0);
    advanceResetEnd(frontend, 16);

    FrontendFetchUnit::Input requestInput;
    requestInput.textEnd = 16;
    auto out = frontend.step(requestInput);
    ASSERT_TRUE(out.requestValid);
    frontend.markRequestIssued();

    FetchBlock block;
    block.fetchAddr = 0;
    block.blockAddr = 0;
    block.words = {0x00500093, 0x00000013, 0x00000013, 0};

    out = frontend.step(responseInput(0, block));

    EXPECT_FALSE(out.instValid);
    EXPECT_EQ(frontend.getPC(), 0);
}

TEST(FrontendFetchUnitTest, BypassesReturnedBlockWhenFifoIsEmpty)
{
    FrontendFetchUnit frontend;
    frontend.reset(0);
    advanceResetEnd(frontend, 16);

    FrontendFetchUnit::Input input;
    input.textEnd = 16;
    auto out = frontend.step(input);
    ASSERT_TRUE(out.requestValid);
    frontend.markRequestIssued();

    FetchBlock block;
    block.fetchAddr = 0;
    block.blockAddr = 0;
    block.words = {0x00500093, 0x00600113, 0x00700193, 0};

    out = frontend.step(responseInput(16, block));

    EXPECT_FALSE(out.instValid);

    input = {};
    input.textEnd = 16;
    out = frontend.step(input);
    ASSERT_TRUE(out.instValid);
    EXPECT_EQ(out.pc, 0);
    EXPECT_EQ(out.instr, 0x00500093);
    EXPECT_EQ(frontend.getPC(), 8);

    input = {};
    input.textEnd = 16;
    out = frontend.step(input);
    ASSERT_TRUE(out.instValid);
    EXPECT_EQ(out.pc, 4);
    EXPECT_EQ(out.instr, 0x00600113);
}

TEST(FrontendFetchUnitTest, BypassesFirstValidWordForMisalignedFetch)
{
    FrontendFetchUnit frontend;
    frontend.reset(8);
    advanceResetEnd(frontend, 16);

    FrontendFetchUnit::Input input;
    input.textEnd = 16;
    auto out = frontend.step(input);
    ASSERT_TRUE(out.requestValid);
    EXPECT_EQ(out.requestAddr, 8);
    frontend.markRequestIssued();

    FetchBlock block;
    block.fetchAddr = 8;
    block.blockAddr = 8;
    block.words = {0x00100093, 0x00200113, 0x00300193, 0x00400213};

    out = frontend.step(responseInput(16, block));

    EXPECT_FALSE(out.instValid);

    input = {};
    input.textEnd = 16;
    out = frontend.step(input);
    ASSERT_TRUE(out.instValid);
    EXPECT_EQ(out.pc, 8);
    EXPECT_EQ(out.instr, 0x00300193);

    input = {};
    input.textEnd = 16;
    out = frontend.step(input);
    ASSERT_TRUE(out.instValid);
    EXPECT_EQ(out.pc, 12);
    EXPECT_EQ(out.instr, 0x00400213);
}

TEST(FrontendFetchUnitTest, AcceptsResponseWhileStalled)
{
    FrontendFetchUnit frontend;
    frontend.reset(0);
    advanceResetEnd(frontend, 16);

    FrontendFetchUnit::Input input;
    input.textEnd = 16;
    auto out = frontend.step(input);
    ASSERT_TRUE(out.requestValid);
    frontend.markRequestIssued();

    FetchBlock block;
    block.fetchAddr = 0;
    block.blockAddr = 0;
    block.words = {0x00500093, 0x00600113, 0, 0};

    out = frontend.step(responseInput(16, block, true));
    EXPECT_FALSE(out.instValid);

    input = {};
    input.textEnd = 16;
    out = frontend.step(input);
    EXPECT_FALSE(out.instValid);

    out = frontend.step(input);
    ASSERT_TRUE(out.instValid);
    EXPECT_EQ(out.pc, 0);
    EXPECT_EQ(out.instr, 0x00500093);
}

TEST(FrontendFetchUnitTest, WaitsOneEdgeAfterPoppingFullFifoToRequest)
{
    FrontendFetchUnit frontend;
    frontend.reset(0);
    advanceResetEnd(frontend, 64);

    FrontendFetchUnit::Input input;
    input.textEnd = 64;
    auto out = frontend.step(input);
    ASSERT_TRUE(out.requestValid);
    frontend.markRequestIssued();

    FetchBlock block;
    block.fetchAddr = 0;
    block.blockAddr = 0;
    block.words = {
        0x00500093, 0x00600113, 0x00700193, 0x00800213};

    // Holding the frontend prevents the response bypass from consuming a
    // word, so the registered FIFO becomes full.
    out = frontend.step(responseInput(64, block, true));
    EXPECT_FALSE(out.requestValid);

    // This edge pops the first word.  RTL still observes the old full count
    // for its request decision, so a replacement request is not yet visible.
    input = {};
    input.textEnd = 64;
    out = frontend.step(input);
    EXPECT_FALSE(out.requestValid);

    // On the following edge the registered count has room and the next block
    // request may be issued.
    out = frontend.step(input);
    EXPECT_TRUE(out.requestValid);
    EXPECT_EQ(out.requestFetchAddr, 16);
}

TEST(FrontendFetchUnitTest, BtbMatchDuringStallFlushesOnceAndHoldsPc)
{
    FrontendFetchUnit frontend;
    frontend.enablePrediction(true);
    frontend.reset(0);
    frontend.trainBranch(0, 32);
    advanceResetEnd(frontend, 64);
    FrontendFetchUnit::Input input;
    input.textEnd = 64;
    ASSERT_TRUE(frontend.step(input).requestValid);
    frontend.markRequestIssued();
    FetchBlock block{};
    block.words[0] = 0x00001063;
    frontend.step(responseInput(64, block));

    input.stall = true;
    auto out = frontend.step(input);
    ASSERT_TRUE(out.instValid);
    EXPECT_TRUE(out.predicted);
    EXPECT_TRUE(out.requestValid);
    EXPECT_EQ(out.requestFetchAddr, 4);
    EXPECT_EQ(frontend.getPC(), 4);
    frontend.markRequestIssued();
    EXPECT_FALSE(frontend.step(input).predicted);
    input.stall = false;
    out = frontend.step(input);
    EXPECT_TRUE(out.instValid);
    EXPECT_EQ(out.pc, 0);
    EXPECT_FALSE(out.predicted);
    EXPECT_EQ(frontend.getFifoFlushCount(), 1);
}

TEST(FrontendFetchUnitTest, HoldsIfOutputRegisterWhileStalled)
{
    FrontendFetchUnit frontend;
    frontend.reset(0);
    advanceResetEnd(frontend, 16);

    FrontendFetchUnit::Input input;
    input.textEnd = 16;
    auto out = frontend.step(input);
    ASSERT_TRUE(out.requestValid);
    frontend.markRequestIssued();

    FetchBlock block;
    block.fetchAddr = 0;
    block.blockAddr = 0;
    block.words = {0x00500093, 0x00600113, 0, 0};

    out = frontend.step(responseInput(16, block));
    EXPECT_FALSE(out.instValid);

    input = {};
    input.textEnd = 16;
    out = frontend.step(input);
    ASSERT_TRUE(out.instValid);
    EXPECT_EQ(out.instr, 0x00500093);

    input.stall = true;
    out = frontend.step(input);
    ASSERT_TRUE(out.instValid);
    EXPECT_EQ(out.instr, 0x00600113);

    out = frontend.step(input);
    ASSERT_TRUE(out.instValid);
    EXPECT_EQ(out.instr, 0x00600113);
}

TEST(FrontendFetchUnitTest, RequestsTrueFetchAddrForMisalignedResetPc)
{
    FrontendFetchUnit frontend;
    frontend.reset(6);
    advanceResetEnd(frontend, 32);

    FrontendFetchUnit::Input input;
    input.textEnd = 32;
    auto out = frontend.step(input);
    ASSERT_TRUE(out.requestValid);
    EXPECT_EQ(out.requestAddr, 6);
    EXPECT_EQ(out.requestFetchAddr, 6);
}

TEST(FrontendFetchUnitTest, RequestsTrueFetchAddrAfterMisalignedRedirect)
{
    FrontendFetchUnit frontend;
    frontend.reset(0);
    advanceResetEnd(frontend, 32);

    FrontendFetchUnit::Input input;
    input.textEnd = 32;
    auto out = frontend.step(input);
    ASSERT_TRUE(out.requestValid);
    frontend.markRequestIssued();

    input = {};
    input.textEnd = 32;
    input.redirect = true;
    input.redirectTarget = 8;
    out = frontend.step(input);

    EXPECT_FALSE(out.requestValid);
    EXPECT_EQ(frontend.getPC(), 8);

    FetchBlock oldBlock;
    oldBlock.fetchAddr = 0;
    oldBlock.blockAddr = 0;
    oldBlock.words = {0, 0, 0, 0};

    input = {};
    input.textEnd = 32;
    input.responseValid = true;
    input.response = oldBlock;
    out = frontend.step(input);

    EXPECT_FALSE(out.requestValid);

    input = {};
    input.textEnd = 32;
    out = frontend.step(input);
    ASSERT_TRUE(out.requestValid);
    EXPECT_EQ(out.requestAddr, 8);
    EXPECT_EQ(out.requestFetchAddr, 8);
}

TEST(FrontendFetchUnitTest, RedirectAndOldResponseDoNotReissueSameEdge)
{
    FrontendFetchUnit frontend;
    frontend.reset(0);
    advanceResetEnd(frontend, 64);

    FrontendFetchUnit::Input input;
    input.textEnd = 64;
    auto out = frontend.step(input);
    ASSERT_TRUE(out.requestValid);
    frontend.markRequestIssued();

    FetchBlock oldBlock;
    oldBlock.fetchAddr = 0;
    oldBlock.blockAddr = 0;
    oldBlock.words = {0x00500093, 0, 0, 0};

    input = {};
    input.textEnd = 64;
    input.redirect = true;
    input.redirectTarget = 0x20;
    input.responseValid = true;
    input.response = oldBlock;
    out = frontend.step(input);

    EXPECT_FALSE(out.requestValid);
    EXPECT_FALSE(out.instValid);
    EXPECT_EQ(frontend.getPC(), 0x20);

    input = {};
    input.textEnd = 64;
    out = frontend.step(input);
    ASSERT_TRUE(out.requestValid);
    EXPECT_EQ(out.requestAddr, 0x20);
    EXPECT_EQ(out.requestFetchAddr, 0x20);
}

TEST(FrontendFetchUnitTest, RedirectClearsRegisteredIfOutput)
{
    FrontendFetchUnit frontend;
    frontend.reset(0);
    advanceResetEnd(frontend, 128);

    FrontendFetchUnit::Input input;
    input.textEnd = 128;
    auto out = frontend.step(input);
    ASSERT_TRUE(out.requestValid);
    frontend.markRequestIssued();

    FetchBlock block;
    block.fetchAddr = 0;
    block.blockAddr = 0;
    block.words = {0x00500093, 0x00600113, 0, 0};

    out = frontend.step(responseInput(128, block));
    EXPECT_FALSE(out.instValid);

    input = {};
    input.textEnd = 128;
    out = frontend.step(input);
    ASSERT_TRUE(out.instValid);
    EXPECT_EQ(out.instr, 0x00500093);

    input = {};
    input.redirect = true;
    input.redirectTarget = 0x40;
    input.textEnd = 128;
    out = frontend.step(input);

    EXPECT_FALSE(out.instValid);
    EXPECT_EQ(frontend.getPC(), 0x40);
}

} // anonymous namespace
} // namespace gem5
