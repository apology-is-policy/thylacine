---
id: chg-2026-12-25-a-sound-device-that-can-be-saved
type: chg
title: "The Mac app's QEMU saves a machine with its sound device, that device does not trust its guest, and nocturned plays no period twice"
date: 2026-12-25
arc: arc-mac-runner
commits: ["bd9bb15e1", "cfec88098"]
touched:
  - sub-mac-app-machine
  - sub-nocturned
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-25
---
Close is to save the machine (vote M4), and QEMU 11.1.4 refuses to save one with a virtio sound device. Patches 0012 to 0021 of the queue are a series by others that ends that, ported to our version; 0022 to 0030 are ours ([[sub-mac-app-machine]]).

A review of the series found 1 P0, 3 P2 and 8 P3. The P0: a message whose answer points at the device's own registers resets the device while the message is in use. In QEMU as it is shipped the device's mutexes make a hang of that, and the series takes them away. Answered messages go into the ring from a guarded bottom half now. The second review, of our patches: no P0, P1 or P2, and 6 P3. Beside them it found that a guest can end any QEMU through a device's doorbells: a ring on the device's own registers stops the ioeventfds from within their stop, and QEMU asserts. All seven are mended, the last three as 0028 to 0030.

`macrunner/helper/test/sound.py` plays the guest over qtest, 25 cases, among them a random guest that is saved and restored between its messages. The device that was shipped until now and the series alone each fail 16 of the 19 cases they were tried with, by hangs and by crashes. On a guest a file of 17.3 s that `cat` plays comes out of the new QEMU whole and once, and the gate for sound (`tools/test-audio.sh`) passes. A machine that was saved in the middle of that file went on in another QEMU 5.8 ms behind the place where it had stopped; that was measured with 0012 to 0027, and what came after them was tried without a guest only, for the Mac's disk had no room for a saved guest.

[[sub-nocturned]] filled each free slot with the last period again, at once, whenever its control thread had the graph, though the device had up to three more to play. It looks again after a millisecond now, and plays a period again only at the second miss in a row with fewer than two left. With the graph held for 5 ms at each write, a planted fault, the old program played a piece of that file twice 521 times, and the new one once, at the beginning, where the writer fills the voice without a pause. `info` counts as many as the whole recording has: 6 and 6, and with 40 ms 1,922 and 1,922. Without the fault it is none.
