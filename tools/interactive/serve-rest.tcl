# tools/interactive/serve-rest.tcl -- what ls-graphical-rest.exp and
# ls-graphical-keys-deaf.exp share: a boot whose Lictor sleeps when nothing is left to
# do, and what has to wake it.
#
# Not a scenario: tools/test-interactive.sh runs every *.exp in this directory, and this
# is not one. tools/check-expect-forms.py reads it with them. Sourced after lib.exp.

set repo $lc_repo
set qmp [lc_qmp_sock]
# What Lictor has said so far: the loop at rest, input devices up, interrupts lost.
set rest 0
set up {}
set deaf {}

proc press {chord} {
    global repo qmp
    if {[catch {exec $repo/tools/qmp-sendtext.sh -s $qmp -k $chord} e]} { lc_fail $e }
}
proc type {text} {
    global repo qmp
    if {[catch {exec $repo/tools/qmp-sendtext.sh -s $qmp $text} e]} { lc_fail $e }
}
# Keep a line of Lictor's; true if it was one.
proc heard {line} {
    global rest up deaf
    if {[string match "*serve loop is at rest*" $line]} { set rest 1; return 1 }
    if {[regexp {input\[([0-9]+)\] up } $line -> n]} { lappend up $n; return 1 }
    if {[regexp {input\[([0-9]+)\] lost its interrupt} $line -> n]} { lappend deaf $n; return 1 }
    return 0
}
# Boot and log in on the serial console, keeping what Lictor says on the way.
proc boot_heard {} {
    global lc_boot_timeout
    lc_boot
    foreach {want send what} [list "Thylacine login: " "michael\r" "the login prompt" \
                                   "password: " "correct-horse-battery-staple-v1\r" "the password prompt" \
                                   "Thylacine textual shell" "" "the shell"] {
        set there 0
        while {!$there} {
            lc_within $lc_boot_timeout {
                -re {lictor: the serve loop is at rest[\r\n]|tapestryd: input\[[0-9]+\] up [^\r\n]*[\r\n]|lictor: input\[[0-9]+\] lost its interrupt[^\r\n]*[\r\n]|Thylacine login: |password: |Thylacine textual shell|EXTINCTION:} {
                    set m [string trim $expect_out(0,string) "\r\n"]
                    if {$m eq "EXTINCTION:"} { lc_extinction_fail "kernel extinction before $what" }
                    if {$m eq $want} { set there 1 } elseif {![heard $m]} { lc_fail "'$m' came before $what" }
                }
                timeout { lc_fail "$what never came" }
                eof { lc_fail "unexpected EOF before $what" }
            }
        }
        if {$send ne ""} { lc_raw_send $send $what }
    }
    lc_step "logged in"
}
# A line typed on the graphical keyboard runs. Its output cannot be what was typed.
proc typed_arrives {when} {
    type "pwd\n"
    lc_within 20 {
        -ex "/home/michael" { lc_pass "REST $when: a line typed on the keyboard ran" }
        -re {EXTINCTION:} { lc_extinction_fail "kernel extinction at the typed line ($when)" }
        timeout { lc_fail "REST RED ($when): a typed line did not run: nothing woke the loop, or its keys were kept back" }
        eof { lc_fail "unexpected EOF at the typed line ($when)" }
    }
    # The prompt the next line is typed at.
    after 700
}
# The chord opens the trusted screen, Return ends it, and the frame comes back.
proc episode {when} {
    press "ctrl+alt+f10"
    lc_within 20 {
        -re {lictor: trusted scanout active generation=[0-9]+} { lc_step "the trusted screen is up ($when)" }
        -re {lictor: (seat failed|kernel closed trusted seat)[^\r\n]*[\r\n]} { lc_fail "REST RED ($when): $expect_out(0,string)" }
        -re {EXTINCTION:} { lc_extinction_fail "kernel extinction at the chord ($when)" }
        timeout { lc_fail "REST RED ($when): the chord opened no trusted screen" }
        eof { lc_fail "unexpected EOF at the chord ($when)" }
    }
    after 1500
    press "ret"
    lc_within 20 {
        -re {lictor: episode closed: [^\r\n]*[\r\n]} { lc_pass "REST $when: the trusted screen came and went" }
        -re {lictor: (seat failed|kernel closed trusted seat)[^\r\n]*[\r\n]} { lc_fail "REST RED ($when): $expect_out(0,string)" }
        -re {EXTINCTION:} { lc_extinction_fail "kernel extinction at the return ($when)" }
        timeout { lc_fail "REST RED ($when): the episode never ended" }
        eof { lc_fail "unexpected EOF at the return ($when)" }
    }
    after 1500
}
proc rest_legs {} {
    global rest
    if {!$rest} {
        lc_within 30 {
            -ex "lictor: the serve loop is at rest" { set rest 1 }
            -re {EXTINCTION:} { lc_extinction_fail "kernel extinction before the loop rested" }
            timeout { lc_fail "REST RED: the serve loop never came to rest: some reason to wake on a clock does not end" }
            eof { lc_fail "unexpected EOF before the loop rested" }
        }
    }
    lc_pass "REST: the serve loop sleeps with a compositor connected and no clock running"
    # Long enough that only an event ends the sleep before the first key.
    after 3000
    typed_arrives "after a sleep"
    after 3000
    episode "out of a sleep"
    typed_arrives "after the trusted screen"
    after 3000
    episode "a second time"
    typed_arrives "at the end"
}
