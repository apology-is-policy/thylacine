---
id: chg-2026-12-29-the-hour-fills-in-small-pieces
type: chg
title: "The hour's test fills the caches in small pieces"
date: 2026-12-29
arc: arc-mac-runner
commits: ["348ee9c84"]
touched:
  - gate-mac-app-hour
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-29
---
The test compares the last third of an hour with the middle one, by the figure in the middle and by the lowest. That tells a leak from a cache that goes up and down only while the cache goes up and down alike in both, which it does not when the pieces it lets go of get smaller on the way.
