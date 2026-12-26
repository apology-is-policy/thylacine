---
id: chg-2026-12-26-waits-look-at-the-wall-clock
type: chg
title: "A C program that waits for a time of day looks at the clock once a minute"
date: 2026-12-26
arc: arc-mac-runner
commits: ["69d481373"]
touched:
  - sub-pouch-thread
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-26
---
The kernel compares CLOCK_REALTIME with the clock chip once a minute and steps it when the machine stood still (vote M146). No step ends a wait, so a C program that slept until an instant, or held a timed wait for it, looked at the clock again only when its chunk was over: after 50 minutes or an hour. Pouch patch 0091 makes the chunk a minute for deadlines on CLOCK_REALTIME ([[sub-pouch-thread]]).

Review YY found the other half. A timed wait whose clock is set back during its last chunk ended when that chunk did, before its deadline by as much as the clock had moved, and it had done so before the patch too. The clock is asked now whenever a chunk ends. The sleep had always asked.

A thread that waits so runs once a minute. To wake it at the step itself the kernel would have to know what the deadline of each wait stands for.

A ci image with the C library built from the patch was baked and started on 2026-12-26: 3137 kernel tests, the boot's step of the wall clock under a sleeper of Pouch's, and `ls-clock-still`. A timed wait across a step has only the host test, which moves the clock itself.
