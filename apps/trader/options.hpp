#pragma once

#include "apps/common/constants.hpp"
#include "engine/engine.hpp"
#include "gateway/ouch/ouch_gateway.hpp"
#include "risk/pre_trade_risk.hpp"
#include "strategy/simple_mm.hpp"

#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string_view>
#include <system_error>
#include <vector>

namespace trader {

struct Options {
  // market data (same defaults as feed_rx / itch_replay)
  const char* group = apps::defaults::kGroup;
  uint16_t port = apps::defaults::kPort;
  const char* iface = apps::defaults::kIface;
  uint16_t rerequest_port = apps::defaults::kRerequestPort;
  ttt::mold::SessionId session = apps::defaults::kSession;
  int rcvbuf_bytes = 8 << 20;
  std::size_t buffer_capacity = 65536;

  // orders out. ouch.soup.{host,port,user,password} default to what
  // mock_exchange expects; set user/password the same way mock_exchange does
  ttt::ouch::OuchConfig ouch;

  // what to trade and how
  std::vector<std::string_view> symbols; // --symbol, repeatable, at least one
  ttt::strategy::MmConfig mm;            // --size, --half-spread
  ttt::risk::RiskLimits limits;          // --max-position, --max-loss, --max-rate
  ttt::engine::EngineConfig engine;

  int cpu_trader = -1;
  int cpu_logger = -1;
};

inline void usage(const char* prog) {
  std::fprintf(
      stderr,
      "usage: %s --symbol SYM [--symbol SYM ...]\n"
      "       [--gw-host ADDR] [--gw-port N] [--user NAME] [--password PW]\n"
      "       [--group ADDR] [--port N] [--iface ADDR] [--rerequest-port N] [--session ID]\n"
      "       [--size N] [--half-spread CENTS] [--max-position N] [--max-loss DOLLARS]\n"
      "       [--max-rate N] [--cpu-trader N] [--cpu-logger N]\n"
      "  --symbol          trade this symbol; repeat for more (at least one)\n"
      "  --gw-host         mock_exchange address (default 127.0.0.1)\n"
      "  --gw-port         mock_exchange port (default 40001)\n"
      "  --user            login username, up to 6 chars (default ttt)\n"
      "  --password        login password, up to 10 chars (default pw)\n"
      "  --group           multicast group (default 239.1.1.1)\n"
      "  --port            multicast port (default 30001)\n"
      "  --iface           local interface address (default 127.0.0.1)\n"
      "  --rerequest-port  itch_replay's re-request port (default 30002)\n"
      "  --session         10-char MoldUDP64 session id (default TTT0000001)\n"
      "  --size            shares per quote (default 100)\n"
      "  --half-spread     quote this many cents either side of mid (default 2)\n"
      "  --max-position    absolute shares per symbol, worst case (default 5000)\n"
      "  --max-loss        trip the kill switch below -$N per symbol (default 10000)\n"
      "  --max-rate        orders per second, all symbols (default 200)\n"
      "  --cpu-trader      pin the trading thread to this CPU (Linux only)\n"
      "  --cpu-logger      pin the logger thread to this CPU\n"
      "signals: SIGUSR1 trips the kill switch (cancels everything, keeps running)\n"
      "         SIGINT/SIGTERM: cancel everything, wait until flat, print positions, exit\n"
      "exit:    0 flat, 1 startup error, 2 bad arguments, 3 not flat at exit\n",
      prog);
}

// Credentials default to what mock_exchange expects. SoupConfig's own defaults
// are all zero bytes, which the exchange would reject.
inline ttt::ouch::OuchConfig default_ouch() {
  ttt::ouch::OuchConfig c;
  c.soup.port = apps::defaults::kGatewayPort;
  c.soup.user = {'t', 't', 't', ' ', ' ', ' '};
  c.soup.password = {'p', 'w', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '};
  return c;
}

inline std::optional<Options> parse_args(int argc, char** argv) {
  Options o;
  o.ouch = default_ouch();

  // whole string must be a number: "12x" is an error, not 12
  const auto parse_u64 = [](std::string_view v, uint64_t& out) {
    const auto [end, ec] = std::from_chars(v.data(), v.data() + v.size(), out);
    return ec == std::errc{} && end == v.data() + v.size();
  };
  const auto parse_port = [&](std::string_view v, uint16_t& out) {
    uint64_t n;
    if (!parse_u64(v, n) || n == 0 || n > UINT16_MAX) return false;
    out = static_cast<uint16_t>(n);
    return true;
  };
  const auto parse_cpu = [&](std::string_view v, int& out) {
    uint64_t n;
    if (!parse_u64(v, n) || n > 4096) return false;
    out = static_cast<int>(n);
    return true;
  };
  // space-padded fixed-width field (credentials, session id).
  // Too long is an error: truncating a password would just fail login later
  // with a much less obvious message.
  const auto pad = [](std::string_view v, auto& field) {
    if (v.size() > field.size()) return false;
    field.fill(' ');
    std::memcpy(field.data(), v.data(), v.size());
    return true;
  };

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    const bool has_value = i + 1 < argc;
    uint64_t v;

    // ---- what to trade ----
    if (arg == "--symbol" && has_value) {
      const std::string_view s = argv[++i];
      // ITCH symbols are 8 chars max; itch::Symbol::from would silently truncate
      if (s.empty() || s.size() > 8) return std::nullopt;
      o.symbols.push_back(s); // points into argv, which lives for the whole program

      // ---- gateway ----
    } else if (arg == "--gw-host" && has_value) {
      o.ouch.soup.host = argv[++i];
    } else if (arg == "--gw-port" && has_value) {
      if (!parse_port(argv[++i], o.ouch.soup.port)) return std::nullopt;
    } else if (arg == "--user" && has_value) {
      if (!pad(argv[++i], o.ouch.soup.user)) return std::nullopt;
    } else if (arg == "--password" && has_value) {
      if (!pad(argv[++i], o.ouch.soup.password)) return std::nullopt;

      // ---- feed ----
    } else if (arg == "--group" && has_value) {
      o.group = argv[++i];
    } else if (arg == "--port" && has_value) {
      if (!parse_port(argv[++i], o.port)) return std::nullopt;
    } else if (arg == "--iface" && has_value) {
      o.iface = argv[++i];
    } else if (arg == "--rerequest-port" && has_value) {
      if (!parse_port(argv[++i], o.rerequest_port)) return std::nullopt;
    } else if (arg == "--session" && has_value) {
      if (!pad(argv[++i], o.session)) return std::nullopt;

      // ---- strategy ----
    } else if (arg == "--size" && has_value) {
      if (!parse_u64(argv[++i], v) || v == 0 || v > UINT32_MAX) return std::nullopt;
      o.mm.size = static_cast<ttt::gw::Qty>(v);
    } else if (arg == "--half-spread" && has_value) {
      // cents on the command line, Price(4) inside: 1 cent = 100
      if (!parse_u64(argv[++i], v) || v == 0 || v > 100'000) return std::nullopt;
      o.mm.half_spread = static_cast<ttt::gw::Price>(v * 100);

      // ---- risk ----
    } else if (arg == "--max-position" && has_value) {
      if (!parse_u64(argv[++i], v) || v == 0) return std::nullopt;
      o.limits.max_position = static_cast<decltype(o.limits.max_position)>(v);
    } else if (arg == "--max-loss" && has_value) {
      // dollars on the command line, Price(4) inside: $1 = 10'000
      if (!parse_u64(argv[++i], v) || v == 0 || v > 1'000'000'000) return std::nullopt;
      o.limits.max_loss = static_cast<decltype(o.limits.max_loss)>(v * 10'000);
    } else if (arg == "--max-rate" && has_value) {
      // 0 would make cost_ns = kSecond / 0 in the token bucket
      if (!parse_u64(argv[++i], v) || v == 0 || v > 1'000'000'000) return std::nullopt;
      o.limits.max_orders_per_sec = static_cast<decltype(o.limits.max_orders_per_sec)>(v);

      // ---- threads ----
    } else if (arg == "--cpu-trader" && has_value) {
      if (!parse_cpu(argv[++i], o.cpu_trader)) return std::nullopt;
    } else if (arg == "--cpu-logger" && has_value) {
      if (!parse_cpu(argv[++i], o.cpu_logger)) return std::nullopt;

    } else {
      // unknown flag, or a flag missing its value
      return std::nullopt;
    }
  }

  // ---- checks that need the whole command line ----
  if (o.symbols.empty()) {
    std::fprintf(stderr, "error: need at least one --symbol\n");
    return std::nullopt;
  }
  // a duplicate would get two keeper slots, but the engine maps the locate to
  // only one of them, so the other would never quote or reconcile
  for (std::size_t a = 0; a < o.symbols.size(); ++a) {
    for (std::size_t b = a + 1; b < o.symbols.size(); ++b) {
      if (o.symbols[a] == o.symbols[b]) {
        std::fprintf(stderr, "error: --symbol %.*s given twice\n",
                     static_cast<int>(o.symbols[a].size()), o.symbols[a].data());
        return std::nullopt;
      }
    }
  }
  // a single quote bigger than the per-order limit would be rejected every time
  if (o.mm.size > o.limits.max_order_qty) {
    std::fprintf(stderr, "error: --size %u exceeds max order qty %u\n", o.mm.size,
                 static_cast<unsigned>(o.limits.max_order_qty));
    return std::nullopt;
  }
  return o;
}

} // namespace trader
