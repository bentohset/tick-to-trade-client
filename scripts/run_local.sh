#!/usr/bin/env bash
#
# One command for the E2E demo: mock_exchange + trader + itch_replay,
# trip the kill switch, shut down, then reconcile positions.
#
# Usage: scripts/run_local.sh [ITCH_FILE]
#   env: RUN_SECS  seconds to trade before the kill switch (default 20)
#        RATE      itch_replay packets/s (default 50000; see README on why release)
#        SYMBOLS   space-separated (default "AAPL MSFT")

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

FILE="${1:-data/itch/12302019.NASDAQ_ITCH50}"
RUN_SECS="${RUN_SECS:-20}"
RATE="${RATE:-50000}"
SYMBOLS="${SYMBOLS:-AAPL MSFT}"
B=build-release
OUT="$(mktemp -d)"

[[ -f "$FILE" ]] || { echo "error: $FILE not found (see scripts/fetch_itch_sample.sh)" >&2; exit 1; }

echo "==> building release"
./build.sh --release > "$OUT/build.log" 2>&1 || { cat "$OUT/build.log"; exit 1; }

# Kill anything still running if we exit early (Ctrl-C, a failed command...)
PIDS=""
cleanup() { for p in $PIDS; do kill "$p" 2>/dev/null || true; done; }
trap cleanup EXIT

SYM_ARGS=""
for s in $SYMBOLS; do SYM_ARGS="$SYM_ARGS --symbol $s"; done

# 1. exchange first: the trader needs something to log in to
"$B/mock_exchange" --fill-every-us 5000 > "$OUT/exchange.txt" 2> "$OUT/exchange.log" &
EX=$!; PIDS="$PIDS $EX"
sleep 0.3

# 2. trader: logs in, joins the multicast group
# shellcheck disable=SC2086  # SYM_ARGS is meant to split into words
"$B/trader" $SYM_ARGS > "$OUT/trader.txt" 2> "$OUT/trader.log" &
TR=$!; PIDS="$PIDS $TR"
sleep 0.5 # must be listening before the first packet, or it starts with a gap

# 3. market data
"$B/itch_replay" "$FILE" --rate "$RATE" > /dev/null 2> "$OUT/replay.log" &
RP=$!; PIDS="$PIDS $RP"

echo "==> trading for ${RUN_SECS}s (logs in $OUT)"
sleep "$RUN_SECS"

# 4. kill switch: trader stops trading and cancels everything, but keeps running
echo "==> kill switch (SIGUSR1)"
kill -USR1 "$TR"
sleep 1

# 5. graceful stop: trader waits until flat, prints positions, exits.
#    Its exit code says whether it got flat.
kill -INT "$TR"
TR_RC=0; wait "$TR" || TR_RC=$?

# 6. only now stop the exchange: every order is finished, so its records are final
kill "$RP" 2>/dev/null || true
kill -INT "$EX"; wait "$EX" || true

echo "--- trader";   cat "$OUT/trader.txt"
echo "--- exchange"; cat "$OUT/exchange.txt"

# 7. checks
fail() { echo "FAIL: $*"; exit 1; }
[[ $TR_RC -eq 0 ]] || fail "trader exited $TR_RC (not flat?)"
# first reason wins, so SIGUSR1 must be what's reported, not the later shutdown
grep -q '^kill reason: signal$' "$OUT/trader.txt" || fail "kill switch didn't report signal"

# position lines start with two spaces in both outputs. Sort, because the
# exchange keys symbols by raw bytes. Drop "+0": the trader prints every
# configured symbol, the exchange only symbols that ever traded.
positions() { grep '^  ' "$1" | grep -v ' +0$' | sort; }
diff <(positions "$OUT/trader.txt") <(positions "$OUT/exchange.txt") \
  || fail "positions don't reconcile"
[[ -n "$(positions "$OUT/exchange.txt")" ]] || echo "warning: nothing traded"

echo "PASS: kill switch stopped trading, positions reconcile"
