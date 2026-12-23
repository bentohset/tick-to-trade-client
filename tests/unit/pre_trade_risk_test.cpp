#include "risk/pre_trade_risk.hpp"

#include "utils/fake_gateway.hpp"

#include <gtest/gtest.h>

namespace ttt::risk {
namespace {

using gw::Side;
using gw::Tif;

constexpr gw::Price kMid = 1'500'000;    // $150.0000
constexpr uint64_t kT0 = 10'000'000'000; // 10 s: the rate bucket starts full
constexpr uint64_t kMs = 1'000'000;

// loose limits; each test tightens the one it is about
RiskLimits limits() {
  RiskLimits l;
  l.max_order_qty = 1'000;
  l.max_notional = 10'000'000'000; // $1M
  l.max_position = 1'000;
  l.band_bps = 50;          // ±$0.75 around $150
  l.max_orders_per_sec = 0; // unlimited
  return l;
}

class RiskGateTest : public ::testing::Test {
protected:
  explicit RiskGateTest(RiskLimits l = limits()) : pk_(gw_.state, 64, 4), risk_(gw_, pk_, ks_, l) {
    slot_ = *pk_.add_symbol(itch::Symbol::from("AAPL"));
  }

  auto buy(gw::Qty qty, gw::Price px = kMid, uint64_t now = kT0) {
    return risk_.new_order(slot_, Side::Buy, px, qty, Tif::Day, kMid, now);
  }
  auto sell(gw::Qty qty, gw::Price px = kMid, uint64_t now = kT0) {
    return risk_.new_order(slot_, Side::Sell, px, qty, Tif::Day, kMid, now);
  }

  // play the exchange: accept the order live, feed the event to the keeper
  gw::OrderId accept(gw::OrderId id) {
    const auto ev = gw_.state.on_accepted(id, true, gw_.state.find(id)->open_qty, 1);
    EXPECT_TRUE(ev);
    if (ev) pk_.on_exec(*ev);
    return id;
  }
  gw::OrderId live_buy(gw::Qty qty) { return accept(*buy(qty)); }
  void fill(gw::OrderId id, gw::Qty qty) {
    const auto ev = gw_.state.on_executed(id, qty, kMid, 1);
    ASSERT_TRUE(ev);
    pk_.on_exec(*ev);
  }

  const SymbolPos& pos() const { return pk_.at(slot_); }

  test::FakeGateway gw_;
  PositionKeeper pk_;
  KillSwitch ks_;
  RiskGate<test::FakeGateway> risk_;
  uint16_t slot_ = 0;
};

// --- new orders -----------------------------------------------------------------------

TEST_F(RiskGateTest, PassingOrderIsSentAndCounted) {
  const auto id = buy(300);
  ASSERT_TRUE(id);
  EXPECT_EQ(gw_.news, 1);
  EXPECT_EQ(gw_.state.find(*id)->req.symbol.view(), "AAPL");
  EXPECT_EQ(pos().open_buy, 300);
  EXPECT_EQ(pk_.slot_of_order(*id), slot_);
}

TEST_F(RiskGateTest, QtyLimits) {
  EXPECT_EQ(buy(0).error(), Reject::Qty);
  EXPECT_EQ(buy(1'001).error(), Reject::Qty);
  EXPECT_TRUE(buy(1'000));
  EXPECT_EQ(risk_.rejects(Reject::Qty), 2u);
  EXPECT_EQ(gw_.news, 1);
}

TEST_F(RiskGateTest, NoReferencePriceRejects) {
  const auto r = risk_.new_order(slot_, Side::Buy, kMid, 100, Tif::Day, /*ref_mid=*/0, kT0);
  EXPECT_EQ(r.error(), Reject::NoRef);
}

TEST_F(RiskGateTest, PriceBandIsInclusive) {
  // 50 bps of $150 = $0.75 = 7500
  EXPECT_TRUE(buy(10, kMid + 7'500));
  EXPECT_TRUE(sell(10, kMid - 7'500));
  EXPECT_EQ(buy(10, kMid + 7'600).error(), Reject::PriceBand);
  EXPECT_EQ(sell(10, kMid - 7'600).error(), Reject::PriceBand);
}

TEST_F(RiskGateTest, PositionCountsWorkingOrdersOnTheSameSide) {
  live_buy(600);
  EXPECT_EQ(buy(500).error(), Reject::Position); // 600 + 500 > 1000
  EXPECT_TRUE(buy(400));                         // exactly 1000
  EXPECT_EQ(buy(1).error(), Reject::Position);
  EXPECT_TRUE(sell(1'000)); // the other side has its own budget
}

TEST_F(RiskGateTest, PositionCountsFills) {
  const auto id = live_buy(800);
  fill(id, 800);
  EXPECT_EQ(pos().position, 800);
  EXPECT_EQ(buy(300).error(), Reject::Position); // 800 held + 300
  EXPECT_TRUE(buy(200));

  // selling reduces a long, so it may go well past max_position in size
  EXPECT_TRUE(sell(1'000));
}

TEST_F(RiskGateTest, ShortPositionIsLimitedToo) {
  const auto id = accept(*sell(700));
  const auto ev = gw_.state.on_executed(id, 700, kMid, 1);
  pk_.on_exec(*ev);
  EXPECT_EQ(pos().position, -700);
  EXPECT_EQ(sell(301).error(), Reject::Position);
  EXPECT_TRUE(sell(300));
  EXPECT_TRUE(buy(1'000)); // covering is fine
}

TEST_F(RiskGateTest, GatewayDownRejectsWithoutExposure) {
  gw_.up = false;
  EXPECT_EQ(buy(100).error(), Reject::Gateway);
  EXPECT_EQ(pos().open_buy, 0);
  EXPECT_EQ(gw_.state.size(), 0u);
}

// --- kill switch ----------------------------------------------------------------------

TEST_F(RiskGateTest, KillSwitchBlocksNewAndReplaceButNotCancel) {
  const auto id = live_buy(100);
  ks_.trip(KillReason::Manual);

  EXPECT_EQ(buy(100).error(), Reject::Killed);
  EXPECT_EQ(risk_.replace(id, 50, kMid, kMid, kT0).error(), Reject::Killed);
  EXPECT_EQ(gw_.news, 1);
  EXPECT_EQ(gw_.replaces, 0);

  EXPECT_TRUE(risk_.cancel(id));
  EXPECT_EQ(gw_.state.find(id)->status, gw::OrderStatus::PendingCancel);
  EXPECT_EQ(risk_.rejects(Reject::Killed), 2u);
}

TEST_F(RiskGateTest, KillSwitchIsCheckedFirst) {
  ks_.trip(KillReason::Loss);
  EXPECT_EQ(buy(0).error(), Reject::Killed); // would also fail Qty
}

// --- replace --------------------------------------------------------------------------

TEST_F(RiskGateTest, ReplaceNeedsALiveOrder) {
  const auto pending = *buy(100); // not accepted yet
  EXPECT_EQ(risk_.replace(pending, 50, kMid, kMid, kT0).error(), Reject::NotLive);
  EXPECT_EQ(risk_.replace(42, 50, kMid, kMid, kT0).error(), Reject::NotLive); // unknown id
  EXPECT_EQ(gw_.replaces, 0);
}

TEST_F(RiskGateTest, ReplaceUpIsCountedImmediately) {
  const auto id = live_buy(300);
  ASSERT_TRUE(risk_.replace(id, 500, kMid, kMid, kT0));
  EXPECT_EQ(gw_.replaces, 1);
  EXPECT_EQ(pos().open_buy, 500);
  EXPECT_EQ(buy(600).error(), Reject::Position); // in-flight bump counts
}

TEST_F(RiskGateTest, ReplaceUpAtLimitRejectedButDownPasses) {
  const auto a = live_buy(600);
  live_buy(400); // open_buy = 1000, at the limit

  EXPECT_EQ(risk_.replace(a, 700, kMid, kMid, kT0).error(), Reject::Position);
  EXPECT_TRUE(risk_.replace(a, 300, kMid, kMid, kT0)); // shrinking always fits
  EXPECT_EQ(pos().open_buy, 1'000);                    // counted down only once Replaced arrives
}

TEST_F(RiskGateTest, ReplaceSamePriceNewQtyAtLimitPasses) {
  const auto id = live_buy(1'000);
  EXPECT_TRUE(risk_.replace(id, 1'000, kMid + 100, kMid, kT0)); // added = 0
}

TEST_F(RiskGateTest, ReplaceChecksQtyAndBandOnNewValues) {
  const auto id = live_buy(100);
  EXPECT_EQ(risk_.replace(id, 1'001, kMid, kMid, kT0).error(), Reject::Qty);
  EXPECT_EQ(risk_.replace(id, 100, kMid + 7'600, kMid, kT0).error(), Reject::PriceBand);
  EXPECT_EQ(gw_.replaces, 0);
  EXPECT_EQ(gw_.state.find(id)->status, gw::OrderStatus::Live);
}

// --- notional and rate (limits set per test) ------------------------------------------

class RiskGateNotional : public RiskGateTest {
protected:
  static RiskLimits l() {
    auto x = limits();
    x.max_notional = 100 * kMid; // exactly 100 shares at the mid
    return x;
  }
  RiskGateNotional() : RiskGateTest(l()) {}
};

TEST_F(RiskGateNotional, NotionalIsPriceTimesQty) {
  EXPECT_TRUE(buy(100));
  EXPECT_EQ(buy(101).error(), Reject::Notional);
  EXPECT_EQ(buy(100, kMid + 100).error(), Reject::Notional);
}

class RiskGateRate : public RiskGateTest {
protected:
  static RiskLimits l() {
    auto x = limits();
    x.max_order_qty = 1;
    x.max_position = 1'000'000;
    x.max_orders_per_sec = 10; // one every 100 ms, bursts of 10
    return x;
  }
  RiskGateRate() : RiskGateTest(l()) {}
};

TEST_F(RiskGateRate, BurstUpToOneSecondOfBudget) {
  for (int i = 0; i < 10; ++i) EXPECT_TRUE(buy(1)) << i;
  EXPECT_EQ(buy(1).error(), Reject::Rate);
  EXPECT_EQ(risk_.rejects(Reject::Rate), 1u);
}

TEST_F(RiskGateRate, RefillsOverTime) {
  for (int i = 0; i < 10; ++i) ASSERT_TRUE(buy(1));
  EXPECT_EQ(buy(1, kMid, kT0 + 50 * kMs).error(), Reject::Rate);
  EXPECT_TRUE(buy(1, kMid, kT0 + 100 * kMs));
  EXPECT_EQ(buy(1, kMid, kT0 + 100 * kMs).error(), Reject::Rate);
}

TEST_F(RiskGateRate, IdleTimeDoesNotBankMoreThanOneSecond) {
  ASSERT_TRUE(buy(1));
  const uint64_t later = kT0 + 60'000 * kMs; // a minute idle
  for (int i = 0; i < 10; ++i) EXPECT_TRUE(buy(1, kMid, later)) << i;
  EXPECT_EQ(buy(1, kMid, later).error(), Reject::Rate);
}

TEST_F(RiskGateRate, FailedChecksDoNotSpendBudget) {
  for (int i = 0; i < 50; ++i) EXPECT_EQ(buy(0).error(), Reject::Qty);
  for (int i = 0; i < 10; ++i) EXPECT_TRUE(buy(1)) << i;
}

TEST_F(RiskGateRate, ReplacesShareTheBudget) {
  const auto id = accept(*buy(1));
  for (int i = 0; i < 9; ++i) ASSERT_TRUE(buy(1));
  EXPECT_EQ(risk_.replace(id, 1, kMid + 100, kMid, kT0).error(), Reject::Rate);
}

} // namespace
} // namespace ttt::risk
