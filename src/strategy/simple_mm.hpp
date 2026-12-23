#pragma once

#include "feed/book_update.hpp"
#include "gateway/common/order_state.hpp"
#include "gateway/common/order_types.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace ttt::strategy {

struct MmConfig {
  gw::Qty size = 100;                // shares per quote
  gw::Price half_spread = 200;       // quote $0.02 either side of the center
  gw::Price requote_threshold = 100; // only move a quote if its $0.01+ off target
  gw::Price skew_per_100 = 100;      // shift both quotes $0.01 per 100 shares held
  gw::Price tick = 100;              // quotes land on whole cents
};

// Toy market maker: keeps one bid and one ask resting around the mid
// Inventory skew: when long, both quotes shift down (sell more readily, buy less readily);
// when short, both shift up. That pushes the position back toward zero. The RiskGate position
// limit is the hard stop if it doesnt.
class SimpleMM {
public:
  SimpleMM(const MmConfig& cfg, std::size_t n_slots) : cfg_(cfg), q_(n_slots) {}

  template <class Ctx>
  void on_book_update(const feed::BookUpdate& u, uint16_t slot, Ctx& ctx, uint64_t now_ns) {
    Quotes& q = q_[slot];

    // one side empty or book is crossed - theres no fair price to quote,
    // so step back until its sane again
    if (!u.bid_qty || !u.ask_qty || u.bid_px >= u.ask_px) {
      pull(q, ctx);
      return;
    }

    // int64 so skew can go negative without wrapping
    const int64_t mid = (uint64_t(u.bid_px) + int64_t(u.ask_px)) / 2;

    // eg. long 300, skew_per_100 = $0.01 -> center moves down $0.03.
    // integer division truncates toward zero, so under 100 shares = no skew
    const int64_t pos = ctx.positions().at(slot).position;
    const int64_t center = mid - pos / 100 * int64_t(cfg_.skew_per_100);

    // round away from center so spread never gets narrower than asked
    const gw::Price bid = round_down(center - cfg_.half_spread);
    const gw::Price ask = round_up(center + cfg_.half_spread);

    // risk uses the real mid (not skewed center) as its price-band reference
    requote(q.bid, slot, gw::Side::Buy, bid, gw::Price(mid), ctx, now_ns);
    requote(q.ask, slot, gw::Side::Sell, ask, gw::Price(mid), ctx, now_ns);
  }

  template <class Ctx> void on_exec(const gw::ExecEvent& e, uint16_t slot, Ctx&) {
    // only care when an order is finished (filled, cancelled, rejected)
    // Forget it and the next book update places a fresh quote
    // Partial fills leave it Live: requote() tops it back up to full size.
    if (!gw::is_terminal(e.status)) return;
    Quotes& q = q_[slot];
    if (q.bid == e.id) q.bid.reset();
    if (q.ask == e.id) q.ask.reset();
  }

private:
  // nullopt = no order on this side
  struct Quotes {
    std::optional<gw::OrderId> bid, ask;
  };

  // make one side of the book look like (px, cfg_.size)
  template <class Ctx>
  void requote(std::optional<gw::OrderId>& q, uint16_t slot, gw::Side side, gw::Price px,
               gw::Price mid, Ctx& ctx, uint64_t now_ns) {
    // no order - place one. if risk rejets it, we just stay empty and try again on
    // the next update
    if (!q) {
      if (const auto id = ctx.new_order(slot, side, px, cfg_.size, gw::Tif::Day, mid, now_ns)) {
        q = *id;
      }
      return;
    }

    // an order exists. if a request is already in flight (Pending), wait for exchange to answer;
    // stacking requests on one order can confuse state machine
    const gw::Order* o = ctx.orders().find(*q);
    if (o->status != gw::OrderStatus::Live) return;

    // o->price is the price the exchange confirmed (updated on Replaced),
    // so a rejected replace cant leave us believing the wrong price
    const gw::Price drift = px > o->price ? px - o->price : o->price - px;
    if (drift < cfg_.requote_threshold && o->open_qty == cfg_.size) return;

    // move the price and refill to full size in one message. ignore the result: if
    // risk says no, the old quote stays and we retry the next update.
    (void)ctx.replace(*q, cfg_.size, px, mid, now_ns);
  }

  // Cancel both sides. Ids are cleared only when the Canceled ack arrives (on_exec),
  // so we never place a new quote while the old one may still fill
  template <class Ctx> void pull(Quotes& q, Ctx& ctx) {
    if (q.bid) ctx.cancel(*q.bid);
    if (q.ask) ctx.cancel(*q.ask);
  }

  gw::Price round_down(int64_t p) const { return gw::Price(p / cfg_.tick * cfg_.tick); }
  gw::Price round_up(int64_t p) const {
    return gw::Price((p + cfg_.tick - 1) / cfg_.tick * cfg_.tick);
  }

  MmConfig cfg_;
  std::vector<Quotes> q_;
};

} // namespace ttt::strategy
