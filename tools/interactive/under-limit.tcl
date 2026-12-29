# A graphical session in a memory account of its own, which a scenario narrows while it runs:
# shared by ls-halcyon-relief and ls-halcyon-under-pressure. Needs lib.exp, `repo` and `qmp`.

# A chord, or several with nothing between them.
proc key {chord} {
    global repo qmp
    if {[catch {exec $repo/tools/qmp-sendtext.sh -s $qmp -k $chord} e]} { lc_fail $e }
}
# Text for the focused tile.
proc typed {text} {
    global repo qmp
    if {[catch {exec $repo/tools/qmp-sendtext.sh -s $qmp $text} e]} { lc_fail $e }
}
# A window of the probe's own, `open` or `closed`.
proc window {state} {
    set line [expr {$state eq "open" ? "window" : "no window"}]
    lc_raw_send "$line\r" "the probe's window: $state"
    lc_within 20 {
        -re "capacity-probe: under window: $state" {}
        -re {capacity-probe: FAIL[^\r\n]*[\r\n]} { lc_fail "window $state: [string trim $expect_out(0,string)]" }
        -re {EXTINCTION:} { lc_extinction_fail "window $state" }
        timeout { lc_fail "the probe's window was not $state" }
        eof { lc_fail "EOF at the probe's window" }
    }
}
# The limit, from now on: `n` MiB above what is taken, or `all` for none. The KiB that are taken.
# A wait drops all that stands before the line it matches. So the probe says the limit before it sets it, for what
# the session answers to it is behind that line then, and the word that it stands is looked for and left where it is.
proc room {n} {
    set taken 0
    lc_raw_send "room $n\r" "the limit: room $n"
    lc_within 20 {
        -re "capacity-probe: under room $n: (\\d+) KiB taken" { set taken $expect_out(1,string) }
        -re {capacity-probe: FAIL[^\r\n]*[\r\n]} { lc_fail "room $n: [string trim $expect_out(0,string)]" }
        -re {EXTINCTION:} { lc_extinction_fail "room $n" }
        timeout { lc_fail "room $n was not set" }
        eof { lc_fail "EOF at room $n" }
    }
    lc_within 20 {
        -notransfer -re "capacity-probe: under room $n stands" {}
        -re {capacity-probe: FAIL[^\r\n]*[\r\n]} { lc_fail "room $n: [string trim $expect_out(0,string)]" }
        -re {EXTINCTION:} { lc_extinction_fail "room $n" }
        timeout { lc_fail "room $n was not set" }
        eof { lc_fail "EOF at room $n" }
    }
    lc_step "room $n, $taken KiB taken"
    return $taken
}
# A terminal that opens: its pane.
proc terminal {what} {
    set leaf ""
    lc_within 40 {
        -re {halcyond: session tile leaf=(\d+) spawned pid=} { set leaf $expect_out(1,string) }
        -re {halcyond: session tile leaf=\d+ refused[^\r\n]*[\r\n]} { lc_fail "$what: [string trim $expect_out(0,string)]" }
        -re {capacity-probe: under ended[^\r\n]*[\r\n]} { lc_fail "$what: the session is gone, [string trim $expect_out(0,string)]" }
        -re {EXTINCTION:} { lc_extinction_fail $what }
        timeout { lc_fail "$what did not open" }
        eof { lc_fail "EOF: $what" }
    }
    return $leaf
}
# What a tile that was refused left when it had its pixels, the tables that map them taken: two and a
# half MiB on these displays at 100 %, of which the card that asks about a tile takes two and leaves the
# rest. A page of the session's own that it finds no room for would end it.
proc left {where what} {
    if {![regexp {, (\d+) KiB left} $what -> kib]} { lc_fail "$where: not said what was left: $what" }
    if {$kib < 2560} { lc_fail "$where: a tile left the session $kib KiB" }
}
# Until each tile of `want` has pixels and, with `opens`, a terminal has opened: its pane. Adds the
# refusals and the tiles that had their pixels after one to the lists of those names. One pattern for
# all of these lines: of several, the first that matches anywhere eats the lines before it.
proc lit {where want {opens 0}} {
    upvar refused refused after after
    set opened ""
    while {[llength $want] || ($opens && $opened eq "")} {
        lc_within 20 {
            -re {EXTINCTION:|capacity-probe: under ended[^\r\n]*[\r\n]|halcyond: (?:tile \d+ (?:pixels|storage refused|has its pixels|refused again|waits)|session tile leaf=\d+)[^\r\n]*[\r\n]} {
                set line [string trim $expect_out(0,string)]
                if {$line eq "EXTINCTION:"} { lc_extinction_fail $where }
                if {[string match "capacity-probe:*" $line]} { lc_fail "$where: the session is gone, $line" }
                regexp {(?:tile|leaf=)[ ]?(\d+) (.*)} [string map {"session tile " ""} $line] -> tile what
                switch -glob -- $what {
                    "pixels resident" { set want [lsearch -all -inline -not -exact $want $tile] }
                    "pixels dormant" - "exited *" - "fit *" {}
                    "storage refused NoRoom" { lappend refused $tile }
                    "has its pixels after a refusal*" { lappend after $tile; left $where $what }
                    "spawned *" { set opened $tile }
                    default { lc_fail "$where: $line" }
                }
            }
            timeout { lc_fail "$where: no pixels for {$want}[expr {$opens && $opened eq {} ? {, and no terminal} : {}}]" }
            eof { lc_fail "EOF at $where" }
        }
    }
    return $opened
}
# Shows workspace `n`, whose tiles are `want`.
proc show {n want} {
    upvar refused refused after after
    key "meta_l+$n"
    lit "workspace $n" $want
}
# Until the session has said nothing for 4 seconds. None of its lines may match a pattern of `bad`.
proc until_quiet {what {bad {}}} {
    set still 0
    while {!$still} {
        lc_within 4 {
            -re {EXTINCTION:|capacity-probe: under ended[^\r\n]*[\r\n]|halcyond: [^\r\n]*[\r\n]} {
                set line [string trim $expect_out(0,string)]
                if {$line eq "EXTINCTION:"} { lc_extinction_fail $what }
                if {[string match "capacity-probe:*" $line]} { lc_fail "$what: the session is gone, $line" }
                foreach pattern [concat [list "halcyond: session logout*"] $bad] {
                    if {[string match $pattern $line]} { lc_fail "$what: $line" }
                }
            }
            timeout { set still 1 }
            eof { lc_fail "EOF: $what" }
        }
    }
}
# Skips on an image without the Instrument profile: legacy shows nothing in an empty pane and closes a
# tile whose program ends.
proc instrument_or_skip {} {
    lc_send "cat /lib/halcyon/profile; pwd"
    set profile ""
    lc_within 20 {
        -re {[\r\n\\](instrument|legacy)[\r\n]} { set profile $expect_out(1,string); exp_continue }
        -re {[\r\n\\]/home/michael[\r\n]} {}
        timeout { lc_fail "no answer reading /lib/halcyon/profile" }
        eof { lc_fail "EOF reading /lib/halcyon/profile" }
    }
    if {$profile ne "instrument"} {
        puts "\nLS-CI SKIP: /lib/halcyon/profile is '$profile' -- bake with\
     THYLACINE_HALCYON_PROFILE=instrument to run this scenario."
        lc_quit
        exit 77
    }
}
# Starts the session from the console's shell, on a terminal of the probe's own: that shell gives a
# program it runs an input that has ended, and the probe takes its lines from there. The panes of the
# terminals the session comes up with.
proc session_under_a_limit {} {
    lc_send "ptyhost /bin/capacity-probe under /bin/halcyond --session"
    set first [terminal "the session's first terminal"]
    lc_within 40 {
        -re {halcyond: session up \d+x\d+ px[\r\n]} { lc_step "the session is up, in an account of its own" }
        -re {halcyond: session up [^\r\n]*undeclared[^\r\n]*[\r\n]} { lc_fail "the session has not got the display" }
        -re {capacity-probe: under ended[^\r\n]*[\r\n]} { lc_fail "session start: [string trim $expect_out(0,string)]" }
        -re {EXTINCTION:} { lc_extinction_fail "session start" }
        timeout { lc_fail "the session did not come up" }
        eof { lc_fail "EOF at session start" }
    }
    # What the session starts by itself, if anything, comes within moments.
    set one [list $first]
    set quiet 0
    while {!$quiet} {
        lc_within 8 {
            -re {halcyond: session tile leaf=(\d+) spawned pid=} { lappend one $expect_out(1,string) }
            -re {capacity-probe: under ended[^\r\n]*[\r\n]} { lc_fail "session start: [string trim $expect_out(0,string)]" }
            -re {EXTINCTION:} { lc_extinction_fail "session start" }
            timeout { set quiet 1 }
            eof { lc_fail "EOF after session start" }
        }
    }
    return $one
}
