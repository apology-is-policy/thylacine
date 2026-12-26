---
id: dec-2026-12-26-the-browser-draws-on-the-cpu
type: dec
title: "The browser draws its pages on the CPU, and the GPU is a later step"
date: 2026-12-26
status: standing
decided-by: user-vote
affects: []
created: 2026-12-26
---
## Fork

Prerequisite P5 of `docs/BROWSER-DESIGN.md` expected that WebKit cannot start without EGL and GLES, and named
two ways: a small EGL over OSMesa, or a CPU path for the engine's compositing.

## Research

- WebKit still has the road that needs neither: with accelerated compositing off, Skia paints into shared memory
  and the client's process copies rectangles. The PlayStation port's preferences choose it.
- EGL and GLES are asked for when the port is configured and linked. Archives whose functions have no display satisfy both.
- Upstream calls this mode unsupported on its large platforms, and two parts of it forget the setting (a view transition
  and an overlay over the page). The port cures both and keeps a page that asks for all of them as a test.

## Options

Paint on the CPU and leave the GPU for later; or write the EGL first, which makes WebGL and composed animations possible
and puts off the first window.

## The call

The operator, vote 237, as recommended: the CPU, for now.

## Rationale

The road over the CPU is shorter, and it gives a page's process no graphics device to talk to, which is one thing
less to confine. Heavy animations are slower and WebGL is absent; pages can ask for both and are told so.
