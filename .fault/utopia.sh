#!/bin/bash
# utopia.sh <target>: libutopia's syscall half on this machine, as it is and with each of two faults (m86/r80/uthost.sh); the test has to be named.
set -u; cd usr || exit 1; E=utopia/libutopia/src/eval/env.rs; bad=0
host() { touch $E; cargo test --offline --locked --lib --no-default-features --features host-test --target "$2" -p libutopia > "../ut.$1" 2>&1; r=$?; echo "== $1 rc $r $(grep -aE '^test .*a_sessions_words|^test result|^error' "../ut.$1" | head -n 3 | tr '\n' ' ')"; [ $r = 0 ]; }
put() { python3 - "$E" "$1" "$2" <<'PY'
import sys
s = open(sys.argv[1]).read(); assert s.count(sys.argv[2]) == 1; open(sys.argv[1], "w").write(s.replace(sys.argv[2], sys.argv[3]))
PY
}
host good "$1" && grep -aqE '^test .*a_sessions_words.* ok' ../ut.good || { bad=1; tail -n 40 ../ut.good; }
put '        let _ = to.write_all(s.as_bytes());' '        if to.write_all(s.as_bytes()).is_err() { log(s); }' && ! host logs-it "$1" && grep -aqE '^test .*a_sessions_words.* FAILED' ../ut.logs-it || { echo "BAD logs-it"; bad=1; }; git checkout -q -- "$E"
put '        let _ = to.write_all(s.as_bytes());' '        let _ = to.write(s.as_bytes());' && ! host one-write "$1" && grep -aqE '^test .*a_sessions_words.* FAILED' ../ut.one-write || { echo "BAD one-write"; bad=1; }; git checkout -q -- "$E"
echo "END utopia bad=$bad"; exit $bad
