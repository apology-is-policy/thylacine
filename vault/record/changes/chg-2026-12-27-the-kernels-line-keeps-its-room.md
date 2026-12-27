---
id: chg-2026-12-27-the-kernels-line-keeps-its-room
type: chg
title: "The kernel's last line and its boot banner go through the console's ring, whole"
date: 2026-12-27
arc: arc-mac-runner
commits: ["8f7060b36"]
touched:
  - sub-kernel-boot-sequence
  - sub-kernel-cons
  - sub-kernel-ninep-client
  - sub-kernel-power
  - sub-kernel-uart
established: []
closed: []
opened: []
mirrors-checked: [abi-boot-banner]
depth: skeletal
created: 2026-12-27
---
A switched-off machine said `stratumdpower: swit ching opff` once in some 40 times. power.c emptied the console's ring and wrote its line past it with `uart_puts`, and the ring drained into the same FIFO meanwhile. The line is one push into the ring now, and so are the four lines of the boot, `Thylacine boot OK` among them, and the 9P client's line about a frame that nobody waits for. Their bytes on the wire are the same as before.

It took four forms. The first emptied the ring, but took a wait for the UART that ran out for a wire without a reader; on a wire of finite speed each such wait runs out, so the power could go with the line in the ring. QEMU's line takes bytes at once and showed none of it: a review found it by reading. The second went on while bytes leave the ring, and wrote the line past the ring when that stayed full. A program that writes on keeps it full for good, since it is parked for room and takes each byte. In the third the room is kept for the line while it waits, and nothing of the kernel's own goes past the ring but an extinction. It gave a wire that stands 50 ms, where the old code had waited 20 ms for each byte, and it let an echo take the room. The fourth gives any wire two seconds, keeps the room from echoes too, and remembers a wire without a reader instead of waiting for it each time.

Three reviews. GGG (the first form) had four of P3, III (the second) six of P3, JJJ (the third) seven of P3. The fourth form answers those, and the reviewer's own model of a wire runs over it: the banner is whole after a stand of three seconds, and the last line beside a paste at the speed of the wire.

A wire below some 41000 baud needs more than the two seconds for a full ring, and then the end of it is lost, the kernel's line included. No board that this system runs on has one.

Five tests are new, and 26 planted faults are each red in the one that names them. The test's wire takes some bytes in each wait, or stands, since no machine here has a slow one.
