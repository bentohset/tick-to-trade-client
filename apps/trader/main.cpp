#include "apps/trader/options.hpp"
#include "core/async_logger.hpp"
#include "core/cpu_affinity.hpp"
#include "engine/engine.hpp"
#include "feed/feed_handler.hpp"
#include "feed/feed_io.hpp"
#include "feed/itch/messages.hpp"
#include "gateway/ouch/ouch_gateway.hpp"
#include "net/endpoint.hpp"
#include "net/udp_socket.hpp"
#include "risk/kill_switch.hpp"
#include "risk/position_keeper.hpp"
#include "risk/pre_trade_risk.hpp"
#include "strategy/simple_mm.hpp"

#include <atomic>
#include <cinttypes>
#include <csignal>
#include <cstdio>
#include <exception>

namespace {

using namespace ttt;
using Gateway = ttt::ouch::OuchGateway;
using Engine = engine::Engine<Gateway, strategy::SimpleMM>;

// Signal handlers may only touch lock-free atomics. The main loop reads them.
std::atomic<bool> g_stop{false}; // SIGINT / SIGTERM: graceful shutdown
std::atomic<bool> g_kill{false}; // SIGUSR1: trip the kill switch
extern "C" void on_stop(int) { g_stop.store(true, std::memory_order_relaxed); }
extern "C" void on_kill(int) { g_kill.store(true, std::memory_order_relaxed); }

uint64_t now_ns() { return core::ticks_to_ns(core::read_ticks()); }

const char* reason_name(risk::KillReason r) {
  switch (r) {
    case risk::KillReason::None: return "none";
    case risk::KillReason::Manual: return "manual";
    case risk::KillReason::Signal: return "signal";
    case risk::KillReason::Shutdown: return "shutdown";
    case risk::KillReason::Loss: return "loss";
    case risk::KillReason::FeedDown: return "feed down";
    case risk::KillReason::GatewayDown: return "gateway down";
  }
  return "?";
}

// IMPORTANT: run_local.sh treats lines starting with two spaces as positions,
// so nothing in the summary may start with two spaces
void print_summary(const risk::KillSwitch& ks, const risk::RiskGate<Gateway>& risk,
                   const Gateway& gw, bool flat) {
  using risk::Reject;
  std::printf("kill reason: %s\n", reason_name(ks.reason()));
  std::printf("flat: %s\n", flat ? "yes" : "NO");
  std::printf("orders sent: %zu\n", gw.orders().size());
  std::printf("rejects: killed %" PRIu64 " position %" PRIu64 " rate %" PRIu64 " band %" PRIu64
              " gateway %" PRIu64 "\n",
              risk.rejects(Reject::Killed), risk.rejects(Reject::Position),
              risk.rejects(Reject::Rate), risk.rejects(Reject::PriceBand),
              risk.rejects(Reject::Gateway));
  std::printf("reconnects: %" PRIu64 "\n", gw.session().stats().disconnects);
  std::printf("positions:\n");
}

} // namespace

int main(int argc, char** argv) {
  const auto opts = trader::parse_args(argc, argv);
  if (!opts) {
    trader::usage(argv[0]);
    return 2;
  }
  const auto& o = *opts;

  std::signal(SIGINT, on_stop);
  std::signal(SIGTERM, on_stop);
  std::signal(SIGUSR1, on_kill); // kill -USR1 <pid>

  // logs go to stderr on their own thread; results to stdout
  core::AsyncLogger logger(stderr);
  auto& feed_log = logger.channel("feed");
  auto& gw_log = logger.channel("gaw");
  logger.start(o.cpu_logger);

  try {
    // 1. order side, built bottom-up: each piece needs the one before
    Gateway gw(o.ouch, gw_log);
    risk::PositionKeeper pk(gw.orders(), o.ouch.max_orders, o.symbols.size());
    for (const auto s : o.symbols) pk.add_symbol(itch::Symbol::from(s));
    risk::KillSwitch ks;
    risk::RiskGate<Gateway> risk(gw, pk, ks, o.limits);
    strategy::SimpleMM mm(o.mm, pk.all().size());
    Engine engine(o.engine, gw, risk, pk, ks, o.limits, mm);

    // 2. market data side. engine is the feed's sink
    feed::UdpFeedIo io{net::UdpSocket::multicast_rx(o.group, o.port, o.iface, o.rcvbuf_bytes),
                       net::UdpSocket::unicast(o.iface, 0),
                       net::Endpoint::from(o.iface, o.rerequest_port)};
    feed::FeedConfig fc;
    fc.session = o.session;
    fc.buffer_capacity = o.buffer_capacity;
    feed::FeedHandler<Engine> feed(fc, io, engine, feed_log);
    // only subscribed symbols produce BookUpdates
    for (const auto s : o.symbols) feed.subscribe(s);
    engine.set_directory(&feed.directory());

    // 3. log in before trading
    // multicast packets that arrive meanwhile wait in socket buffer
    const uint64_t login_deadline = now_ns() + 5'000'000'000;
    while (!gw.connected() && now_ns() < login_deadline && !g_stop.load()) gw.poll(engine);
    if (!gw.connected()) {
      std::fprintf(stderr, "error: could not login to %s:%u (is mock_exchange running?)\n",
                   o.ouch.soup.host, o.ouch.soup.port);
      return 1;
    }

    if (o.cpu_trader >= 0 && !core::pin_this_thread(o.cpu_trader)) {
      std::fprintf(stderr, "warning: could not pin to cpu %d\n", o.cpu_trader);
    }

    // 4. hot loop: busy-poll, nonblocking
    while (!g_stop.load(std::memory_order_relaxed)) {
      // SIGUSR1: trading stops, but we keep running so the sweep can cancel
      // everything and the process stays observable
      if (g_kill.exchange(false, std::memory_order_relaxed)) ks.trip(risk::KillReason::Signal);

      // market data -> engine.on_upodate -> strategy -> risk ->gateway send
      if (!feed.poll()) {
        // replay finished (Ended) or recovery gave up (Failed) - stop
        if (feed.health() == feed::FeedHealth::Failed) ks.trip(ttt::risk::KillReason::FeedDown);
        break;
      }
      // acks and fills -> engine.on_exec -> positions, strategy
      gw.poll(engine);
      // auto trips + cancel sweep
      engine.on_idle(now_ns(), feed.health(), gw.connected());
    }

    // 5. shutdown: stop quoting, cancel everything, wait for the acks
    // no-op if already tripped - reports first reason
    ks.trip(ttt::risk::KillReason::Shutdown);
    const uint64_t drain_deadline = now_ns() + 3'000'000'000;
    while (!engine.flat() && now_ns() < drain_deadline) {
      gw.poll(engine);
      engine.on_idle(now_ns(), feed.health(), gw.connected());
    }
    const bool flat = engine.flat();

    logger.stop(); // flush logs first
    print_summary(ks, risk, gw, flat);
    pk.print(stdout);
    return flat ? 0 : 3;
  } catch (const std::exception& e) {
    logger.stop();
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
}
