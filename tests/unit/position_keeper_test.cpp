#include "risk/position_keeper.hpp"

#include "utils/fake_gateway.hpp"

#include <gtest/gtest.h>

#include <cstdio>
#include <string>

namespace ttt::risk {
namespace {

using gw::ExecType;
using gw::Side;

constexpr gw::Price kPx = 1'500'000; // $150.0000

class PositionKeeperTest : public ::testing::Test {
protected:
  PositionKeeperTest() : pk_(gw_.state, 64, 4) {
    aapl_ = *pk_.add_symbol(itch::Symbol::from("AAPL"));
    msft_ = *pk_.add_symbol(itch::Symbol::from("MSFT"));
  }

  // what RiskGate::new_order does after its checks
  gw::OrderId send(uint16_t slot, Side side, gw::Qty qty, gw::Tif tif = gw::Tif::Day) {
    const auto id = gw_.send_new({pk_.at(slot).symbol, kPx, qty, side, tif});
    EXPECT_TRUE(id);
    pk_.on_sent(*id, slot, side, qty);
    return *id;
  }
  void apply(std::optional<gw::ExecEvent> ev) {
    ASSERT_TRUE(ev);
    pk_.on_exec(*ev);
  }
  gw::OrderId live(uint16_t slot, Side side, gw::Qty qty) {
    const auto id = send(slot, side, qty);
    apply(gw_.state.on_accepted(id, true, qty, 1));
    return id;
  }

  test::FakeGateway gw_;
  PositionKeeper pk_;
  uint16_t aapl_ = 0, msft_ = 0;
};

// --- symbols --------------------------------------------------------------------------

TEST_F(PositionKeeperTest, AddSymbolIsIdempotentAndBounded) {
  EXPECT_EQ(pk_.add_symbol(itch::Symbol::from("AAPL")), aapl_);
  EXPECT_EQ(pk_.slot_of(itch::Symbol::from("MSFT")), msft_);
  EXPECT_FALSE(pk_.slot_of(itch::Symbol::from("TSLA")));

  EXPECT_TRUE(pk_.add_symbol(itch::Symbol::from("TSLA")));
  EXPECT_TRUE(pk_.add_symbol(itch::Symbol::from("NVDA")));
  EXPECT_FALSE(pk_.add_symbol(itch::Symbol::from("AMZN"))); // max_symbols = 4
  EXPECT_EQ(pk_.all().size(), 4u);
}

// --- exposure -------------------------------------------------------------------------

TEST_F(PositionKeeperTest, SentOrderCountsAsOpenExposure) {
  const auto id = send(aapl_, Side::Buy, 300);
  EXPECT_EQ(pk_.at(aapl_).open_buy, 300);
  EXPECT_EQ(pk_.at(aapl_).open_sell, 0);
  EXPECT_EQ(pk_.slot_of_order(id), aapl_);
  EXPECT_FALSE(pk_.no_exposure());

  apply(gw_.state.on_accepted(id, true, 300, 1)); // same open qty: no change
  EXPECT_EQ(pk_.at(aapl_).open_buy, 300);
}

TEST_F(PositionKeeperTest, SymbolsAreIndependent) {
  live(aapl_, Side::Buy, 100);
  live(msft_, Side::Sell, 200);
  EXPECT_EQ(pk_.at(aapl_).open_buy, 100);
  EXPECT_EQ(pk_.at(aapl_).open_sell, 0);
  EXPECT_EQ(pk_.at(msft_).open_sell, 200);
  EXPECT_EQ(pk_.at(msft_).open_buy, 0);
}

TEST_F(PositionKeeperTest, RejectReleasesExposure) {
  const auto id = send(aapl_, Side::Buy, 300);
  apply(gw_.state.on_rejected(id, 0, 'S'));
  EXPECT_EQ(pk_.at(aapl_).open_buy, 0);
  EXPECT_TRUE(pk_.no_exposure());
}

TEST_F(PositionKeeperTest, DeadIocReleasesExposure) {
  const auto id = send(aapl_, Side::Sell, 300, gw::Tif::Ioc);
  apply(gw_.state.on_accepted(id, false, 300, 1));
  EXPECT_EQ(pk_.at(aapl_).open_sell, 0);
  EXPECT_EQ(pk_.at(aapl_).position, 0);
}

TEST_F(PositionKeeperTest, PartialAndFullCancel) {
  const auto id = live(aapl_, Side::Buy, 1000);
  ASSERT_TRUE(gw_.send_cancel(id, 400));
  apply(gw_.state.on_canceled(id, 600, 'U'));
  EXPECT_EQ(pk_.at(aapl_).open_buy, 400);

  ASSERT_TRUE(gw_.send_cancel(id, 0));
  apply(gw_.state.on_canceled(id, 400, 'U'));
  EXPECT_EQ(pk_.at(aapl_).open_buy, 0);
  EXPECT_EQ(pk_.at(aapl_).position, 0);
}

// --- fills ----------------------------------------------------------------------------

TEST_F(PositionKeeperTest, BuyFillsMoveExposureIntoPosition) {
  const auto id = live(aapl_, Side::Buy, 300);
  apply(gw_.state.on_executed(id, 100, kPx, 1));
  EXPECT_EQ(pk_.at(aapl_).position, 100);
  EXPECT_EQ(pk_.at(aapl_).open_buy, 200);
  EXPECT_EQ(pk_.at(aapl_).cash, -100 * int64_t(kPx));

  apply(gw_.state.on_executed(id, 200, kPx + 100, 2));
  EXPECT_EQ(pk_.at(aapl_).position, 300);
  EXPECT_EQ(pk_.at(aapl_).open_buy, 0);
  EXPECT_EQ(pk_.at(aapl_).cash, -100 * int64_t(kPx) - 200 * int64_t(kPx + 100));
  EXPECT_TRUE(pk_.no_exposure());
}

TEST_F(PositionKeeperTest, SellFillsGoShort) {
  const auto id = live(aapl_, Side::Sell, 200);
  apply(gw_.state.on_executed(id, 200, kPx, 1));
  EXPECT_EQ(pk_.at(aapl_).position, -200);
  EXPECT_EQ(pk_.at(aapl_).open_sell, 0);
  EXPECT_EQ(pk_.at(aapl_).cash, 200 * int64_t(kPx));
}

TEST_F(PositionKeeperTest, PnlMarksPositionAgainstCash) {
  const auto buy = live(aapl_, Side::Buy, 100);
  apply(gw_.state.on_executed(buy, 100, kPx, 1));
  EXPECT_EQ(pk_.at(aapl_).pnl(kPx), 0);
  EXPECT_EQ(pk_.at(aapl_).pnl(kPx + 100), 100 * 100); // +$0.01 * 100 shares
  EXPECT_EQ(pk_.at(aapl_).pnl(kPx - 500), -100 * 500);

  // round trip: sell the 100 back higher, PnL is locked in whatever the mark
  const auto sell = live(aapl_, Side::Sell, 100);
  apply(gw_.state.on_executed(sell, 100, kPx + 200, 2));
  EXPECT_EQ(pk_.at(aapl_).position, 0);
  EXPECT_EQ(pk_.at(aapl_).pnl(1), 100 * 200);
  EXPECT_EQ(pk_.at(aapl_).pnl(9'999'999), 100 * 200);
}

TEST_F(PositionKeeperTest, IgnoredEventsDoNotReachTheKeeper) {
  // OrderState drops duplicates, so the keeper never double-counts a fill
  const auto id = live(aapl_, Side::Buy, 100);
  apply(gw_.state.on_executed(id, 100, kPx, 1));
  EXPECT_FALSE(gw_.state.on_executed(id, 100, kPx, 1)); // replayed duplicate
  EXPECT_EQ(pk_.at(aapl_).position, 100);
}

// --- replace --------------------------------------------------------------------------

TEST_F(PositionKeeperTest, ReplaceUpCountsWhileInFlight) {
  const auto id = live(aapl_, Side::Buy, 300);
  ASSERT_TRUE(gw_.send_replace(id, 500, kPx));
  pk_.on_replace_sent(id, 500);
  EXPECT_EQ(pk_.at(aapl_).open_buy, 500);

  apply(gw_.state.on_replaced(id, 1, true, 500, kPx));
  EXPECT_EQ(pk_.at(aapl_).open_buy, 500); // confirmed, no double count
}

TEST_F(PositionKeeperTest, RejectedReplaceUpComesBackOff) {
  const auto id = live(aapl_, Side::Buy, 300);
  ASSERT_TRUE(gw_.send_replace(id, 500, kPx));
  pk_.on_replace_sent(id, 500);
  apply(gw_.state.on_rejected(id, 1, 'O'));
  EXPECT_EQ(pk_.at(aapl_).open_buy, 300);
}

TEST_F(PositionKeeperTest, ReplaceDownCountsOnlyWhenConfirmed) {
  const auto id = live(aapl_, Side::Sell, 500);
  ASSERT_TRUE(gw_.send_replace(id, 200, kPx));
  pk_.on_replace_sent(id, 200);
  EXPECT_EQ(pk_.at(aapl_).open_sell, 500); // still at risk until confirmed

  apply(gw_.state.on_replaced(id, 1, true, 200, kPx));
  EXPECT_EQ(pk_.at(aapl_).open_sell, 200);
}

TEST_F(PositionKeeperTest, ReplaceToZeroReleasesEverything) {
  const auto id = live(aapl_, Side::Buy, 500);
  ASSERT_TRUE(gw_.send_replace(id, 0, kPx));
  pk_.on_replace_sent(id, 0);
  apply(gw_.state.on_replaced(id, 1, false, 0, kPx));
  EXPECT_TRUE(pk_.no_exposure());
}

// --- a whole session ------------------------------------------------------------------

TEST_F(PositionKeeperTest, ExposureReturnsToZeroWhenAllOrdersTerminal) {
  const auto a = live(aapl_, Side::Buy, 300);
  const auto b = live(aapl_, Side::Sell, 200);
  const auto c = live(msft_, Side::Buy, 100);

  apply(gw_.state.on_executed(a, 100, kPx, 1));
  ASSERT_TRUE(gw_.send_replace(b, 400, kPx));
  pk_.on_replace_sent(b, 400);
  apply(gw_.state.on_replaced(b, 1, true, 400, kPx));
  apply(gw_.state.on_executed(b, 150, kPx, 2));
  apply(gw_.state.on_executed(c, 100, kPx, 3));

  ASSERT_TRUE(gw_.send_cancel(a, 0));
  apply(gw_.state.on_canceled(a, 200, 'U'));
  ASSERT_TRUE(gw_.send_cancel(b, 0));
  apply(gw_.state.on_canceled(b, 250, 'U'));

  EXPECT_TRUE(pk_.no_exposure());
  EXPECT_EQ(pk_.at(aapl_).position, 100 - 150);
  EXPECT_EQ(pk_.at(msft_).position, 100);
}

// --- output ---------------------------------------------------------------------------

// must match mock_exchange's print_records byte for byte: run_local.sh diffs them
TEST_F(PositionKeeperTest, PrintMatchesMockExchangeFormat) {
  const auto id = live(aapl_, Side::Buy, 300);
  apply(gw_.state.on_executed(id, 300, kPx, 1));
  const auto s = live(msft_, Side::Sell, 50);
  apply(gw_.state.on_executed(s, 50, kPx, 2));

  std::FILE* f = std::tmpfile();
  ASSERT_NE(f, nullptr);
  pk_.print(f);
  std::rewind(f);
  std::string out;
  for (int c; (c = std::fgetc(f)) != EOF;) out += static_cast<char>(c);
  std::fclose(f);

  EXPECT_EQ(out, "  AAPL     +300\n  MSFT     -50\n");
}

} // namespace
} // namespace ttt::risk
