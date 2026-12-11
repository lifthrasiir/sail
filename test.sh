#!/bin/bash
# Test suite for sail (macOS and Linux). usage: test.sh SAIL_BINARY WORKDIR
set -u
S=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
W=$2
rm -rf "$W" && mkdir -p "$W" && cd "$W" || exit 2
TAIL=/usr/bin/tail
fail=0
ok() { echo "ok   $*"; }
ng() { echo "FAIL $*"; fail=1; }
case $(uname) in
Darwin) runpty() { script -q "$1" bash -c "$2" </dev/null >/dev/null 2>&1; } ;;
*)      runpty() { script -q -c "$2" "$1" </dev/null >/dev/null 2>&1; } ;;
esac

# ---- output identical to tail -------------------------------------------
mkdir in
printf '' > in/empty; printf 'a\nb\nc' > in/nonl; printf 'only\n' > in/one
printf '\n\n\n' > in/blank; seq 1 100000 > in/big; seq 1 25 > in/s25
perl -e 'print "x" x 200000, "\n", "y" x 70000, "\n" for 1..5' > in/long
printf 'a\0b\nc\0\nd\n' > in/nul; printf '\352\260\200\353\202\230\n\353\235\274\n' > in/utf
bad=0; cnt=0
for f in in/*; do
  for n in 0 1 3 10 99999 200000; do
    $TAIL -n $n $f > exp
    $S -n $n $f > got 2>err;        cmp -s exp got && [ ! -s err ] || { ng "file $f -n $n"; bad=1; }
    cat $f | $S -n $n > got 2>err;  cmp -s exp got && [ ! -s err ] || { ng "pipe $f -n $n"; bad=1; }
    cat $f | $S -n $n > got 2>&1;   cmp -s exp got || { ng "pipe $f -n $n, shared stderr"; bad=1; }
    cnt=$((cnt + 3))
  done
done
[ $bad = 0 ] && ok "$cnt comparisons with tail"

multi=("in/s25 in/one" "-q in/s25 in/one" "-v in/one" "-n 2 in/s25 in/nonl in/one" "-3 in/s25" "-n2 in/s25")
[ "$(uname)" != Darwin ] && multi+=("in/s25 -n 4 in/one")   # GNU permutes; BSD does not
for a in "${multi[@]}"; do
  $TAIL $a > exp 2>/dev/null; e=$?; $S $a > got 2>/dev/null; g=$?
  cmp -s exp got && [ $e = $g ] && ok "args: $a" || ng "args: $a (rc $e vs $g)"
done
$TAIL -n 2 in/s25 /nonexistent in/one > exp 2>/dev/null; e=$?
$S -n 2 in/s25 /nonexistent in/one > got 2>err; g=$?
cmp -s exp got && [ $e = $g ] && grep -q "cannot open '/nonexistent'" err && ok "missing file" || ng "missing file"

# ---- pass-through of unsupported options ---------------------------------
seq 1 20 > f20
for a in "-n +15 f20" "-c 7 f20" "-c +45 f20" "-r f20" "-b 1 f20" "-n -3 f20" "+18 f20"; do
  $TAIL $a 2>&1 | sed "s|$TAIL|tail|g" > exp; e=${PIPESTATUS[0]}; $S $a > got 2>&1; g=$?
  cmp -s exp got && [ $e = $g ] && ok "passthrough: $a" || ng "passthrough: $a"
done
[ "$(seq 1 20 | $TAIL -n +18)" = "$(seq 1 20 | $S -n +18)" ] && ok "passthrough via pipe" || ng "passthrough via pipe"

# ---- preview --------------------------------------------------------------
slow() { for i in 1 2 3 4 5 6; do echo "l$i"; sleep 0.2; done; }
midsize() { sleep 0.7; wc -c < "$1" | tr -d ' '; }
rm -f oe; slow | $S -n 2 > oe 2>&1 & sz=$(midsize oe); wait
[ "$sz" -gt 0 ] && [ "$(cat oe)" = "$(printf 'l5\nl6')" ] && ok "file preview, clean result" || ng "file preview (mid=$sz)"
rm -f o e; slow | $S -n 2 > o 2>e & sz=$(midsize e); wait
[ "$sz" = 0 ] && ok "no preview into separate stderr file" || ng "preview leaked into stderr file"
for v in 1 0; do
  rm -f oe; slow | SAIL_NO_PREVIEW=$v $S -n 2 > oe 2>&1 & sz=$(midsize oe); wait
  [ "$sz" = 0 ] && ok "SAIL_NO_PREVIEW=$v" || ng "SAIL_NO_PREVIEW=$v"
done
rm -f oe; slow | SAIL_NO_PREVIEW= $S -n 2 > oe 2>&1 & sz=$(midsize oe); wait
[ "$sz" -gt 0 ] && ok "empty SAIL_NO_PREVIEW keeps preview" || ng "empty SAIL_NO_PREVIEW"
rm -f p; { slow | $S -n 30 | $S -n 1; } > p 2>&1
[ "$(cat p)" = l6 ] && ok "nested sail" || ng "nested sail"
runpty pty1 "for i in 1 2 3 4; do printf 'l%s \\352\\260\\200\\tx\\033[31mred\\033[0m\\n' \$i; sleep 0.25; done | $S -n 2"
grep -q $'\e\\[1A' pty1 && grep -q $'l4 \352\260\200 xred\e\\[K' pty1 && grep -q $'l4 \352\260\200\tx\e\\[31mred' pty1 \
  && ok "tty preview (sanitized) + raw final output" || ng "tty preview"
runpty pty2 "for i in 1 2 3 4; do echo l\$i; sleep 0.25; done | $S -n 2 | cat"
grep -q $'\e' pty2 && ng "tty preview with stdout piped" || ok "no tty preview with stdout piped"
# stdin is the tty too: typed lines are echoed, so a preview would garble them
{ for i in 1 2 3 4; do echo l$i; sleep 0.25; done; printf '\004'; } | case $(uname) in
  Darwin) script -q pty3 "$S" -n 2 ;;
  *)      script -q -c "'$S' -n 2" pty3 ;;
esac >/dev/null 2>&1
grep -q $'\e' pty3 && ng "tty preview with stdin from tty" || ok "no tty preview with stdin from tty"

# ---- signals ----------------------------------------------------------------
seq 1 300000 | $TAIL -n 300000 | true; e=${PIPESTATUS[1]}
seq 1 300000 | $S -n 300000 | true; g=${PIPESTATUS[1]}
[ "$e" = "$g" ] && ok "EPIPE status $g" || ng "EPIPE status tail=$e sail=$g"
rm -f sig; (for i in $(seq 1 50); do echo s$i; sleep 0.05; done) | $S -n 2 > sig 2>&1 & pid=$!
sleep 0.6; kill -TERM $pid; wait $pid; g=$?
[ $g = 143 ] && [ "$(wc -l < sig | tr -d ' ')" = 2 ] && ok "SIGTERM emits tail ($(tr '\n' ' ' < sig))" || ng "SIGTERM (rc=$g)"
[ "$(seq 1 5 | $S -n 1000000000000000000 2>&1 | tr '\n' ' ')" = "1 2 3 4 5 " ] && ok "huge -n" || ng "huge -n"

# ---- follow -------------------------------------------------------------------
mkdir fl && cd fl
seq 1 5 > a.log
$S -F -s 0.1 -n 2 a.log c.log > out 2> err & pid=$!
sleep 0.3; echo a6 >> a.log; mv a.log a.log.1; echo late >> a.log.1; echo new > a.log
sleep 0.3; : > a.log; sleep 0.2; echo t >> a.log
sleep 0.3; echo c1 > c.log; sleep 0.3; rm c.log; sleep 0.3
kill $pid; wait $pid
exp=$'==> a.log <==\n4\n5\na6\nlate\nnew\nt\n\n==> c.log <==\nc1'
[ "$(cat out)" = "$exp" ] && ok "-F output" || { ng "-F output"; cat out; }
for m in "has been replaced" "file truncated" "has appeared" "has become inaccessible"; do
  grep -q "$m" err && ok "-F: $m" || ng "-F: $m"
done
seq 1 3 > d.log; $S -f -s 0.1 -n 1 d.log > out 2>&1 & pid=$!
sleep 0.3; mv d.log d.moved; echo d4 >> d.moved; echo other > d.log; sleep 0.3; kill $pid; wait $pid
[ "$(cat out)" = $'3\nd4' ] && ok "-f follows descriptor" || ng "-f descriptor"
out=$(seq 1 3 | $S -f -n 1 2>&1); g=$?
[ "$out" = 3 ] && [ $g = 0 ] && ok "-f on stdin pipe" || ng "-f on stdin pipe"
cd ..

echo "fail=$fail"
exit $fail
