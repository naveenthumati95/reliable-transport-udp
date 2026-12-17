#!/usr/bin/env bash
# End-to-end tests.  Usage: [ONLY=regex] tests/run.sh [path/to/reliable-binary]
# Each case runs two peers (optionally through tests/lossy_proxy.py),
# feeds files on stdin and checks that the bytes arrive intact and
# that both processes exit by themselves.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
BIN=${1:-$HERE/../build/reliable}
[ -x "$BIN" ] || { echo "$BIN not found: run 'make' first" >&2; exit 2; }
WORK=${WORK:-$(mktemp -d)}
mkdir -p "$WORK"
PASS=0
FAIL=0

mkfile() {  # mkfile name size
  head -c "$2" /dev/urandom > "$WORK/$1"
}

# macOS has no timeout(1); fall back to coreutils' gtimeout, then perl's alarm.
# An array (not a function) so that $! is the pid of the command itself.
if command -v timeout >/dev/null; then LIMIT=(timeout)
elif command -v gtimeout >/dev/null; then LIMIT=(gtimeout)
else LIMIT=(perl -e 'alarm shift; exec @ARGV or die "exec: $!"')
fi

# Four consecutive ports per case, below the Linux and macOS ephemeral ranges
NEXT_PORT=$(( 20000 + RANDOM % 10000 ))

# run_case NAME A_IN B_IN TIME_LIMIT "A/B flags" [proxy options...]
#   A_IN is sent A->B, B_IN is sent B->A.
run_case() {
  local name=$1 ain=$2 bin=$3 limit=$4 flags=$5
  shift 5
  # ONLY=regex runs just the matching cases
  [[ -n "${ONLY:-}" && ! "$name" =~ $ONLY ]] && return
  local pa pb p1 p2 proxy_pid="" ta tb
  pa=$NEXT_PORT; pb=$((pa+1)); p1=$((pa+2)); p2=$((pa+3))
  NEXT_PORT=$((NEXT_PORT+4))
  local adst=$pb bdst=$pa
  if [ $# -gt 0 ] || [ "${PROXY:-0}" = 1 ]; then
    "${LIMIT[@]}" $((limit + 10)) python3 -I "$HERE/lossy_proxy.py" "$p1" "$pa" "$p2" "$pb" "$@" \
      2> "$WORK/$name.proxy" &
    proxy_pid=$!
    adst=$p1; bdst=$p2
    sleep 0.3
  fi
  local start=$SECONDS
  # shellcheck disable=SC2086
  "${LIMIT[@]}" "$limit" "$BIN" $flags "$pa" "localhost:$adst" < <(sleep 0.5; cat "$ain") \
    > "$WORK/$name.a.out" 2> "$WORK/$name.a.err" &
  ta=$!
  # shellcheck disable=SC2086
  "${LIMIT[@]}" "$limit" "$BIN" $flags "$pb" "localhost:$bdst" < <(sleep 0.5; cat "$bin") \
    > "$WORK/$name.b.out" 2> "$WORK/$name.b.err" &
  tb=$!
  wait $ta; local ra=$?
  wait $tb; local rb=$?
  [ -n "$proxy_pid" ] && { kill "$proxy_pid"; wait "$proxy_pid" 2>/dev/null; }
  local ok=1 why=""
  [ $ra -eq 0 ] || { ok=0; why+=" A-exit=$ra"; }
  [ $rb -eq 0 ] || { ok=0; why+=" B-exit=$rb"; }
  cmp -s "$ain" "$WORK/$name.b.out" || { ok=0; why+=" A->B-mismatch"; }
  cmp -s "$bin" "$WORK/$name.a.out" || { ok=0; why+=" B->A-mismatch"; }
  if [ $ok = 1 ]; then
    PASS=$((PASS+1)); printf 'PASS %-28s %3ds %s\n' "$name" $((SECONDS-start)) \
      "$(tail -c 200 "$WORK/$name.proxy" 2>/dev/null | tr -d '\n' | sed 's/proxy stats: //')"
  else
    FAIL=$((FAIL+1)); printf 'FAIL %-28s%s\n' "$name" "$why"
  fi
}

: > "$WORK/empty"
for s in 1 499 500 501 1000 65536; do mkfile "f$s" $s; done
mkfile big 2000000
mkfile med 300000

echo "== clean network =="
run_case empty            "$WORK/empty" "$WORK/empty" 20 "-w 5"
for s in 1 499 500 501 1000 65536; do
  run_case "w1-$s"  "$WORK/f$s" "$WORK/empty" 60 "-w 1"
  run_case "w5-$s"  "$WORK/f$s" "$WORK/empty" 60 "-w 5"
done
run_case w32-big          "$WORK/big"   "$WORK/empty" 60 "-w 32"
run_case w1-med           "$WORK/med"   "$WORK/empty" 60 "-w 1"
run_case bidir-w8         "$WORK/big"   "$WORK/med"   60 "-w 8"

echo "== lossy network (proxy) =="
L="-t 200"
run_case drop20           "$WORK/med" "$WORK/f1000" 120 "-w 8 $L" --drop 0.2
run_case dup30            "$WORK/med" "$WORK/f1000" 120 "-w 8 $L" --dup 0.3
run_case reorder50        "$WORK/med" "$WORK/f1000" 120 "-w 8 $L" --reorder 0.5 --delay-ms 150
run_case bitflip20        "$WORK/med" "$WORK/f1000" 120 "-w 8 $L" --corrupt 0.2
run_case trunc-pad20      "$WORK/med" "$WORK/f1000" 120 "-w 8 $L" --trunc 0.1 --pad 0.1
run_case everything-w1    "$WORK/f65536" "$WORK/f501" 180 "-w 1 $L" \
  --drop 0.1 --dup 0.1 --reorder 0.3 --corrupt 0.1 --trunc 0.05 --pad 0.05
run_case everything-w16   "$WORK/big" "$WORK/med" 180 "-w 16 $L" \
  --drop 0.1 --dup 0.1 --reorder 0.3 --corrupt 0.1 --trunc 0.05 --pad 0.05
run_case heavy-drop40     "$WORK/f65536" "$WORK/f499" 180 "-w 4 $L" --drop 0.4

echo "== $PASS passed, $FAIL failed (logs in $WORK) =="
[ $FAIL -eq 0 ]
