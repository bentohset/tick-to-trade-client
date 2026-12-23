// The whole order path against an in-process MockExchange over loopback TCP:
//   BookUpdate -> Engine -> SimpleMM -> RiskGate -> OuchGateway -> MockExchange
//   MockExchange -> OuchGateway -> Engine -> PositionKeeper, SimpleMM
// The feed is replaced by synthetic BookUpdates pushed straight into the
// engine, so the test is deterministic and needs no ITCH file.

#include "apps/mock_exchange/exchange.hpp"
#include "core/async_logger.hpp"
#include "core/clock.hpp"
#include "engine/engine.hpp"
#include "gateway/ouch/ouch_gateway.hpp"
#include "risk/kill_switch.hpp"
#include "risk/position_keeper.hpp"
#include "risk/pre_trade_risk.hpp"
#include "strategy/simple_mm.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <memory>

namespace ttt {
namespace {

using mock_exchange::ExchangeConfig;
using mock_exchange::MockExchange;
using Gateway = ouch::OuchGateway;
using Engine = engine::Engine<Gateway, strategy::SimpleMM>;
using namespace std::chrono_literals;

constexpr uint16_t kAaplLocate = 13; // arbitrary: there's no real directory
constexpr uint16_t kMsftLocate = 14;
constexpr gw::Price kBase = 1'500'000; // $150

uint64_t now_ns() { return core::ticks_to_ns(core::read_ticks()); }

class TraderE2E : public ::testing::Test {
protected:
  // Built in start() so each test can tweak the exchange config first.
  // unique_ptrs because each piece references the one before:
  // gateway -> keeper -> risk -> strategy -> engine
  void start(uint16_t port, ExchangeConfig ex = {}) {
    ex.port = port;
    ex.fill_qty = 50;             // partial fills, so replaces top quotes back up
    ex.fill_every_ns = 2'000'000; // every 2 ms per live order
    ex_ = std::make_unique<MockExchange>(ex);

    ouch::OuchConfig oc;
    oc.soup.port = port;
    oc.soup.user = ex.user;
    oc.soup.password = ex.password;
    oc.soup.backoff_min_ns = 1'000'000; // reconnect fast in tests
    oc.soup.backoff_max_ns = 10'000'000;
    oc.max_orders = 1 << 16;
    gw_ = std::make_unique<Gateway>(oc, log_);

    pk_ = std::make_unique<risk::PositionKeeper>(gw_->orders(), oc.max_orders, 2);
    aapl_ = *pk_->add_symbol(itch::Symbol::from("AAPL"));
    msft_ = *pk_->add_symbol(itch::Symbol::from("MSFT"));

    lim_.max_orders_per_sec = 1'000; // the test loop is fast; keep it generous
    risk_ = std::make_unique<risk::RiskGate<Gateway>>(*gw_, *pk_, ks_, lim_);
    mm_ = std::make_unique<strategy::SimpleMM>(strategy::MmConfig{}, pk_->all().size());
    eng_ = std::make_unique<Engine>(engine::EngineConfig{}, *gw_, *risk_, *pk_, ks_, lim_, *mm_);
    eng_->bind(kAaplLocate, aapl_);
    eng_->bind(kMsftLocate, msft_);

    ASSERT_TRUE(run_until([&] { return gw_->connected(); }));
  }

  // one pass of trader's main loop, plus the exchange's turn
  void poll_once() {
    gw_->poll(*eng_);
    ex_->poll(now_ns());
    eng_->on_idle(now_ns(), feed::FeedHealth::Live, gw_->connected());
  }

  // a two-sided book one cent either side of mid
  void tick(uint16_t locate, gw::Price mid) {
    eng_->on_update({core::read_ticks(), ++seq_, 500, 500, mid - 100, mid + 100, locate});
  }

  // Trade for a while. The mid walks in $0.01 steps (0..5 cents above base,
  // changing every 200 passes), so the strategy keeps replacing its quotes
  void trade_for(std::chrono::milliseconds d) {
    const auto end = std::chrono::steady_clock::now() + d;
    for (uint64_t i = 0; std::chrono::steady_clock::now() < end; ++i) {
      const gw::Price step = 100 * gw::Price((i / 200) % 6);
      tick(kAaplLocate, kBase + step);
      tick(kMsftLocate, kBase * 2 - step);
      poll_once();
    }
  }

  template <class Pred> bool run_until(Pred done, std::chrono::milliseconds t = 3s) {
    const auto end = std::chrono::steady_clock::now() + t;
    while (!done()) {
      if (std::chrono::steady_clock::now() > end) return false;
      poll_once();
    }
    return true;
  }

  // what trader does on exit: trip, then wait until nothing can fill
  bool shutdown() {
    ks_.trip(risk::KillReason::Shutdown);
    return run_until([&] { return eng_->flat(); });
  }

  // the Step 7 requirement: our books agree with the exchange's
  void expect_reconciled() {
    // flat() can be true while a few messages are still on the wire: e.g. the
    // exchange's Rejected for a replace that raced a full fill. They can't
    // change a position, but let them land so the sequence check is exact.
    EXPECT_TRUE(run_until([&] { return gw_->session().next_seq() == ex_->sequenced() + 1; }));
    EXPECT_EQ(pk_->at(aapl_).position, ex_->position(itch::Symbol::from("AAPL")));
    EXPECT_EQ(pk_->at(msft_).position, ex_->position(itch::Symbol::from("MSFT")));
    EXPECT_TRUE(pk_->no_exposure());
    // we saw every sequenced message the exchange sent, no more, no less
    EXPECT_EQ(gw_->session().next_seq(), ex_->sequenced() + 1);
    // Not checked: orders().ignored() == 0. A replace can race a full fill:
    // we see Executed (order Filled, terminal), then the exchange rejects the
    // replace for the dead order, and OrderState rightly ignores that reject.
  }

  core::LogChannel log_{"test", 1024}; // no logger thread: records just drop
  risk::RiskLimits lim_;
  risk::KillSwitch ks_;
  std::unique_ptr<MockExchange> ex_;
  std::unique_ptr<Gateway> gw_;
  std::unique_ptr<risk::PositionKeeper> pk_;
  std::unique_ptr<risk::RiskGate<Gateway>> risk_;
  std::unique_ptr<strategy::SimpleMM> mm_;
  std::unique_ptr<Engine> eng_;
  uint16_t aapl_ = 0, msft_ = 0;
  uint64_t seq_ = 0;
};

TEST_F(TraderE2E, QuotesBothSidesAroundMid) {
  start(41201);
  tick(kAaplLocate, kBase);
  ASSERT_EQ(gw_->orders().size(), 2u); // one bid, one ask, sent synchronously

  const gw::Order* bid = gw_->orders().find(0);
  const gw::Order* ask = gw_->orders().find(1);
  EXPECT_EQ(bid->req.side, gw::Side::Buy);
  EXPECT_EQ(ask->req.side, gw::Side::Sell);
  EXPECT_EQ(bid->price, kBase - 200); // mid +- half_spread; flat position = no skew
  EXPECT_EQ(ask->price, kBase + 200);

  EXPECT_TRUE(run_until([&] {
    return bid->status == gw::OrderStatus::Live && ask->status == gw::OrderStatus::Live;
  }));
}

TEST_F(TraderE2E, PullsQuotesWhenBookIsOneSided) {
  start(41202);
  tick(kAaplLocate, kBase);
  ASSERT_TRUE(run_until([&] { return gw_->orders().find(1)->status == gw::OrderStatus::Live; }));

  // ask side disappears: no fair price, both quotes get cancelled
  eng_->on_update({core::read_ticks(), ++seq_, 500, 0, kBase - 100, 0, kAaplLocate});
  EXPECT_TRUE(run_until([&] { return eng_->flat(); }));
  EXPECT_FALSE(ks_.tripped()); // a pull, not a kill
}

TEST_F(TraderE2E, PositionsReconcileWithExchange) {
  start(41203);
  trade_for(300ms);
  EXPECT_GT(ex_->executions(), 0u);    // something actually traded
  EXPECT_GT(gw_->orders().size(), 2u); // fills ended orders and new ones replaced them
  ASSERT_TRUE(shutdown());
  expect_reconciled();
}

TEST_F(TraderE2E, PositionsReconcileAcrossReconnect) {
  ExchangeConfig ex;
  ex.kill_after = 40; // drop the link mid-session, once
  start(41204, ex);
  trade_for(300ms);
  ASSERT_TRUE(shutdown());
  EXPECT_EQ(gw_->session().stats().disconnects, 1u);
  expect_reconciled();
}

TEST_F(TraderE2E, KillSwitchStopsTrading) {
  start(41205);
  trade_for(100ms);

  ks_.trip(risk::KillReason::Manual);
  const auto sent = gw_->orders().size();

  // the market keeps moving and the strategy keeps trying...
  trade_for(100ms);
  // ...but nothing new reaches the exchange
  EXPECT_EQ(gw_->orders().size(), sent);
  EXPECT_GT(risk_->rejects(risk::Reject::Killed), 0u);

  // everything resting gets cancelled, then fills stop for good
  ASSERT_TRUE(run_until([&] { return eng_->flat(); }));
  const auto execs = ex_->executions();
  trade_for(50ms);
  EXPECT_EQ(ex_->executions(), execs);

  EXPECT_EQ(ks_.reason(), risk::KillReason::Manual); // later trips don't overwrite
  expect_reconciled();
}

} // namespace
} // namespace ttt
