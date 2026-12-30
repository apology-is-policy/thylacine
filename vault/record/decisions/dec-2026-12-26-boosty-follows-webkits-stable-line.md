---
id: dec-2026-12-26-boosty-follows-webkits-stable-line
type: dec
title: "Boosty follows WebKit's stable line and takes each point release"
date: 2026-12-26
status: standing
decided-by: user-vote
affects: []
created: 2026-12-26
---
## Fork

`docs/BROWSER-DESIGN.md` left open (O-2) which line of WebKit the port tracks: `main`, where the
PlayStation port lives that ours is modelled on, or the stable branches that Igalia keeps for GTK and WPE.

## Research

- The stable branches get the security fixes of `main` back, with advisories. `main` has neither releases
  nor a list of what is a security fix.
- Igalia tests the branches for GTK and WPE alone. The PlayStation port's files are on them all the same, as of the
  day the line was cut: the port built from webkitgtk-2.54.6 with four patches of its own.
- A new stable line comes about every half year.

## Options

The stable line, point release by point release; or `main`, with the port's patches carried along each time.

## The call

The operator, vote 236, as recommended: the stable line.

## Rationale

A browser runs what strangers send. A fix that is out and not taken is a hole that everybody can read about, so the line
is the one on which fixes arrive as releases. The price is ours to pay in tests: what Igalia does not run for a port
without GLib, this tree has to run itself (`tools/interactive/ls-webkit.exp`).
