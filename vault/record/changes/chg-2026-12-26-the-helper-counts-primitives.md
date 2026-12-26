---
id: chg-2026-12-26-the-helper-counts-primitives
type: chg
title: "A program under virgl may ask how many primitives it draws, on a host whose OpenGL ES cannot say"
date: 2026-12-26
arc: arc-mac-runner
commits: ["386cc69ac"]
touched:
  - sub-mac-app-machine
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-26
---
A guest of the Mac app is offered OpenGL 3.0, and with it GL_PRIMITIVES_GENERATED. OpenGL ES has that query only where it has geometry shaders. ANGLE on Metal has none, so glBeginQuery failed and the program's context was lost with it. virglrenderer patch 0020 counts from the draws while the query is active ([[sub-mac-app-machine]]).

An earlier plan said that the extension for tessellation brings the query too. The OpenGL registry says that it does not, so the renderer counts wherever geometry shaders are missing. A tessellated draw, an indirect one and one under a render condition are left out, and the log says so once for each query.

Beside desktop OpenGL the counting differs in one kind of draw: a line loop of one vertex, where macOS counts a line and Mesa and ANGLE count none. The patch follows Mesa.

Review YY measured what the counting costs. It maps the indices for reading, and ANGLE threw away what it had converted of a buffer at every unmap, so each counted draw had the whole buffer converted again: 40 draws of 12 indices from 64 MB took 263 ms. ANGLE patch 0003 keeps the conversions over a map that only read, and they take 2.

The helper was built whole with both patches on 2026-12-26, and every leg of `helper/test/angle.sh` passes there. The leg `counts` sends the commands a guest's driver would send; no program in a guest has asked the query yet.
