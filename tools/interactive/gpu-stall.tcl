# tools/interactive/gpu-stall.tcl -- what ls-gpu-stall.exp and ls-halcyon-session-stall.exp
# share: a display device that answers nothing for some seconds (GPU-DESIGN.md 4.5.15).
#
# Not a scenario. Sourced after lib.exp, with these set by the scenario: `repo`, `qmp`, and
# the procs `run` (a command line to a shell of the guest) and `alive` (that shell still runs
# commands). `gone` is a pattern of the lines that say the renderer or the session ended.
#
# `warp-prove stall MS` has Lictor hold one command's answer back that long, on a boot that
# declares it (THYLACINE_TEST_STALL_FOR=1). Until then the engine is stalled and every
# display command is refused, as behind a device that is busy; the device itself scans on.

set stall_re {warp-prove: stall of \d+ ms (begun|REFUSED)[\r\n]}
set release_re {lictor: gpu synchronous chain retirement released}
set shots {}

proc chord {k} {
    global repo qmp
    if {[catch {exec $repo/tools/qmp-sendtext.sh -s $qmp -k $k} e]} { lc_fail "the chord $k could not be sent: $e" }
}
# One capture of the glass. A GL host has no QMP dump of a scanned texture, so there the
# picture is read as a viewer of egl-headless reads it.
proc shot {name} {
    global repo qmp shots
    if {[info exists ::env(THYLACINE_EGL_VNC_SOCKET)]} {
        set out /tmp/gpu-stall-[pid]-$name.png
        set cmd [list python3 $repo/tools/interactive/vnc_capture.py $::env(THYLACINE_EGL_VNC_SOCKET) $out]
    } else {
        set out /tmp/gpu-stall-[pid]-$name.ppm
        set cmd [list $repo/tools/screendump.sh -s $qmp -P $out]
    }
    file delete -force $out
    if {[catch {exec {*}$cmd} e] || ![file exists $out]} { lc_fail "no capture of the glass ($name): $e" }
    lappend shots $out
    return $out
}
proc shots_drop {} {
    foreach f $::shots { file delete -force $f }
    set ::shots {}
}
proc digest {file} { return [exec python3 -I -c {import hashlib, sys; print(hashlib.md5(open(sys.argv[1], "rb").read()).hexdigest())} $file] }
proc several {n name} {
    set out {}
    for {set i 0} {$i < $n} {incr i} {
        if {$i} { after 900 }
        lappend out [shot $name$i]
    }
    return $out
}

# The device stalls for `ms`, as a line of the guest's own says.
proc stall {ms what} {
    global timeout stall_re
    run "warp-prove stall $ms"
    set timeout 20
    expect {
        -re $stall_re {
            if {$expect_out(1,string) ne "begun"} { lc_fail "$what: the stall was refused: the boot does not declare it, or one stands" }
        }
        -re {EXTINCTION:} { lc_extinction_fail $what }
        timeout { lc_fail "$what: warp-prove never said the stall began" }
        eof { lc_fail "EOF: $what" }
    }
    set ::stalled_at [clock milliseconds]
    lc_step "$what: the device answers nothing for $ms ms"
}
# To the end of it. Lines that say a renderer gave up, or a session ended, fail it.
# `over` lines are counted: the consecutive failures a renderer reported.
proc stall_ends {ms what} {
    global timeout release_re gone
    set most 0
    set timeout [expr {$ms / 1000 + 15}]
    expect {
        -re "($gone)\[^\r\n\]*\[\r\n\]" { lc_fail "$what: the stall ended a renderer: [string trim $expect_out(0,string)]" }
        -re {FAIL present [^\r\n]*\((\d+) consecutive\)} { set most $expect_out(1,string); exp_continue }
        -re {lictor: gpu [^\r\n]*abandon[^\r\n]*|tapestryd: gpu client failed} { lc_fail "$what: $expect_out(0,string)" }
        -re {EXTINCTION:} { lc_extinction_fail $what }
        -re $release_re {}
        timeout { lc_fail "$what: the stall never ended" }
        eof { lc_fail "EOF: $what" }
    }
    set took [expr {[clock milliseconds] - $::stalled_at}]
    if {$took < $ms - 500} { lc_fail "$what: the stall lasted $took ms, not $ms: it tested less" }
    lc_step "$what: the device answers again after $took ms; $most presents in a row had failed"
    return $most
}
# Nothing of `gone` for a while after it.
proc none_gone {seconds what} {
    global timeout gone
    set timeout $seconds
    expect {
        -re "($gone)\[^\r\n\]*\[\r\n\]" { lc_fail "$what: a renderer ended after the stall: [string trim $expect_out(0,string)]" }
        -re {EXTINCTION:} { lc_extinction_fail $what }
        timeout {}
        eof { lc_fail "EOF: $what" }
    }
}

# A renderer whose presents all fail for `ms` draws on afterwards, unasked, and its shell lives.
# `want` consecutive failures must be seen where the renderer counts them aloud (0: it does not).
proc renderer_outlives {ms want what} {
    stall $ms $what
    after 500
    set a [shot during0]
    after 1500
    set b [shot during1]
    if {[digest $a] ne [digest $b]} { lc_fail "$what: the picture moved while the device answered nothing: this is no stall" }
    lc_step "$what: the picture stands"
    set most [stall_ends $ms $what]
    if {$most < $want} { lc_fail "$what: $most presents in a row failed, under the $want this leg is about" }
    set moved 0
    for {set i 0} {$i < 8 && !$moved} {incr i} {
        after 700
        set moved [expr {[digest [shot after]] ne [digest $b]}]
    }
    if {!$moved} { lc_fail "$what: the picture never moved after the stall, though the command's own output was drawn into it" }
    none_gone 3 $what
    alive $what
    shots_drop
    lc_pass "gpu stall: $what: the renderer outlived $ms ms, drew what it had missed, and its shell runs"
}

# With the display composed of two panes: the focus moves while the device answers nothing,
# so the borders' new pixels are refused. Once it answers they are on the glass, with nobody
# drawing them again. `there` and `back` are the chords.
proc chrome_arrives {ms there back what} {
    global repo
    chord $back
    after 1500
    stall $ms $what
    chord $there
    after 2000
    set during [shot during]
    stall_ends $ms $what
    # Said only if something was refused, so that the focus did move during the stall.
    set owed ""
    lc_within 5 {
        -re {tapestryd: (\d+ rects a stall kept from the display are sent again|the screen is drawn again: a stall kept it)[^\r\n]*} { set owed $expect_out(0,string) }
        -re {EXTINCTION:} { lc_extinction_fail $what }
        timeout {}
        eof { lc_fail "EOF: $what" }
    }
    after 2000
    set after [shot after]
    # What the two states look like, now that nothing stands in the way.
    chord $back
    after 1500
    set from [several 5 from]
    chord $there
    after 1500
    set to [several 5 to]
    chord $back
    after 1500
    set again [several 2 again]
    if {[catch {exec python3 $repo/tools/interactive/stall_glass.py $during $after --from {*}$from --to {*}$to --again {*}$again} r]} { lc_fail "$what: $r" }
    lc_step "$what: $r"
    if {![regexp {^marks (\d+) during (\d+) (\d+) after (\d+) (\d+)$} [string trim $r] -> n d0 d1 a0 a1]} { lc_fail "$what: an unread answer: $r" }
    if {$n < 200} { lc_fail "$what: only $n pixels tell the two focuses apart: nothing below could be read" }
    if {$d0 * 10 < $n * 9} { lc_fail "$what: $d0 of $n marks showed the old focus during the stall: it was not in the way of the borders" }
    if {$a1 != $n} { lc_fail "$what: the borders drawn during the stall never reached the glass: $a0 of $n marks still show the old focus, $a1 the new one" }
    if {$owed eq ""} { lc_fail "$what: the compositor owed the display nothing, so the focus did not move during the stall" }
    lc_step "$what: $owed"
    none_gone 1 $what
    alive $what
    shots_drop
    lc_pass "gpu stall: $what: $n pixels of the focus moved during the stall are on the glass after it"
}

# With panes on the display: the workspace is changed for an empty one while the device
# answers nothing, so the command that turns the display off is refused before it is sent.
# Once the device answers, the panes are gone from the glass. `there` and `back` are the chords.
proc off_arrives {ms there back what} {
    stall $ms $what
    after 500
    chord $there
    lc_within 5 {
        -re {tapestryd: warp display UNBIND REFUSED by the device for res \d+[^\r\n]*[\r\n]} {}
        -re {EXTINCTION:} { lc_extinction_fail $what }
        timeout { lc_fail "$what: the command to turn the display off was not refused: this leg tests nothing" }
        eof { lc_fail "EOF: $what" }
    }
    set during [shot during]
    stall_ends $ms $what
    lc_within 10 {
        -re {tapestryd: scanout off, late[\r\n]} {}
        -re {EXTINCTION:} { lc_extinction_fail $what }
        timeout { lc_fail "$what: the display was never told again to turn off" }
        eof { lc_fail "EOF: $what" }
    }
    after 1500
    if {[digest [shot after]] eq [digest $during]} { lc_fail "$what: the panes are still on the glass" }
    chord $back
    lc_within 10 {
        -re {tapestryd: scanout composed \(\d+x\d+\) res \d+ bound[^\r\n]*[\r\n]} {}
        -re {EXTINCTION:} { lc_extinction_fail $what }
        timeout { lc_fail "$what: the panes were not composed again" }
        eof { lc_fail "EOF: $what" }
    }
    alive $what
    shots_drop
    lc_pass "gpu stall: $what: the display was turned off after the stall, and the panes came back"
}
