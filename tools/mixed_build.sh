#!/bin/bash
# Runs another version of this tree against this one, as two players with different builds would:
#   tools/mixed_build.sh [REVISION]      (default: origin/main)
# Its bot joins our server and ours joins its server. If the two say different protocols, each must
# be told so and stay out. If they say the same, both must get in, hear a shower of events sent in
# one tick, and have had the same wire print then as now (kWirePrints in tests/tests.cpp).
# Needs build-mixed/ (made here) and two free UDP ports. Leaves nothing running.
set -eu
cd "$(dirname "$0")/.."
REV=$(git rev-parse --verify "${1:-origin/main}^{commit}")
OUT=build-mixed; OLD=$OUT/$REV
proto() { sed -n 's/^constexpr uint8_t kProtocol = \([0-9]*\);.*/\1/p' "$1"; }
fail() { echo "FAILED: $*"; exit 1; }
if [ ! -x "$OLD/build/mp-bot" ]; then
    rm -rf "$OLD"; mkdir -p "$OLD/src"
    git archive "$REV" | tar -x -C "$OLD/src"
    cmake -S "$OLD/src" -B "$OLD/build" >/dev/null
    cmake --build "$OLD/build" -j "${JOBS:-8}" --target mp-server mp-bot >"$OLD/build.log" 2>&1 || fail "$REV does not build: $OLD/build.log"
fi
cmake -S . -B $OUT/here >/dev/null
cmake --build $OUT/here -j "${JOBS:-8}" --target mp-server mp-bot >$OUT/here.log 2>&1 || fail "this tree does not build: $OUT/here.log"
was=$(proto "$OLD/src/engine/messages.hpp"); now=$(proto engine/messages.hpp)
echo "${REV:0:10} speaks protocol $was, this tree $now"
# A number that has been given away keeps its print for ever.
prints() { sed -n 's/^ *{\([0-9]*\), \(0x[0-9a-f]*\)ull},$/\1 \2/p' "$1"; }
while read -r n print; do
    [ -z "$n" ] || prints tests/tests.cpp | grep -qx "$n $print" || fail "protocol $n was shipped with wire print $print, and that line is changed or gone: take a new number"
done <<<"$(prints "$OLD/src/tests/tests.cpp")"
cat >$OUT/shower.lua <<'E2'
on("second", function() for _, p in ipairs(players()) do for i = 1, 12 do tell(p.id, "line " .. i) end end end)
E2
PIDS=(); trap 'kill "${PIDS[@]}" 2>/dev/null || true' EXIT
try() { # server's build, bot's build, port, what to call it
    local log=$OUT/$4
    "$1/mp-server" --bind 127.0.0.1 --port "$3" --script $OUT/shower.lua >"$log.server.log" 2>&1 & local srv=$!; PIDS+=($srv)
    timeout 1 tail -f /dev/null || true
    kill -0 $srv 2>/dev/null || { cat "$log.server.log"; fail "$4: the server did not start"; }
    timeout 5 "$2/mp-bot" --server "127.0.0.1:$3" --name mixed >"$log.bot.log" 2>&1 || true
    kill $srv; wait $srv 2>/dev/null || true
    if [ "$was" != "$now" ]; then
        grep -q "^the server speaks protocol" "$log.bot.log" || fail "$4: the bot was not told that its version is another ($log.bot.log)"
        ! grep -q "^connected" "$log.bot.log" || fail "$4: the bot got in ($log.bot.log)"
    else
        grep -q "^connected" "$log.bot.log" || fail "$4: the bot did not get in ($log.bot.log)"
        grep -q "^server: line 12$" "$log.bot.log" || fail "$4: events sent together did not all arrive ($log.bot.log)"
    fi
    echo "ok: $4: $(grep -m1 -E '^(the server speaks|connected)' "$log.bot.log")"
}
PORT=${PORT:-30981}
try $OUT/here "$OLD/build" "$PORT" "their bot, our server"
try "$OLD/build" $OUT/here $((PORT + 1)) "our bot, their server"
