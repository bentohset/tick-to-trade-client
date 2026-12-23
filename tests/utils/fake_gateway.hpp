#pragma once

#include "gateway/common/order_gateway.hpp"
#include "gateway/common/order_state.hpp"
#include "gateway/common/order_types.hpp"

#include <cstddef>
#include <optional>

namespace ttt::test {

// OrderGateway with no wire: requests go straight into a real OrderState.
// Tests play the exchange by calling state.on_accepted(...) etc. and passing
// the returned ExecEvent on.
struct FakeGateway {
  explicit FakeGateway(std::size_t capacity = 64) : state(capacity) {}

  std::optional<gw::OrderId> send_new(const gw::NewOrder& n) {
    if (!up) return std::nullopt;
    const auto id = state.create(n);
    if (id) ++news;
    return id;
  }
  bool send_cancel(gw::OrderId id, gw::Qty remaining) {
    if (!up || !state.begin_cancel(id, remaining)) return false;
    ++cancels;
    return true;
  }
  bool send_replace(gw::OrderId id, gw::Qty qty, gw::Price px) {
    if (!up || !state.begin_replace(id, qty, px)) return false;
    ++replaces;
    return true;
  }
  template <class S> void poll(S&) {}
  bool connected() const { return up; }
  const gw::OrderState& orders() const { return state; }

  gw::OrderState state;
  bool up = true;
  int news = 0, cancels = 0, replaces = 0;
};

static_assert(gw::OrderGateway<FakeGateway>);

} // namespace ttt::test
