---
id: gate-mac-app-helper
type: gate
title: "The Mac app's QEMU: what is in the bundle, which machine it is, and what a guest cannot do to it"
proves: "Nine programs. check-macho.py, run by build.sh and bundle.sh: every program and library of the bundle is for arm64, starts on macOS 15.0, loads only the system's libraries and the bundle's own (found by each program that needs them, and none that no program needs), names no directory of the Mac it was built on, has a whole signature, and no entitlement but the hypervisor's, which the service has and nothing else. machine.py: the app's command line is the one tools/run-vm.sh builds for the same posture, in its devices and their order, backends, boot words and options, but for the differences it lists, and so is the one with --gl. angle.sh: OpenGL in the helper without a machine: epoxy opens the bundle's libangle.dylib; it gives OpenGL ES 3 on Metal with the extensions the patches use; a picture copied into an IOSurface is there whole when the Metal event is told, its first row first and as blue, green, red, alpha, whichever way up the texture had it; a thread that waits for the GPU holds up another's calls for less than half its wait; two threads whose contexts share make 3000 textures each with no error. bounds.py: of the lines a guest has written into the log ten go there in ten seconds, and the host's own are counted apart, every line the renderer can write is counted as one or the other, and a picture's size that was refused is not tried again for ten seconds. renew.py: our kernel's own suite passes on a QEMU whose watch makes all memory read-only and writable again a hundred times a second, whatever the vCPUs store meanwhile (patch 0007's cure for a vCPU that macOS holds). abort.sh: thirteen accesses QEMU cannot carry out (a SIMD load and store, a pair and an exclusive, from EL1 and from EL0, a jump to a device, and a page table outside RAM met by a load, a jump, a cache operation and an address translation) are each an abort in the guest with the expected syndrome and address, or for the exclusive the CPU's own refusal of it; every register a hypervisor may be asked for is read or written, or undefined; QEMU says at most four lines, and the machine goes on. net.py: of 22 ways to ask the guest's network for the Mac's loopback (TCP and UDP, to eleven addresses, by IPv4 and IPv6) eight reach a listener there with host-loopback=on and none with off, where the network says that it refused those eight; a name server answers in both. leave.py: a guest that uses a device all the time gives its registers 3,000 times and is stopped and let go 300 times without a pause, each answered within 5 s; and guests that do nothing but one thing for 1.5 s (a branch to itself, WFE, a spin on a word) are not taken for a vCPU that macOS holds; and a guest that invalidates a line of the cache without end, on a page that is read-only because QEMU logs writes, faults there no more than 20 times. service.sh: the service refuses in words a message with no arguments, an argument that is no string, a hole nothing fills, a descriptor that is none, a second start, and `wait` from anybody but its machine's owner, who gets no answer; it ends when the owner lets go; and an app whose service never answers says so after 20 s and ends."
blind-to: "Whether it starts on macOS 15: nothing here runs on one; the load commands promise it. A library that is opened at run time by a name that does not begin with @rpath. A fault of ANGLE's threads that two seconds do not bring out. Whether run-vm.sh's machine is a good one: the two could be wrong together. SVE and atomic accesses. A system error, which nothing here can make. What the guest's network reaches beside the loopback: a server on every interface of the Mac's is within its reach. Whether a flush reaches the medium (patch 0003). That macOS lets go of a vCPU it holds when the memory is renewed (patch 0007): renew.py shows that the renewing harms no guest, and nothing here makes macOS hold one, which takes a whole boot on a Mac that is short of memory."
invocation: "macrunner/helper/build.sh; macrunner/bundle.sh; macrunner/app/test/machine.py <app>; macrunner/helper/test/abort.sh [<qemu>] (needs LLVM_PREFIX's clang and llvm-objcopy; 3 s); macrunner/helper/test/angle.sh [<build directory>] (6 s, more when macOS compiles the shaders anew); macrunner/helper/test/net.py [<qemu>] (1 s; asks the Mac's name server for localhost); macrunner/helper/test/leave.py [<qemu>] (10 s); macrunner/helper/test/bounds.py [<QEMU's source> <virglrenderer's>] (3 s); macrunner/helper/test/renew.py <a guest's build directory> [<build directory>] (100 s); macrunner/app/test/service.sh <build directory> (needs clang; 24 s)"
created: 2026-12-23
updated: 2026-12-24
---
## Method

**The bundle** is read, not run: `otool` and `codesign` for each Mach-O file, and a search of its
bytes for the forbidden texts. Each program's own `LC_RPATH` decides what it finds.

**The machine** is held against `tools/run-vm.sh` by running that script with a stand-in for QEMU that
writes down its arguments, and the app with `--print-machine`. A listed difference that is no longer
there fails too, so the list cannot outlive its reasons.

**OpenGL** is tried by a program that is linked as QEMU is (epoxy in it, ANGLE found by its rpath) and
makes the calls the patches make. It also says what a frame's parts cost.

**The odd accesses** are made by a guest of a few instructions, which takes the exception and prints
ESR, FAR and how far from the instruction it was reported. The accesses go to the serial port's
identification registers, which a plain load reads first.

**The network** is asked by a script that writes the guest's frames itself, over a socket in place of
a network card, so it can ask for what no guest's own network code would send. Whether something was
reached is read at a listener on the Mac. A ping to the gateway goes last: frames are taken in order, so
with its answer all before it have been.

**Leaving the guest** is asked of a guest that reads a device's register in a loop, so that nearly every
request meets another exit. The guests that compute run with the trace event of the watch switched on:
a line from it is a vCPU taken for held.

**The service** is asked by a program in the app's place, in a copy of the bundle: macOS finds a service
by the bundle of whoever asks. For the app's own limit a program that answers nothing is put in the
service's place, in another copy.

## What it has and has not caught

`check-macho.py` finds 28 things wrong with the QEMU this app was first tried on, built in November
with Homebrew's libraries. `machine.py` found an option `tools/run-vm.sh` gave twice
(`-global virtio-mmio.force-legacy=false`). Its six faults each fail it: a device left out, two
swapped, a boot word missing, another cache mode, a trusted serial port, a listed difference that is
not there.

`abort.sh` fails on Homebrew's QEMU, which ends at the first access that is no plain load or store. `net.py` fails on a QEMU that takes
`host-loopback=off` and does nothing with it, and on one whose network is cut off altogether
(`restrict=on`). That libslirp itself drops 127.0.0.1 and its like has not been seen to fail: every
libslirp at hand is newer than the change. `leave.py` fails on a QEMU without patch 0006, whose monitor
is silent for good after a few questions, and on one whose watch looks at the registers alone, which
takes all three guests for held ones; and on one that skips the cache operation, which faults some
100,000 times. `service.sh` fails on the service as it was before its second
message, and in its `mute` leg on an app that waits for an answer without end.
