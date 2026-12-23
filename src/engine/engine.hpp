#pragma once

#include "core/clock.hpp"
#include "feed/book_update.hpp"
#include "feed/feed_handler.hpp"
#include "feed/itch/symbol_directory.hpp"
#include "gateway/common/order_gateway.hpp"
#include "gateway/common/order_types.hpp"
#include "risk/kill_switch.hpp"
#include "risk/position_keeper.hpp"
#include "risk/pre_trade_risk.hpp"
#include "strategy/strategy.hpp"
#include <cstdint>
#include <vector>
namespace ttt::engine {

struct EngineConfig {
  // gateway disconnected this long -> trip kill switch
  uint64_t gw_down_limit_ns = 5'000'000'000;
};

// The sink for both halves of the system:
//  FeedHandler -> on_update(BookUpdate) -> strategy -> RiskGate -> gateway
//  gateway -> on_exec(ExecEvent) -> PositionKeeper, then strategy
//  and on_idle() runs the safety checks and the kill-switch cancel sweep
// Runs on a single thread, no locks needed.
template <gw::OrderGateway G, strategy::Strategy<risk::RiskGate<G>> S> class Engine {
public:
  Engine(const EngineConfig& cfg, G& gw, risk::RiskGate<G>& risk, risk::PositionKeeper& pk,
         risk::KillSwitch& ks, const risk::RiskLimits& lim, S& strat)
      : cfg_(cfg),
        gw_(gw),
        risk_(risk),
        pk_(pk),
        ks_(ks),
        lim_(lim),
        strat_(strat),
        slot_of_locate_(65536, kUnresolved),
        mid_(pk.all().size(), 0) {}

  // trader app: look locates up in the feed dir on first sight
  void set_directory(const itch::SymbolDirectory* dir) { dir_ = dir; }
  // test
  void bind(uint16_t locate, uint16_t slot) { slot_of_locate_[locate] = slot; }

  // FeedHandler sink
  void on_update(const feed::BookUpdate& u) {
    const uint16_t slot = resolve(u.locate);
    if (slot == kNotOurs) return;

    // remember the last sane mid per symbol, used to mark pnl in on_idle
    if (u.bid_qty && u.ask_qty && u.bid_px < u.ask_px) {
      mid_[slot] = gw::Price((uint64_t(u.bid_px) + u.ask_px) / 2);
    }
    // packet arrival time is "now" for the rate limiter
    strat_.on_book_update(u, slot, risk_, core::ticks_to_ns(u.rx_tsc));
  }

  // Gateway sink
  void on_exec(const gw::ExecEvent& e) {
    // positions first, so strategy can see post-fill position
    pk_.on_exec(e);
    strat_.on_exec(e, pk_.slot_of_order(e.id), risk_);
  }

  // called once per main-loop pass
  void on_idle(uint64_t now_ns, feed::FeedHealth feed_health, bool gw_up) {
    // 1. automatic trips. KillSwitch keeps the first reason, so calling
    // trip() again every pass is harmless
    if (feed_health == feed::FeedHealth::Failed) ks_.trip(risk::KillReason::FeedDown);

    // only start gateway-down clock once we have connected at least once
    // main() handles "never managed to log in"
    if (gw_up) {
      last_gw_up_ns_ = now_ns;
    } else if (last_gw_up_ns_ && now_ns - last_gw_up_ns_ > cfg_.gw_down_limit_ns) {
      ks_.trip(risk::KillReason::GatewayDown);
    }

    // mark-to-market loss per symbol (skip symbols with no price yet)
    for (uint16_t s = 0; s < mid_.size(); ++s) {
      if (mid_[s] && pk_.at(s).pnl(mid_[s]) < -lim_.max_loss) ks_.trip(risk::KillReason::Loss);
    }

    // 2. once tripped - cancel everything thats resting
    if (ks_.tripped()) sweep();
  }

  // every order we ever sent is finished - nothing can fill anymore
  // main() should wait for this before positions are output
  bool flat() const {
    const auto& os = gw_.orders();
    for (gw::OrderId id = 0; id < os.size(); ++id) {
      if (!gw::is_terminal(os.find(id)->status)) return false;
    }
    return true;
  }

private:
  static constexpr uint16_t kUnresolved = 0xFFFF; // havent looked yet
  static constexpr uint16_t kNotOurs = 0xFFFE;    // looked but not a symbol we trade

  uint16_t resolve(uint16_t locate) {
    uint16_t& s = slot_of_locate_[locate];
    if (s != kUnresolved) return s; // fast path after the first update
    if (!dir_) return kNotOurs;
    const itch::StockInfo* info = dir_->find(locate);
    if (!info) return kNotOurs;
    const auto slot = pk_.slot_of(info->symbol);
    s = slot ? *slot : kNotOurs;
    return s;
  }

  // Cancel every Live order. Runs every pass while tripped:
  //  - an order already PendingCancel is skipped
  //  - PendingNew/PendingReplace cant be cancelled yet; once the exchange answers
  //    they becaome Live and the next pass catches
  //  - while disconnected the cancel fails and is simply retried
  void sweep() {
    const auto& os = gw_.orders();
    while (sweep_from_ < os.size() && gw::is_terminal(os.find(sweep_from_)->status)) {
      ++sweep_from_;
    }
    for (gw::OrderId id = sweep_from_; id < os.size(); ++id) {
      if (os.find(id)->status == gw::OrderStatus::Live) risk_.cancel(id);
    }
  }

  EngineConfig cfg_;
  G& gw_;
  risk::RiskGate<G>& risk_;
  risk::PositionKeeper& pk_;
  risk::KillSwitch& ks_;
  const risk::RiskLimits& lim_;
  S& strat_;

  const itch::SymbolDirectory* dir_ = nullptr;
  std::vector<uint16_t> slot_of_locate_; // index = ITCH locate (16-bit)
  std::vector<gw::Price> mid_;           // index = slot; 0 = no price yet
  uint64_t last_gw_up_ns_ = 0;
  gw::OrderId sweep_from_ = 0;
};

} // namespace ttt::engine
