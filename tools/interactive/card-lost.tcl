# tools/interactive/card-lost.tcl -- what the scenarios about the strip that says
# both disks are gone share (ls-gfx-card-lost.exp, ls-gfx-console-card-lost.exp,
# ls-graphical-sak-card-lost.exp; docs/BOARD-CARD-LOSS.md).
#
# Not a scenario: tools/test-interactive.sh runs every *.exp in this directory, and
# this is not one. tools/check-expect-forms.py reads it with them. Sourced after
# lib.exp, with these globals set by the scenario: `repo`, `qmp`, `pct` (the
# display's scale) and `loss_after` (THYLACINE_TEST_CARD_LOSS_AFTER).
#
# No disk is lost here. This machine has no card, so nobody gives Lictor the
# reader of the notice. A test build that is told so on the command line makes a
# pipe for itself and closes its writer that many seconds behind its start: the
# poll, the hang-up, the latch and all that follows are those of a real loss. It says
# so on the serial line, but not while a prompt has the trusted screen: nothing that
# Lictor says is written then, for the console is held.

set INJECTED "lictor: the card is lost (INJECTED by test-card-loss-after)"
set STRIP_UP "tapestryd: both disks are gone: the strip went up"
set TOO_EARLY "the loss came before this scenario was ready for it: THYLACINE_TEST_CARD_LOSS_AFTER is too small for this machine"
set PASSWORD "correct-horse-battery-staple-v1"

proc key {chord} {
    global repo qmp
    if {[catch {exec $repo/tools/qmp-sendtext.sh -s $qmp -k $chord} e]} { lc_fail "the key $chord: $e" }
    after 900
}
proc type {text} {
    global repo qmp
    if {[catch {exec $repo/tools/qmp-sendtext.sh -s $qmp $text} e]} { lc_fail "typing: $e" }
}
# Wait for `re`, with the loss before its time as a failure where it is one.
proc want {re what {secs 60}} {
    global timeout INJECTED TOO_EARLY
    set timeout $secs
    expect {
        -re $re {}
        -ex $INJECTED { lc_fail "$TOO_EARLY ($what)" }
        -re {lictor: seat failed: [^\r\n]*} { lc_fail "$what: $expect_out(0,string)" }
        -re {halcyond: FAIL [^\r\n]*[\r\n]} { lc_fail "$what: [string trim $expect_out(0,string)]" }
        -re {EXTINCTION:} { lc_extinction_fail $what }
        timeout { lc_fail "$what: not within $secs s" }
        eof { lc_fail "EOF: $what" }
    }
    lc_step $what
    return $expect_out(0,string)
}
# The screen, kept as build/card-lost-NAME.ppm.
proc shot {name} {
    global repo qmp
    set out $repo/build/card-lost-$name.ppm
    file delete -force $out
    if {[catch {exec $repo/tools/screendump.sh -s $qmp -P $out} e]} { lc_fail "the screen ($name): $e" }
    return $out
}
# "<strips> <stray> [<row> <off> <delta>]..." (gfx_notice.py).
proc strips {ppm} {
    global repo pct
    if {[catch {exec python3 $repo/tools/interactive/gfx_notice.py $ppm $pct} out]} { lc_fail "gfx_notice.py: $out" }
    return $out
}
proc no_strip {name} {
    global TOO_EARLY INJECTED
    set seen [strips [shot $name]]
    if {[lindex $seen 0] != 0 || [lindex $seen 1] != 0} {
        lc_within 1 {
            -ex $INJECTED { lc_fail "$TOO_EARLY ($name)" }
            timeout {}
            eof {}
        }
        lc_fail "$name: something of the strip is on the screen (strips, stray, row, off, delta: $seen)"
    }
    lc_step "$name: no strip and nothing of its colour"
}
# One strip, whole, its first row one of `rows`, and nothing of its colour elsewhere.
# `off` is how many of its pixels may be another, by one level of a colour: none in
# the normal session, whose picture this is, and the few on the trusted screen where
# two letters touch. A frame may still be on its way, so it is looked for some times.
proc strip_at {name rows off {tries 10}} {
    for {set i 0} {$i < $tries} {incr i} {
        set seen [strips [shot $name]]
        lassign $seen n stray row wrong delta
        if {$n == 1 && $stray == 0 && $row in $rows && $wrong <= $off && $delta <= ($off > 0)} {
            lc_step "$name: one whole strip from row $row down, $wrong pixels off"
            return
        }
        after 700
    }
    lc_fail "$name: not one whole strip from row [join $rows { or }] (strips, stray, row, off, delta: $seen)"
}
# To the login's end. Lictor's start is waited for first: its clock is the loss's.
proc start {} {
    global lc_boot_timeout PASSWORD started
    lc_boot
    want {lictor: broker posted[\r\n]} "Lictor starts" $lc_boot_timeout
    set started [clock seconds]
    login $lc_boot_timeout instrument
    lc_step "the session took [expr {[clock seconds] - $started}] of the $::loss_after s"
}
proc login {secs profile} {
    global PASSWORD
    want {Thylacine login: } "a login is offered" $secs
    lc_raw_send "michael\r" "login user"
    want {password: } "the password is asked for"
    lc_raw_send "$PASSWORD\r" "login password"
    set said [want {halcyond: theme [^\r\n]*; profile [a-z]+ \(|Thylacine textual shell} "Halcyon starts"]
    if {![string match "*; profile $profile (" $said]} {
        if {$profile eq "instrument"} {
            # A lever that the image lacks is a skip and no failure.
            puts "\nLS-CI SKIP: this scenario begins on an Instrument session image. Bake with:\
 THYLACINE_HALCYON_SESSION=1 THYLACINE_HALCYON_PROFILE=instrument tools/build.sh kernel --config ci (this one said: $said)"
            lc_vm_kill
            exit 77
        }
        lc_fail "the session does not have the $profile profile: $said"
    }
    want {halcyond: session up [0-9]+x[0-9]+ px} "the session is on the screen"
}
proc strip_goes_up {what} {
    want [string map {( \\( ) \\)} $::STRIP_UP] $what 30
}
proc loss {} {
    global timeout INJECTED loss_after started
    set timeout [expr {$loss_after + 60 - ([clock seconds] - $started)}]
    expect {
        -ex $INJECTED { lc_step "the loss, [expr {[clock seconds] - $started}] s behind Lictor's start" }
        -re {EXTINCTION:} { lc_extinction_fail "waiting for the loss" }
        timeout { lc_fail "no loss within $loss_after s and a minute of Lictor's start: is this a build with the test levers?" }
        eof { lc_fail "EOF waiting for the loss" }
    }
}
# How many bytes of two dumps differ from row `row` down.
proc differ_below {a b row} {
    set size [expr {$::pct == 200 ? {2560 1600} : {1280 800}}]
    if {[catch {exec python3 -I -c {
import re, sys
def rows(path, row):
    d = open(path, 'rb').read()
    m = re.match(rb'P6\s+(\d+)\s+(\d+)\s+255\s', d)
    w, h = int(m[1]), int(m[2])
    px = d[m.end():]
    assert len(px) == w * h * 3 and row < h, (w, h, len(px))
    return (w, h), px[row * w * 3:]
(of, a), (at, b) = (rows(p, int(sys.argv[3])) for p in sys.argv[1:3])
assert of == at == (int(sys.argv[4]), int(sys.argv[5])), (of, at)
print(sum(x != y for x, y in zip(a, b)))
} $a $b $row {*}$size} out]} { lc_fail "the two screens could not be compared: $out" }
    return $out
}
# The whole transcript has the loss once and the strip's line once. Each may stand
# behind a prompt.
proc told_once {transcript} {
    global INJECTED STRIP_UP
    set f [open $transcript rb]
    set said [read $f]
    close $f
    foreach {line what} [list $INJECTED "the loss" $STRIP_UP "the strip"] {
        set n [regexp -all -- "[string map {( \\( ) \\)} $line]\[\\r\\n\]" $said]
        if {$n != 1} { lc_fail "$what was told $n times" }
    }
    if {[regexp {lictor: (?:seat failed|broken card notice)[^\r\n]*} $said bad]} { lc_fail $bad }
    catch {file delete -force $transcript}
    lc_pass "the loss was told once, and the strip went up once"
}
