#!/usr/bin/env bash
# The disks that versions leave behind: kept-disk.sh with a `gh` of its own, and the scenario that makes and tries them,
# tools/interactive/ls-kept-disk.exp, on a stand-in for the machine. No network, no guest, no window; some seconds.
# usage: kept-disk-test.sh <new directory>
set -u
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
mkdir "${1:?usage: kept-disk-test.sh <new directory>}" || exit 2
D=$(cd "$1" && pwd -P) bad=0
say() { if [ "$1" = 0 ]; then echo "ok    $2"; else echo "FAIL  $2"; bad=1; fi; }
kept() { PATH=$D/net:$PATH "$HERE/kept-disk.sh" "$@" > "$D/said" 2>&1; }
said() { /usr/bin/grep -q -- "$1" "$D/said"; }
# A machine without room for them, or without clones, still has the holes.
same() {
    python3 -B - "$1/pool.img" "$2/pool.img" <<'EOF' && cmp -s "$1/pool.key" "$2/pool.key" && cmp -s "$1/kept" "$2/kept"
import os, sys
a, b = (os.open(p, os.O_RDONLY) for p in sys.argv[1:])
at = [0, 4096, 5 << 20, 1 << 30, (64 << 30) - 4096]
of_b = os.fstat(b)
sys.exit(not (of_b.st_size == 64 << 30 and of_b.st_blocks < 1 << 16 and all(os.pread(a, 4096, x) == os.pread(b, 4096, x) for x in at)
              and os.pread(b, 7, 5 << 20) == b"5242880" and os.pread(b, 9, 1 << 30) == bytes(9)))
EOF
}

export NET=$D/net; mkdir -p "$NET/assets" && : > "$NET/told" && cat > "$NET/gh" << 'END' && chmod 755 "$NET/gh"
#!/bin/sh
printf '%s\n' "$*" >> "$NET/told"
[ ! -e "$NET/fails" ] || exit 1
case "$1 $2" in
"release list") cat "$NET/tags" ;;
"release download") cp "$NET/assets/$7" "$9" ;;
esac
END
disk=$D/disk; mkdir "$disk" && python3 -B - "$disk/pool.img" <<'EOF' && echo 'what opens it' > "$disk/pool.key" && printf '%s\n' 'thylacine kept disk 1' 'name ada' > "$disk/kept"
import os, sys
with open(sys.argv[1], "wb") as f:
    f.truncate(64 << 30)
    for at in 0, 5 << 20, (64 << 30) - 4096:
        os.pwrite(f.fileno(), b"%d" % at * 100, at)
EOF
one=$NET/assets/disk-0.0.2.tar.xz

kept pack "$disk" "$one"; say $? "a disk becomes one file"
[ "$(stat -f %z "$one")" -lt 1000000 ]; say $? "without its 64 GB of nothing"
python3 -B -c 'import lzma, sys; sys.stdout.buffer.write(lzma.open(sys.argv[1]).read())' "$one" > "$D/tar"
[ -s "$D/tar" ] && ! LC_ALL=C /usr/bin/grep -aq "$(id -un)" "$D/tar"; say $? "which does not name whoever packed it"
kept pack "$disk" "$one"; [ $? = 1 ] && said 'is there already'; say $? "and is not made over another"
mkdir "$D/half" && ln "$disk/pool.img" "$disk/kept" "$D/half/"; kept pack "$D/half" "$D/half.tar.xz"; [ $? = 1 ] && said 'has no pool.key' && [ ! -e "$D/half.tar.xz" ]; say $? "a disk without its key is none"
ln "$disk/pool.key" "$D/half/" && rm "$D/half/kept" && echo 'something else' > "$D/half/kept"; kept pack "$D/half" "$D/half.tar.xz"; [ $? = 1 ] && said 'is not the page of such a disk'; say $? "nor is one without its page"
# What is packed is unpacked and compared: by a tool that damages it, by one that cannot look, on a volume without holes.
mkdir "$D/tools" && printf '#!/bin/sh\n/usr/bin/tar "$@" || exit 1\ncase "$1" in -xf) printf x | dd of="$4/pool.img" bs=1 seek=5242881 conv=notrunc 2> /dev/null ;; esac\n' > "$D/tools/tar" && chmod 755 "$D/tools/tar"
with() { PATH=$D/tools:$PATH bash "${2:-$HERE/kept-disk.sh}" pack "${3:-$disk}" "$D/$1.tar.xz" > "$D/said" 2>&1; }
with damaged; [ $? = 1 ] && said 'pool.img does not come out as it went in' && [ ! -e "$D/damaged.tar.xz" ]; say $? "a file that comes out otherwise is not packed"
small=$D/small; mkdir "$small" && cp "$disk/pool.key" "$disk/kept" "$small/" && python3 -B -c 'import sys; f = open(sys.argv[1], "wb"); f.truncate(6 << 20); f.seek(5 << 20); f.write(b"5242880" * 100)' "$small/pool.img"
sed 's/    try: return os.lseek(f, at, what)/    try: raise OSError(errno.EINVAL, "")/' "$HERE/kept-disk.sh" > "$D/no-holes.sh" && ! cmp -s "$HERE/kept-disk.sh" "$D/no-holes.sh"; say $? "a volume that knows no holes"
with unseen "$D/no-holes.sh" "$small"; [ $? = 1 ] && said 'pool.img does not come out as it went in'; say $? "does not hide that either"
rm "$D/tools/tar"; with seen "$D/no-holes.sh" "$small"; say $? "and one that comes out as it was is packed there"
printf '#!/bin/sh\nexit 1\n' > "$D/tools/python3" && chmod 755 "$D/tools/python3"; with blind; [ $? = 1 ] && said 'cannot be told'; say $? "a comparison that cannot be made is none"; rm -r "$D/tools"

# The page says which older disks the build was tried with, and that is held against what is out.
tried() { printf '%s\n' 'thylacine kept disk 1' 'name ada' ${1:+"tried $1"} > "$small/kept"; kept tried a/b "$small"; }
printf '%s\n' mac-0.0.10 mac-feed mac-0.0.2 > "$NET/tags"
tried '{0.0.2 0.0.10}' && said 'each version that is out: 0.0.2 0.0.10'; say $? "a disk whose build was tried with every version's"
tried 0.0.2; [ $? = 1 ] && said 'out, and not tried by the run that made .*: 0.0.10'; say $? "is another than one that was not tried with the last"
tried '{0.0.20 0.0.1 10.0.10}'; [ $? = 1 ] && said ': 0.0.2 0.0.10'; say $? "nor does a version stand for one that is spelled like it"
tried '{}'; [ $? = 1 ] && said ': 0.0.2 0.0.10'; say $? "or none for both"
tried ''; [ $? = 1 ] && said 'does not say which older disks'; say $? "nor is a page taken that does not say it"
touch "$NET/fails"; tried '{0.0.2 0.0.10}'; [ $? = 1 ] && said 'does not say what is out'; say $? "nor an answer that does not come"; rm "$NET/fails"
echo mac-feed > "$NET/tags"; tried '{}' && said 'there is none'; say $? "before the first version there is none to try"

# The scenario itself, on a stand-in for the machine: what it starts, in what order, and what it leaves.
sc=$D/sc; mkdir -p "$sc/tools/interactive" "$sc/build/fixtures" "$sc/kept" && cp "$HERE/../../tools/interactive/ls-kept-disk.exp" "$sc/tools/interactive/" && cp "$HERE/../../tools/mkcpio.py" "$sc/tools/" &&
    mkdir -p "$sc/src/bin" && : > "$sc/src/bin/x" && python3 -B "$sc/tools/mkcpio.py" "$sc/src" "$sc/build/ramfs-people.cpio" > /dev/null; say $? "an archive to add a key to"
cat > "$sc/tools/interactive/lib.exp" << 'END'
set lc_repo [file normalize [file join [file dirname [info script]] .. ..]]
set lc_power_steps {}
set env(LS_CI_STEPS) none
proc lc_fail {m} { puts "FAIL $m"; exit 1 }
proc lc_pass {m} { puts "PASS $m" }
# Whatever is done in the start that FAILS names goes wrong.
proc did {args} { if {[info exists ::env(FAILS)] && [string first $::env(FAILS) $args] >= 0} { lc_fail $::env(FAILS) } }
foreach p {lc_require_image lc_start_says lc_console_theme lc_questions_stand lc_type lc_power_button lc_in_order lc_login lc_send lc_expect lc_raw_send lc_imperium lc_console_is_light lc_run_expect lc_step} { proc $p args { did {*}$args } }
proc lc_boot {} { puts "BOOT"; exec sh -c {printf . >> "$0"} [lc_pool] }
proc lc_pool {} { return $::env(THYLACINE_POOL_IMG) }
proc lc_until_off {s p} { return "" }
proc lc_telling {a {b ""}} { return "tell $a $b" }
proc lc_told {w s} { return [dict get {layout "a layout" script "the script ran\n" restored "halcyon: pane 1: halcyon welcome (the session compositor hosts it)\nhalcyon: tagged 1 pane(s) for the session compositor\nhalcyon: restored 0 of 0 program(s)\n"} $w] }
proc lc_session {a b c} { did $c; return "Genera (Pick, Instrument, 0 inherited)" }
proc lc_found {a b c d} { return {one two three} }
proc lc_recover {a b c d} { did $d; return {four five} }
# The one place that waits for the line itself is the gallery, which gives back the theme.
proc expect {arms} { return -code return genera }
proc sleep {s} {}
proc after {ms} {}
END
echo 'the key' > "$sc/build/fixtures/system.key"
run() { rm -rf "${sc:?}/new" "${sc:?}/new.part"; : > "$sc/pool.img"; THYLACINE_POOL_IMG=$sc/pool.img LS_KEPT_DISKS=$1 LS_KEEP_DISK=$sc/new FAILS=${2:-no start} /usr/bin/expect -f "$sc/tools/interactive/ls-kept-disk.exp" > "$D/said" 2>&1; }
older() { mkdir -p "$sc/kept/$1" && echo "$1" > "$sc/kept/$1/pool.img" && echo "key $1" > "$sc/kept/$1/pool.key" && sed 's/^tried .*/tried {}/' "$sc/first" > "$sc/kept/$1/kept"; }
listed() { printf '%s\n' 'thylacine versions out 1' "$@" > "$sc/kept/out"; }
nothing_left() { [ ! -e "$sc/new" ] && [ ! -e "$sc/new.part" ]; }
run none && [ "$(sed -n 's/^tried //p' "$sc/new/kept")" = '{}' ] && [ "$(/usr/bin/grep -c BOOT "$D/said")" = 5 ] && said 'NO OLDER ONE WAS TRIED'; say $? "a build starts on its own disk first, and says when that was all"
[ "$(wc -c < "$sc/new/pool.img" | tr -d ' ')" = 2 ] && cmp -s "$sc/new/pool.key" "$sc/build/fixtures/system.key"; say $? "it leaves the disk as it was made, before the starts on it"
cp "$sc/new/kept" "$sc/first"
listed 0.0.2 0.0.10; older 0.0.2; older 0.0.10
run "$sc/kept" && [ "$(sed -n 's/^tried //p' "$sc/new/kept")" = '{0.0.2 0.0.10}' ] && [ "$(/usr/bin/grep -c BOOT "$D/said")" = 11 ]; say $? "each version's disk is started three times, and the page names them"
run "$sc/kept" "0.0.10, boot 3"; [ $? = 1 ] && said 'FAIL 0.0.10, boot 3' && nothing_left; say $? "a build that fails on an older disk leaves none for a release"
run "$sc/kept" "this-build, boot 2"; [ $? = 1 ] && said 'FAIL this-build, boot 2' && nothing_left; say $? "nor one that fails on its own"
run "$sc/nowhere"; [ $? = 1 ] && said 'says which versions are out' && ! said BOOT; say $? "without a list of what is out nothing is started"
listed 0.0.2 0.0.3 0.0.10; run "$sc/kept"; [ $? = 1 ] && said 'version 0.0.3 is out, and its disk is not in' && ! said BOOT; say $? "nor when a version's disk is not there"
listed 0.0.10; run "$sc/kept"; [ $? = 1 ] && said '0.0.2 belongs to no version that is out' && ! said BOOT; say $? "nor when one is there that nobody lists"
listed 0.0.2 0.0.10; sed -i '' 's/ layout / /' "$sc/kept/0.0.2/kept"; run "$sc/kept"; [ $? = 1 ] && said '0.0.2 has no layout, which every version' && nothing_left; say $? "a disk that lacks what each has is no older disk"
older 0.0.2; sed -i '' 's/^has {/has {new-thing /' "$sc/kept/0.0.2/kept"; run "$sc/kept"; [ $? = 1 ] && said '0.0.2 has new-thing, and nothing here asks'; say $? "nor is one passed over that has more than is asked"
mkdir "$sc/there"; THYLACINE_POOL_IMG=$sc/pool.img LS_KEPT_DISKS=none LS_KEEP_DISK=$sc/there /usr/bin/expect -f "$sc/tools/interactive/ls-kept-disk.exp" > "$D/said" 2>&1; [ $? = 1 ] && said 'which is there already' && ! said BOOT; say $? "and a disk is not left over another"

all=$D/all
printf '%s\n' mac-feed v1 > "$NET/tags"; kept fetch a/b "$all" && said '^0 version(s) out, 0 disk'; say $? "before the first version there is no disk, and that is said"
printf '%s\n' mac-0.0.2 mac-feed > "$NET/tags"; kept fetch a/b "$all" && said '^1 version(s) out, 1 disk'; say $? "the disk of a version that is out is fetched"
same "$disk" "$all/0.0.2"; say $? "as it was, and its holes are holes"
[ "$(ls "$all" | tr '\n' ' ')" = '0.0.2 out ' ] && [ "$(cat "$all/out")" = $'thylacine versions out 1\n0.0.2' ]; say $? "and beside it is the list of what is out, and nothing else"
: > "$NET/told"; kept fetch a/b "$all" && said '^1 version(s) out, 0 disk' && ! /usr/bin/grep -q download "$NET/told"; say $? "once"
printf '%s\n' mac-0.0.10 mac-0.0.2 > "$NET/tags"; kept fetch a/b "$all"; [ $? = 1 ] && said 'version 0.0.10 is out, and its disk cannot be had'; say $? "a version that has left none is an error"
[ ! -e "$all/out" ]; say $? "and then nothing says that all of them are there"
kept fetch a/b "$all" 0.0.11; [ $? = 1 ] && said 'usage: '; say $? "and nobody can ask from a later one on"
# The first that counts is a line of the script.
since() { mkdir -p "$D/since" && sed "s/^SINCE=0\$/SINCE=$1/" "$HERE/kept-disk.sh" > "$D/since/kept-disk.sh" && ! cmp -s "$HERE/kept-disk.sh" "$D/since/kept-disk.sh" && PATH=$D/net:$PATH bash "$D/since/kept-disk.sh" "${@:2}" > "$D/said" 2>&1; }
since 0.0.9 fetch a/b "$all"; [ $? = 1 ] && said 'version 0.0.10 is out'; say $? "which 0.0.10 does from 0.0.9 on"
since 0.0.11 fetch a/b "$all" && said '^0 version(s) out' && [ "$(cat "$all/out")" = 'thylacine versions out 1' ]; say $? "one from before the first that counts is not asked for"
touch "$NET/fails"; kept fetch a/b "$all"; [ $? = 1 ] && said 'does not say what is out'; say $? "an answer that does not come is no empty one"; rm "$NET/fails"
tar -cJf "$NET/assets/disk-0.0.10.tar.xz" -C "$disk" pool.key kept; kept fetch a/b "$all"; [ $? = 1 ] && said 'something else in it than such a disk' && [ ! -e "$all/0.0.10" ]; say $? "a file that is no such disk is not taken for one"
mkdir "$all/0.0.10"; kept fetch a/b "$all"; [ $? = 1 ] && said '0.0.10 has no pool.img' && [ ! -e "$all/out" ]; say $? "nor is an empty directory with a version's name"; rmdir "$all/0.0.10"
kept unpack "$one" "$all/0.0.2"; [ $? = 1 ] && said 'is there already'; say $? "nor is one put over another"
kept unpack "$one"; [ $? = 1 ] && said 'usage: '; say $? "and a call that is none says how"

[ "$bad" = 0 ] && rm -rf "${D:?}/disk" "${D:?}/half" "${D:?}/all" "${D:?}/tar" "${D:?}/small" "${D:?}/sc" "${D:?}/since"
echo "kept disks: $([ $bad = 0 ] && echo 'all right' || echo 'NOT all right')"
exit $bad
