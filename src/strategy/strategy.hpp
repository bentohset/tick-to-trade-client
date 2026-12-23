#pragma once

#include "feed/book_update.hpp"
#include "gateway/common/order_types.hpp"

#include <cstdint>

namespace ttt::strategy {

// What the engine needs from a strategy. Checked at compile time so the engine
// calls straight into it; no virtual dispatch
//
// Ctx is the strategy's only way to act on the world. It's risk:RiskGate new_order /
// replace / cancel go through the risk checks, and positions() / orders() give read-only
// state. The strategy never sees the gateway itself so it cant bypass risk or kill switch.
template <class S, class Ctx>
concept Strategy = requires(S s, const feed::BookUpdate& u, const gw::ExecEvent& e, uint16_t slot,
                            Ctx& ctx, uint64_t now_ns) {
  // top of book changed for the symbol in slot
  s.on_book_update(u, slot, ctx, now_ns);
  // one of our orders changed state (ack, fill, cnacel, ...). Positions
  // have already been updated by the time this is called
  s.on_exec(e, slot, ctx);
};

} // namespace ttt::strategy
