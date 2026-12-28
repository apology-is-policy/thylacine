# The clean model of I-34 and its four faulty ones: each has to break the statement that its header names, first.
cd specs; bad=0
say() { echo "$1"; [ "${1%% *}" = ok ] || bad=1; }
run() {
  mkdir -p "$KEEP/$1.d"; sed "s/^INVARIANT Safety/INVARIANTS TypeOk HandlesWithinAllowance AllowanceWithinConferred ConferredWithinNode RevokedFullyCleared/" "$1.cfg" > "parts_$1.cfg"
  grep -q "^INVARIANTS TypeOk" "parts_$1.cfg" || say "FAIL $1: its statements are not listed"
  java -XX:+UseParallelGC -cp "$TLA_JAR" tlc2.TLC -workers auto -deadlock -metadir "$KEEP/$1.d" -config "parts_$1.cfg" allowance.tla > "$KEEP/$1.log" 2>&1
  echo "rc=$?" >> "$KEEP/$1.log"
}
run allowance
if grep -q "No error has been found" "$KEEP/allowance.log" && grep -q "^rc=0" "$KEEP/allowance.log"; then
  say "ok allowance: $(grep -a 'distinct states found' "$KEEP/allowance.log" | tail -n 1)"
else say "FAIL allowance"; fi
for x in confer_widen:ConferredWithinNode revoke_leak:RevokedFullyCleared,HandlesWithinAllowance revoke_race:HandlesWithinAllowance self_widen:AllowanceWithinConferred; do
  f=allowance_buggy_${x%%:*}; run "$f"
  hit=$(grep -ao 'Invariant [A-Za-z]* is violated' "$KEEP/$f.log" | head -n 1); hit=${hit#Invariant }; hit=${hit% is violated}
  case ",${x#*:}," in *",$hit,"*) [ -n "$hit" ] && say "ok $f: $hit is violated, $(grep -ac '^State [0-9]*:' "$KEEP/$f.log") states";; *) say "FAIL $f: '$hit'";; esac
done
grep -n "^Safety" -A8 allowance.tla
exit $bad
