/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/error/lrvx_error.h"
#include "lrvx/replay/tape_diff.h"
#include "lrvx/replay/writers/binary_log_writer.h"

#include <gtest/gtest.h>

#include <array>
#include <filesystem>

using namespace lrvx::replay;

namespace
{
constexpr int64_t kStart = 1'700'000'000'000'000'000;

class TapeDiffTest : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    _root = std::filesystem::temp_directory_path() / "lrvx_test_tape_diff";
    std::filesystem::remove_all(_root);
    std::filesystem::create_directories(_root);
  }

  void TearDown() override { std::filesystem::remove_all(_root); }

  void tape(const char* name, int64_t price = 100, int64_t quantity = 10,
            bool trade = false, bool delta = false, bool trailingSnapshot = false)
  {
    BinaryLogWriter writer(WriterConfig{.output_dir = _root / name});
    if (trade)
    {
      ASSERT_TRUE(writer.writeTrade({.exchange_ts_ns = kStart, .price_raw = 90, .qty_raw = 5, .symbol_id = 1}));
    }
    BookRecordHeader book{.exchange_ts_ns = kStart + 10, .seq = 1, .symbol_id = 1, .bid_count = 1, .ask_count = 1};
    const std::array<BookLevel, 1> bids{{{price, quantity}}};
    const std::array<BookLevel, 1> asks{{{102, 10}}};
    ASSERT_TRUE(writer.writeBook(book, bids, asks));
    if (delta)
    {
      book.exchange_ts_ns += 10;
      book.seq++;
      book.type = 1;
      ASSERT_TRUE(writer.writeBook(book, bids, asks));
    }
    if (trailingSnapshot)
    {
      book.exchange_ts_ns = kStart + 30;
      book.seq = 3;
      book.type = 0;
      ASSERT_TRUE(writer.writeBook(book, bids, asks));
    }
    writer.close();
  }

  std::filesystem::path _root;
};

TEST_F(TapeDiffTest, IdenticalBooksAndTradesCompareEqual)
{
  tape("first", 100, 10, true, true);
  tape("second", 100, 10, true, true);
  const auto result = diffTapes(_root / "first", _root / "second");
  EXPECT_TRUE(result.equal);
  EXPECT_EQ(result.left_count, 1);
  EXPECT_EQ(result.left_events[static_cast<uint8_t>(EventType::BookSnapshot)], 1);
  EXPECT_EQ(result.left_events[static_cast<uint8_t>(EventType::BookDelta)], 1);
  EXPECT_EQ(result.left_events, result.right_events);
  EXPECT_TRUE(result.mismatches.empty());
}

TEST_F(TapeDiffTest, DifferentBookPricesOrQuantitiesCompareUnequal)
{
  tape("first");
  tape("price", 101, 10);
  tape("quantity", 100, 11);
  const auto price = diffTapes(_root / "first", _root / "price");
  EXPECT_FALSE(price.equal);
  ASSERT_EQ(price.mismatches.size(), 1);
  EXPECT_EQ(price.mismatches.front().left.price_raw, 100);
  EXPECT_EQ(price.mismatches.front().right.price_raw, 101);
  EXPECT_EQ(price.mismatches.front().left_kind, static_cast<uint8_t>(EventType::BookSnapshot));
  const auto quantity = diffTapes(_root / "first", _root / "quantity");
  EXPECT_FALSE(quantity.equal);
  ASSERT_EQ(quantity.mismatches.size(), 1);
  EXPECT_EQ(quantity.mismatches.front().left.qty_raw, 10);
  EXPECT_EQ(quantity.mismatches.front().right.qty_raw, 11);
}

TEST_F(TapeDiffTest, MatchingTradesDoNotHideDifferentBooks)
{
  tape("first", 100, 10, true);
  tape("second", 101, 10, true);
  const auto result = diffTapes(_root / "first", _root / "second");
  EXPECT_FALSE(result.equal);
  EXPECT_EQ(result.left_count, result.right_count);
  EXPECT_EQ(result.first_divergence_index, 1);
}

TEST_F(TapeDiffTest, AnExtraDeltaReportsTheMissingSide)
{
  tape("first", 100, 10, false, true);
  tape("second");
  const auto result = diffTapes(_root / "first", _root / "second");
  EXPECT_FALSE(result.equal);
  EXPECT_EQ(result.first_divergence_index, 1);
  ASSERT_EQ(result.mismatches.size(), 1);
  EXPECT_EQ(result.mismatches.front().left_kind, static_cast<uint8_t>(EventType::BookDelta));
  EXPECT_EQ(result.mismatches.front().right_kind, 0);
  EXPECT_EQ(result.left_events[static_cast<uint8_t>(EventType::BookDelta)], 1);
  EXPECT_EQ(result.right_events[static_cast<uint8_t>(EventType::BookDelta)], 0);
}

TEST_F(TapeDiffTest, ADeltaMissingBetweenSnapshotsChangesTheEventOrder)
{
  tape("first", 100, 10, false, true, true);
  tape("second", 100, 10, false, false, true);
  const auto result = diffTapes(_root / "first", _root / "second");
  EXPECT_FALSE(result.equal);
  EXPECT_EQ(result.first_divergence_index, 1);
  ASSERT_FALSE(result.mismatches.empty());
  EXPECT_EQ(result.mismatches.front().left_kind, static_cast<uint8_t>(EventType::BookDelta));
  EXPECT_EQ(result.mismatches.front().right_kind, static_cast<uint8_t>(EventType::BookSnapshot));
}

TEST_F(TapeDiffTest, FailureOnTheOtherTapeReachesTheCaller)
{
  tape("first");
  BinaryLogWriter writer(WriterConfig{.output_dir = _root / "out_of_order"});
  BookRecordHeader book{.exchange_ts_ns = kStart + 11'000'000'000, .symbol_id = 1};
  ASSERT_TRUE(writer.writeBook(book, {}, {}));
  book.exchange_ts_ns = kStart;
  ASSERT_TRUE(writer.writeBook(book, {}, {}));
  writer.close();
  EXPECT_THROW(diffTapes(_root / "first", _root / "out_of_order"), lrvx::LrvxError);
}

TEST_F(TapeDiffTest, OptionQuoteChangeComparesUnequal)
{
  for (const auto [name, bid_iv] : {std::pair{"first", 25}, std::pair{"second", 26}})
  {
    BinaryLogWriter writer(WriterConfig{.output_dir = _root / name});
    ASSERT_TRUE(writer.writeOptionQuote({.exchange_ts_ns = kStart, .bid_iv_raw = bid_iv, .symbol_id = 1}));
    writer.close();
  }
  const auto result = diffTapes(_root / "first", _root / "second");
  EXPECT_FALSE(result.equal);
  ASSERT_EQ(result.mismatches.size(), 1);
  EXPECT_EQ(result.mismatches.front().left_kind, static_cast<uint8_t>(EventType::OptionQuote));
}

TEST_F(TapeDiffTest, InspectionUsesTimestampsFromEveryEvent)
{
  tape("first", 100, 10, true, true);
  const auto result = inspectTape(_root / "first");
  EXPECT_EQ(result.first_ts_ns, kStart);
  EXPECT_EQ(result.last_ts_ns, kStart + 20);
  EXPECT_EQ(result.events[static_cast<uint8_t>(EventType::BookSnapshot)], 1);
  EXPECT_EQ(result.events[static_cast<uint8_t>(EventType::BookDelta)], 1);
}

TEST_F(TapeDiffTest, ADirectoryMustExist)
{
  EXPECT_THROW(diffTapes(_root / "missing", _root / "missing2"), lrvx::LrvxError);
  EXPECT_THROW(inspectTape(_root / "missing"), lrvx::LrvxError);
}
}  // namespace
