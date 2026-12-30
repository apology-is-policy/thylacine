---
id: sub-mac-app-machine
type: sub
title: "The Mac app's machine -- the hidden helper, the QEMU in it, and how the app starts and ends both"
parent: moc-substrate
code:
  - macrunner/app/src/vm.rs
  - macrunner/app/src/helper.rs
  - macrunner/app/src/record.rs
  - macrunner/app/src/private.rs
  - macrunner/app/src/install.rs
  - macrunner/app/src/systems.rs
  - macrunner/app/src/archive.rs
  - macrunner/app/src/clone.rs
  - macrunner/app/src/flush.rs
  - macrunner/app/src/asks.rs
  - macrunner/app/src/saved.rs
  - macrunner/app/src/seal.rs
  - macrunner/app/src/updates.rs
  - macrunner/app/build.rs
  - macrunner/app/Info.plist
  - macrunner/app/test/machine.py
  - macrunner/app/test/boot.sh
  - macrunner/app/test/service.sh
  - macrunner/app/test/service.c
  - macrunner/bundle.sh
  - macrunner/disk-maker.sh
  - macrunner/pack-guest.py
  - macrunner/app/test/pack.py
  - macrunner/dmg.sh
  - macrunner/release.sh
  - macrunner/updates/kept-disk.sh
  - macrunner/updates/feed.py
  - macrunner/updates/into.sh
  - macrunner/updates/sparkle.sh
  - macrunner/updates/test.sh
  - tools/source-commit.sh
  - macrunner/licences.py
  - macrunner/app/test/licences.py
  - macrunner/check-macho.py
  - macrunner/helper/build.sh
  - macrunner/helper/sources
  - macrunner/helper/git-tree.py
  - macrunner/helper/angle/CMakeLists.txt
  - macrunner/helper/thylacine.mak
  - macrunner/helper/Info.plist
  - macrunner/helper/helper.entitlements
  - macrunner/helper/test/abort.S
  - macrunner/helper/test/abort.sh
  - macrunner/helper/test/angle.m
  - macrunner/helper/test/angle.sh
  - macrunner/helper/test/bounds.py
  - macrunner/helper/test/gl.h
  - macrunner/helper/test/leave.py
  - macrunner/helper/test/net.py
  - macrunner/helper/test/renew.py
  - macrunner/helper/test/sound.py
  - macrunner/helper/test/virgl.m
  - macrunner/qemu-patches/0001-ui-dbus-take-the-first-p2p-client-as-an-inherited-so.patch
  - macrunner/qemu-patches/0002-system-a-program-that-runs-QEMU-as-a-macOS-XPC-servi.patch
  - macrunner/qemu-patches/0003-util-osdep-flush-to-the-medium-on-macOS.patch
  - macrunner/qemu-patches/0004-target-arm-hvf-a-guest-s-odd-access-is-the-guest-s-f.patch
  - macrunner/qemu-patches/0005-net-slirp-the-guest-need-not-reach-the-host-s-loopba.patch
  - macrunner/qemu-patches/0006-target-arm-hvf-a-request-to-leave-the-guest-is-not-l.patch
  - macrunner/qemu-patches/0007-target-arm-hvf-get-a-vCPU-going-again-that-macOS-hol.patch
  - macrunner/qemu-patches/0008-ui-egl-read-a-rectangle-to-the-rows-it-comes-from.patch
  - macrunner/qemu-patches/0009-ui-egl-OpenGL-ES-by-ANGLE-on-macOS.patch
  - macrunner/qemu-patches/0010-ui-dbus-scanouts-that-OpenGL-draws-on-macOS.patch
  - macrunner/qemu-patches/0011-virtio-gpu-virgl-bound-what-a-guest-has-written-to-t.patch
  - macrunner/qemu-patches/0012-hw-audio-virtio-sound-remove-channel-positions-field.patch
  - macrunner/qemu-patches/0013-hw-audio-virtio-sound-drop-unused-struct-VirtIOSound.patch
  - macrunner/qemu-patches/0014-hw-audio-virtio-sound-remove-command-and-stream-mute.patch
  - macrunner/qemu-patches/0015-hw-audio-virtio-sound-allocate-an-array-of-streams.patch
  - macrunner/qemu-patches/0016-hw-audio-virtio-sound-free-all-stream-buffers-on-res.patch
  - macrunner/qemu-patches/0017-hw-audio-virtio-sound-split-out-virtio_snd_pcm_start.patch
  - macrunner/qemu-patches/0018-hw-audio-virtio-sound-add-stream-state-variable.patch
  - macrunner/qemu-patches/0019-hw-audio-virtio-sound-introduce-virtio_snd_pcm_open.patch
  - macrunner/qemu-patches/0020-hw-audio-virtio-sound-introduce-virtio_snd_set_activ.patch
  - macrunner/qemu-patches/0021-hw-audio-virtio-sound-add-missing-vmstate-fields.patch
  - macrunner/qemu-patches/0022-hw-audio-virtio-sound-put-answered-messages-into-the.patch
  - macrunner/qemu-patches/0023-hw-audio-virtio-sound-keep-the-voice-over-a-release.patch
  - macrunner/qemu-patches/0024-hw-audio-virtio-sound-refuse-a-command-without-break.patch
  - macrunner/qemu-patches/0025-hw-audio-virtio-sound-bound-what-a-guest-can-have-al.patch
  - macrunner/qemu-patches/0026-hw-audio-virtio-sound-save-the-messages-not-their-nu.patch
  - macrunner/qemu-patches/0027-audio-coreaudio-do-not-hand-a-voice-to-the-listener.patch
  - macrunner/qemu-patches/0028-audio-play-what-a-stopped-voice-has-left.patch
  - macrunner/qemu-patches/0029-audio-say-once-that-a-voice-cannot-be-opened.patch
  - macrunner/qemu-patches/0030-hw-virtio-stop-the-ioeventfds-of-a-device-once.patch
  - macrunner/qemu-patches/0031-hw-input-save-the-lamps-of-a-virtio-keyboard.patch
  - macrunner/qemu-patches/0032-hw-input-a-lamp-only-for-a-device-with-keys.patch
  - macrunner/virgl-patches/0001-vrend-Relax-the-GLSL-ES-version-requirement.patch
  - macrunner/virgl-patches/0002-vrend-Use-integer-vertex-attribute-on-ANGLE-on-Apple.patch
  - macrunner/virgl-patches/0003-vrend-detect-missing-feat_draw_elements_base_vertex.patch
  - macrunner/virgl-patches/0004-vrend-avoid-crashing-when-glTexBuffer-is-not-impleme.patch
  - macrunner/virgl-patches/0005-vrend-Implement-fallback-for-GL_CLAMP_TO_BORDER.patch
  - macrunner/virgl-patches/0006-vrend-Reject-VIRGL_CCMD_CLEAR_TEXTURE-if-unsupported.patch
  - macrunner/virgl-patches/0007-vrend-run-the-sync-thread-on-hosts-without-eventfd.patch
  - macrunner/virgl-patches/0008-vrend-wait-for-EGL-fences-with-ANGLE-on-macOS.patch
  - macrunner/virgl-patches/0009-vrend-do-not-retire-a-fence-through-a-context-that-i.patch
  - macrunner/virgl-patches/0010-vrend-stop-a-sync-thread-that-waits-for-a-poll.patch
  - macrunner/virgl-patches/0011-vrend-answer-a-fence-for-which-no-sync-object-can-be.patch
  - macrunner/virgl-patches/0012-vrend-do-not-copy-uninitialized-memory-in-the-copy-f.patch
  - macrunner/virgl-patches/0013-vrend-refuse-a-layered-surface-without-geometry-shad.patch
  - macrunner/virgl-patches/0014-vrend-a-missing-OpenGL-function-is-an-error-of-the-c.patch
  - macrunner/virgl-patches/0015-vrend-refuse-the-result-of-a-query-that-was-not-ende.patch
  - macrunner/virgl-patches/0016-vrend-let-the-copy-fallback-copy-the-box.patch
  - macrunner/virgl-patches/0017-vrend-learn-where-a-level-lies-from-the-backing-s-up.patch
  - macrunner/virgl-patches/0018-vrend-answer-a-timestamp-query-where-OpenGL-ES-has-n.patch
  - macrunner/virgl-patches/0019-vrend-no-line-of-the-log-begins-with-a-context-s-nam.patch
  - macrunner/virgl-patches/0020-vrend-count-primitives-where-OpenGL-ES-has-no-query-.patch
  - macrunner/angle-patches/0001-metal-a-command-buffer-that-failed-is-over.patch
  - macrunner/angle-patches/0002-metal-do-not-wait-for-an-event-of-the-same-queue.patch
  - macrunner/angle-patches/0003-metal-a-look-at-a-buffer-leaves-what-was-converted.patch
  - macrunner/epoxy-patches/0001-dispatch-EGL-and-OpenGL-ES-on-macOS-from-ANGLE.patch
audit: hard
guarded-by: []
validated-by: [gate-mac-app-boot, gate-mac-app-helper, prose]
locks: []
hazards: []
abis: []
design: ["docs/MAC-RUNNER.md", "docs/SYSTEM-DISK-DESIGN.md"]
created: 2026-12-23
updated: 2026-12-30
---
## Purpose

What runs behind the window of [[sub-macrunner-app]] when the app starts the machine itself: a QEMU
of our own, as an XPC service in the app's bundle (`docs/MAC-RUNNER.md` 4.1, 4.6, votes M1, M3 and
M8). QEMU is under GPLv2 and the app under GPLv3, so QEMU is a program by itself and nothing is
linked across; it calls `exit` and `abort` freely, so it is also a process whose end the window
outlives. This note has the program and its build, the message that starts a machine, the machine's
command line, where the person's own system comes from, and what is done when either side goes away.

## Contract

- **The service** is `org.thylacine.mac.vmm`, `Contents/XPCServices/thylacine-vmm.xpc` in
  `Thylacine.app`. launchd starts it at the first message and gives each app an instance of its own.
  It is a `NSRunLoop` service (QEMU's main thread on macOS runs a run loop) that joins the app's
  audit session (without it a service is outside the session that has the speakers).
- **One message, a dictionary, starts a machine**: `argv`, an array of strings, QEMU's arguments
  without the program's name; `fds`, a dictionary of descriptors, each of which fills the holes
  `@fd:NAME@` in the arguments with the number it has in the service; `log`, a descriptor that
  becomes stdout and stderr. The reply has `error`, a string, when the message was not taken: no
  arguments, one that is not a string, a hole that nothing fills, a machine started here before.
  Without it a machine is being started, and what QEMU then makes of its arguments is in the log.
  QEMU's command line is the interface.
- **The service sends the app one kind of message**, for a machine that draws by OpenGL: a dictionary
  with `surface`, an IOSurface, `id`, the number the display connection has for it, and `first`: a
  surface with a lower number than that is not used again. A set of three comes with each new size of
  the guest's screen. What a frame is, and how a surface goes back, is [[sub-macrunner-app]]'s.
- **A second message, with `wait` true, is owed an answer until the process ends.** It is what makes
  macOS run the helper as it runs the app. A service that owes nothing is background work to macOS, on
  the slow cores alone; its threads' own quality of service and an open transaction change nothing of
  that (both tried). It counts for the connection that started the machine; any other one gets an
  `error`, and one that is asked for again takes the place of the first.
- **A process runs one machine.** It ends with QEMU's own status when the machine does. When the app
  goes, or lets go of the connection, QEMU ends as for SIGTERM.
- **`Helper::start(args, sockets, log, surfaces, gone)`** sends the first message, waits up to 20 s for its
  reply, and sends the second. The surfaces that come are put into `surfaces`, on a thread of XPC's.
  `gone` is called once, when the process has ended after a start that was taken: on a thread of
  XPC's, or before `start` returns if it has ended by then. It is not called for a start that was
  refused, nor for a `Helper` that is dropped, which lets go of the connection.
- **`vm::Machine::argv()`** is the machine `tools/run-vm.sh` builds for `THYLACINE_DISPLAY=app` under
  HVF with GICv3: the same devices in the same order, the same backends, the same boot words
  ([[sub-substrate-machine]]). `test/machine.py` holds the two against each other and has the list of
  what differs on purpose: three inherited sockets in place of a terminal and a listening monitor;
  `-nodefaults` and `-no-user-config`; `-S`; a guest that cannot reach the Mac's own servers. The
  images come from `Guest::of_build`, the build directory's by their real paths. With `gl` the graphics
  device is `virtio-gpu-gl-pci` and the display has `gl=es`, and nothing else differs; the guest is told
  the same device. `test/machine.py` holds that machine to `run-vm.sh`'s too (`THYLACINE_GPU_DEV`).
- **`systems::own(dir)`** gives `Home`, the directory of a person's systems (Application Support's, or
  `--home`'s) with its lock, and a `Template` when there is no system in it yet. A second app is told that
  Thylacine is running already. `Home::folders` is where the window keeps what the person shares
  ([[sub-macrunner-app]]). What a run left that was cut short (`system.new`, `system.gone`, `versions/new`,
  `versions/gone`) goes at the next start.
- **A version is everybody's and a system is one person's** (`docs/SYSTEM-DISK-DESIGN.md` 7.1). `versions/<sum>/` has the
  kernel, the archive and the disk with the system's files, unpacked once from the bundle, and `made-from`; nobody writes
  there after that. `system/` has `pool.img`, `pool.key`, the archive with that key in it, and the page `version`
  (`About`), which names the version and has what else the app knows of the system. A line in a page that this app does
  not know is kept (`rest`). `Home::guest` puts the paths of the two together, and `Home::starts` is called before every machine: it makes the
  archive if it is not there, removes those of other versions, and writes that a machine has started.
- **A person's disk is made on their Mac** (vote M148). `Home::install` runs `Contents/Helpers/stratum-mkfs`, which draws
  the key and makes a pool of 64 GB in appearance with nothing in it; joey fills it at the first start
  ([[sub-stratum-boot]]). Its cipher is `xchacha20-siv` (vote M152): a way back leaves two copies of the disk that
  both write under one key, where a nonce comes twice, and AEGIS-256 would give away what they hold to whoever can copy
  the folder. It has 2 GiB for its metadata, Stratum's own choice for that size, which `disk-maker.sh` holds the program
  to: the size is for good, and 256 MiB were full at some 265,000 small files. `archive::with_key` clones the version's archive, takes off the member that says that it ends, and writes
  `bin/system.key` and that one again. `tools/mkcpio.py --add` does the same to the byte, and a test holds the two together.
- **More than one system** (vote M142). `system` is the one that the machine starts from, and `system.<n>` are
  those beside it. `Home::add` makes an empty one under the lowest free number; `Home::take(n)` has the two directories trade
  names in one step of the file system, after a look that the other one has its files. So `system` is never
  missing. If the disk does not confirm the trade, they trade back: an error means that nothing has changed. `whole` and `room`
  say what would refuse a change, and the window asks them before it asks the person, whose guest is shut down for it.
  `Leaving::Changing(to)` is a guest that shuts down for that: when it has ended, for whatever reason, `change_now`
  does what `to` says, and the machine is started again in the same window. A Quit in between makes it `Asked`, and
  the system stays. What fails is told as a machine that stopped is, with Restart, which starts the old one.
- **An update** (`Home::update`, votes M149, M150) is one rename of the page. Before it the new version is unpacked and the
  system is copied to `system.<n>`: clones of its disk and key, and its page with `copy <word>`. The page that takes the old one's
  place names the new version, and that copy in `before <n> <word>`. After it the copy from before the last update goes, and
  every version that no system names (`prune`; if one page cannot be read, all versions stay). `over` names a copy that has to go,
  before it is made, so one that a cut update left is found (`settle`). `tidy` does both, when the app starts and after an update, whatever became of that. Numbers are used again and words are not: the app removes by itself only a
  directory whose page has the word. `is_due` is asked at each start (`Boot::due`), and `go` in `main.rs` updates only when no machine
  waits that was put away. An error leaves the system as it was, which starts, and the person is told. Whether the disk makes clones is asked
  of the key first (`can_copy`): a version would be unpacked at each start otherwise.
- **What has a name is whole.** Every name that says so is given by `flush::named`: what is in it was written out before, and the directory is after
  it. Under test that function looks whether each file was, as it is now, and `flush::step` is where a test kills the app or has the disk refuse.
- **A version is a good one once a guest has asked a person for something.** login and founding write a line each to
  the log for that ([[sub-founding]], [[sub-stratum-session]]), `asks::Listener` finds it in the console's bytes, and `Home::has_offered` writes
  `offered yes`. With `offered no` at a start and a copy to go back to, the person is asked before the machine starts (`goes_back`). A
  version that never got there is nothing to go back to, so a newer one makes no copy of it: the one from before both stays.
- **The way back** (`Home::go_back`) is the trade with the copy. Before it the copy's page gets `declined <sum>`, a line for each:
  the version that was left is not due any more, until the person asks for it (`accept`), nor is the one that this app brings, if it is another. It is the copy still until `starts` takes
  `copy` out of its page, before a machine starts with it: an app that is killed in between has lost no way back. `Home::remove(n)` renames a system to `system.gone`
  and then deletes it. `frees` is what that gives back, by the bytes that no clone shares (`clone::alone`).
- **The packed guest** (`Contents/Resources/guest`, `pack-guest.py`): `manifest`, text, is
  `thylacine guest 2`, `build <number>`, the app's `CFBundleVersion`, by which the app knows which of two versions is the older; then for
  each of the three files `file <name> <size> <runs>` and as many lines `run <offset> <length>`, in order and apart, then
  `end <bytes> <SHA-256 of data>`; `data` is the runs' bytes one after another. What is in no run is zero. The app takes a
  manifest whole or not at all, and a version is there only if the bytes had that sum. The three are the kernel, the ramfs and the disk with the system's files: no pool is in it, and
  a ramfs with a `bin/system.key` is refused, whoever it is for. `for` beside them
  says whom the guest is for, `people` or `a developer`. `pack-guest.py --check`, which `dmg.sh` runs, lets
  only the first through; a guest that says nothing is refused too. Without `--developer` only an image
  without an owner is packed ([[sub-founding]]), and it is then for people. The kernel, the ramfs
  and the disk can be of three builds, so each says it for itself: `pool-contents` for the disk (`owner=none`,
  an empty `not-for-people=`, `builder-paths=none`, `test-secrets=none` and `people-list=kept`), if it names the disk's own version
  (`system-disk=`), and a file `.for` beside the kernel and the ramfs, with
  the digest of what it is said of (`bc_say_whom`, [[sub-substrate-build]]). The ramfs may hold neither the public password
  nor the words of the test levers, and no file that `tools/people-image.list` does not let in: `pack-guest.py` asks
  `people-image.py archive` of the ramfs, and `--check` asks it of the one that it unpacks from `data`.
- **`record::Record::keep`** reads a descriptor to its end on a thread of its own and keeps what
  came: in a file of mode 0600 under 4 MiB with one older one beside it (`<name>.old`), and its last
  8 KiB in memory. Until `came_up` is called, once the machine's display is there, there is memory
  only; then the run starts a file of its own and sets the last run's aside, unless that one is empty.
  What a machine that never came up said is added to the last run's file.
  `record::Logs` has the names: an app holds a lock in the directory for as long as it is there, and
  one that is started beside it writes `<name>-2.log`. The descriptor is read on
  when the file fails, and the file is tried again: QEMU waits for whoever reads a guest's console.
  Its last argument hears each piece on that thread, before the file has it.
  `last_words` waits a moment for the source's end and gives its last line that is not blank, unless
  it is older than 30 s: such a line is not about this end. `Logs::open` cannot fail. A lock another
  user holds the file of is a number that is taken, and a file system without locks has plain names.
- **What the window does with it** (`main.rs`): start, tell the window's size, `cont`. The reason in
  the monitor's `SHUTDOWN` event decides the end: `guest-shutdown` closes the app; any other word, or
  none, is a sheet "Thylacine stopped" with QEMU's word and last line, Restart and Quit. Restart
  starts a machine anew on the same images and hands its display to the view. A machine QEMU stopped
  because the Mac's disk is full (`BLOCK_IO_ERROR` with the action `stop`, then `STOP`) is a sheet
  "Thylacine is paused" with QEMU's reason, Continue (`cont`: QEMU makes the write again) and Quit.
  One that is paused again within 10 s of Continue is said to be paused still, and the sheet says to
  quit and open the app again if there is room by now.
  There is one sheet at a time; a new one takes the last one's place, which is not an answer to it.
  Quit works under each, and under the alert of a start that failed. **Quit asks the guest**
  (`ask_guest`, MAC-RUNNER 4.4): the keys that are held come up, the machine's power button is
  pressed (`system_powerdown`), and `applicationShouldTerminate:` answers later. `Leaving` keeps how
  far it is; `leave` gives AppKit its answer, once, at the machine's end or when nobody wants to wait.
  The person is asked after `GUEST_LEAVES` (20 s), or at a second Quit, and Keep Waiting presses the
  button anew. The power is cut by the monitor's `quit`, waited for, in
  `applicationWillTerminate:`, whenever a machine is still there: one that is paused, one that a
  person or a second signal gives up, a timed run at its deadline, one that has nobody to ask and is
  late. `Application` holds a second `terminate:` back while the first one waits, because AppKit
  would take it for a yes. SIGTERM, SIGINT
  and SIGHUP are a Quit: a thread waits for them, and every other one has them blocked. They reach
  `terminate:` through the run loop, in its common modes: from the main queue's own work the wait would
  keep the queue from bringing the machine's end. An app with no
  window, which serves the line alone, has them unblocked and is ended by them as any program is. While a machine runs the app holds
  an `NSProcessInfo` activity, so that macOS does not put it to rest when its window is out of sight
  (Performance has what that costs a guest); the activity does not keep the Mac awake.
- **Closing the window puts the machine away** (votes M4, M145; `saved.rs`, `seal.rs`). `Place::save` gives
  a socket for QEMU's memory and a thread that seals what comes into `state` (a line, then pieces under
  AES-256 in counter mode, each with an HMAC-SHA256 over its number, its length and its bytes).
  `Saving::whole` makes file and page durable while the machine could still go on, the app ends QEMU,
  and `Saving::keep` gives the page its name, if the disks are still what they were at `whole`. `Place::load`
  refuses a state that is not `Belongs`: the
  helper's program by its SHA-256, the Mac's processor, `Machine::kind` (the arguments without paths),
  the pool and the disk with the system's files by size and times. Its refusal says which it is: `No::Never`, and the state is thrown away
  with a notice, or `No::Now` (a locked keychain, a file that cannot be read now, a helper that ended while it read:
  `Loading::failed`; the disk with the system's files not there, though the page has its mark; its version's kernel or archive gone, `Boot::is_there`), and the person is asked while the
  state stays (`starts_all_the_same`). Where the system could not start from the beginning either, that is no way they are offered. It could where
  all that is gone is files of its version and this app brings the same one (`Home::mends`). `Loading::used` takes page and state away before the machine runs.
  Two types have the compiler hold the order: `saved::Free`, without which no machine runs (`Input::Run`), comes
  only from a page that is gone or never was (`Boot::free`); `helper::Ended`, without which no page is named, only from
  `Helper::end`: the app has let go of the machine for good. What becomes of a machine when its window is closed
  is `Now::closing` in `main.rs`. What becomes of the app when a machine that it saves or reads is
  gone is `Leaving::then`: it ends for a Quit alone. A reason is in `state.lost` until it was told, and from before the first
  byte of a state until `keep` or `give_up` it says that the app ended in the middle; `Saving::gone` has the reason of a
  helper that did. The home's `saved-keys` lists the key's name from
  before the key is kept until the keychain has deleted it, or has said that it never will (another version's
  key). `forget_old_keys` deletes what no page names, on a thread of its own once the machine runs.
  A `migrate` that QEMU refuses outright is followed by `closefd`: the monitor would hold the socket, and the
  thread that reads its other end would wait for ever. The key is
  a generic password in the user's login keychain; a test names a directory for it (`--state-keys`), and the names
  of its keys begin with `test-`, so neither kind of run takes the other's key for one that is gone.
- **`macrunner/helper/build.sh`** builds glib, pixman, libslirp, libfdt, ANGLE, epoxy, virglrenderer and
  QEMU for macOS 15.0 from what `sources` pins: tarballs by SHA-256, and ANGLE and virglrenderer as a
  commit whose files, those that are taken of it, must have the git tree that is written there
  (`git-tree.py`). It leaves the service, the same QEMU as a plain program
  `helper/qemu-system-aarch64` (for `THYLACINE_QEMU=`), and their debugging symbols. It refuses a
  build directory it did not make. A step is built again when its pin, its options, a patch, the
  toolchain or the script changed, and all after it. **`macrunner/bundle.sh`** adds the app, and with
  `--guest` a packed guest; without `--developer` it takes only one for people, and names what is wrong
  with another: a pool and a ramfs of two bakes, the public passwords of
  `DEV_ACCOUNTS`. **`macrunner/disk-maker.sh`** builds `stratum-mkfs` for the bundle, for macOS 15.0, with the libsodium of
  `third_party/` in it, and has it make a disk once. `bundle.sh` refuses it beside a guest whose file server is of another
  commit of Stratum. **`macrunner/licences.py`** puts the app's
  licence and those of the crates linked into it in the bundle, and fails on one that has no text. With `--system` it
  does that for the guest, into `licences/The system`: every `in` of `tools/people-image.list` is a program of `usr/`,
  whose crates cargo names, or stands in its table `PARTS`; a font that a crate of ours includes from `third_party/`,
  and each module in the `vendor/` of gopls and Ambush, is taken with its text. `--disk-maker` does it for `stratum-mkfs` and what is linked into it. DOSBox-X says in its sources
  whose they are, file by file, so what each says at its beginning is collected. Six crates were published
  without their text; `macrunner/licences/` keeps it, from their repositories.
  **`macrunner/dmg.sh`** makes the disk image, refuses a guest
  that names the builder's home besides, and checks the image as it is mounted.
- **`check-macho.py`** refuses a bundle with a file that is not for arm64 alone, that needs a newer
  macOS than promised, that loads what is neither the system's nor its own, that a program does not
  find or that no program loads (a library a program opens by an `@rpath` name counts as loaded, and has
  to be there; for an app that never looks for a newer version `bundle.sh` says that Sparkle is not, and then
  it may not be), that has one of the forbidden texts in it (the build directory, the
  repository, the builder's home), whose signature is not whole, or that carries an entitlement other
  than the hypervisor's.
- **The app's version** stands in `app/Info.plist`, for a person and for a release's address, and in
  `app/Cargo.toml`, for the program: a system's page says which app made it, and a clipboard process is
  refused by another version ([[sub-mac-app-line]]). `bundle.sh` refuses two that differ.
- **`bundle.sh --updates <public key> <feed>`** makes an app that looks for newer versions of itself
  (votes M7, M144; `docs/MAC-RUNNER.md` 4.7). `updates/into.sh` puts Sparkle's framework into it, which
  `updates/sparkle.sh` takes from the release that it names by its sum, and the feed's address and the key
  into its Info.plist: the feed has to be signed, and an archive is unpacked only after its signature. The
  app opens the framework by an `@rpath` name when it starts (`updates.rs`), and only if its Info.plist has a
  feed, so any other app neither has the framework nor asks the network. `Updates::wait` is true from
  `didExtractUpdate`, which Sparkle sends when it has handed the archive to its installer, before that one looks at
  the signature. It is false again at `didAbortWithError`, so after an archive that was refused. Nothing else ends it:
  Sparkle's window about a version that is ready cannot be closed, and the app fetches none by itself
  (`SUAllowsAutomaticUpdates` no), so there is none to skip. While it is true the installer waits for the app's end, and a Close
  asks (`Closing::Ask`), since the next version refuses a machine that this one saved. `Delegate::update_changed` takes a
  question back that a change has made untrue. Two more
  settings close what Sparkle leaves open: `SUSignedFeedFailureExpirationInterval` 0, without which a feed with a
  bad signature is read after 20 days, and `SURequireFeedBundleIdentifier`, by which another app's feed is none.
- **`release.sh <image> --disk <directory>`** makes a release of an image of `dmg.sh`: a clone of the image, `appcast.xml` and
  `disk-<version>.tar.xz`, in `release-<version>` of the build directory. It publishes nothing and prints the commands that do.
  `updates/feed.py` has the feed's three sides: it writes one (`make`; `sign_update` of Sparkle's release then
  adds the signature), it tells the newest version of the one that is out, if this app would believe it
  (`newest`), and it reads feed and image as the app will (`check`), with an Ed25519 of its own (RFC 8032) and
  the public key in the image's app, so a wrong private key, a wrong address or a changed byte ends the script.
  What is made is `release.part` until it is whole, and goes first when the script stops, before it lets go of the
  image. It asks what is out at three addresses: the feed; the image's own, where nothing may be, since a feed that
  names an image by its signature is of no use beside another one; and, without a feed, the page of the feed's
  release, for an upload that broke off leaves the release without its file. The two commands that it prints are one
  (`&&`). The app says what commit it is of (`ThylacineSource`, by `tools/source-commit.sh`; a tree with a change or a file
  that git does not know says so, one that was another when the build began too, and a copy without its history says
  nothing): the release's tag goes there. The guest has to be of the same commit, and of one of Stratum's: its kernel, its
  ramfs and its pool each say what they are made of ([[sub-substrate-build]]), and `pack-guest.py` puts that beside them (`from`).
- **The disk that a version leaves behind** (`docs/SYSTEM-DISK-DESIGN.md` 7.7) is made by `ls-kept-disk` ([[sub-substrate-interactive]]). A release for
  GitHub has to have one, whose page `kept` names the archive of this app's guest by its SHA-256 (`pack-guest.py --digest`).
  `updates/kept-disk.sh pack` makes one file of its three, with nothing of whoever packs it, unpacks that again and compares; `fetch` gets
  those of all versions that are out, and a version without one ends it: a disk that is not there would look like one that starts. It then
  lists them (`out`), and the scenario starts on that list and nothing else. The page's line `tried` names the versions whose disks the
  guest has started on; `tried` holds it against what is out when the release is made, and `release.sh` asks that. The first version that
  counts is one line of the script (`SINCE`). `updates/kept-disk-test.sh` drives the script with a `gh` of its own and the scenario on a
  stand-in for the machine: a run that fails anywhere leaves no disk to release. `tools/test-kept-disk.py` makes it one of the
  host checkers that `tools/test-host-checkers.sh` runs, so a change of the scenarios' library that breaks it is seen before a release.

## Mechanism

**The patches** (`macrunner/qemu-patches`, on 11.1.4), one topic each:

1. `ui/dbus.c`: `-display dbus,p2p=on,fd=N` takes the first client as an inherited socket. Upstream has
   it only by the monitor's `add_client`.
2. `system/main-xpc.c` and the program `qemu-xpc-aarch64`: the service. `xpc_main` keeps the main
   thread; the machine runs on a thread with the 8 MiB stack a main thread has.
3. `util/osdep.c`: `qemu_fdatasync` is `F_FULLFSYNC`. `fsync` on macOS hands the data to the drive,
   which may write it in any order; the guest had been told that its flush was on the medium, and
   Stratum's commits rest on that.
4. `target/arm/hvf/hvf.c`: a data access with no syndrome to carry it out by (a pair, a SIMD register,
   an exclusive), or a page table that is not in RAM, is a synchronous external abort in the guest.
   QEMU asserted instead, so a guest program with a device mapping could end the machine. (Apple's CPU
   refuses an exclusive to a device by itself, with the status 0x35, before a hypervisor sees it.) An
   instruction that cannot be fetched is an abort too: QEMU ran it again without end, with a line in
   the log each time. So is a bad table met by a cache operation or `AT`, which QEMU skipped as if it
   had worked. An exit of a kind QEMU does not know is an undefined instruction, but for a system error,
   which is said once and changes nothing in the guest: it is not the doing of the instruction there.
5. `net/slirp.c`: `-netdev user,host-loopback=off`. libslirp makes the Mac's 127.0.0.1 of the
   gateway's address (and of the broadcast one, and `::1` of every address of the network's IPv6
   prefix), and a guest's program could reach what listens there for the Mac alone. A packet to
   127.0.0.1, 0.0.0.0, `::1`, `::` or an IPv4 loopback address written as IPv6 is dropped by libslirp
   itself, since 4.9.6: an older one would take it to the Mac.
6. `target/arm/hvf/hvf.c`: the vCPU's loop looks at `exit_request` after every return from the guest.
   The framework drops a request to leave that comes together with another exit, and `run_on_cpu`,
   which the monitor and a pause wait in, then never came back.
7. `target/arm/hvf/hvf.c` and `accel/hvf/hvf-all.c`: a vCPU that macOS holds at a store goes on. The
   cause is macOS's walk of the guest's page tables, which fails while a page of them is set aside, and
   the framework tries again without telling QEMU (MAC-RUNNER 4.6). `hvf_watch_vcpus`, a timer of the
   main loop, asks a vCPU to leave that has been in the guest since the last tick and used a quarter of
   the time; `hvf_look_at_vcpu`, on the vCPU's thread, compares every register and the guest's share
   of the processor time with the last look; `hvf_renew_memory` makes all RAM read-only and writable
   again. A vCPU that writes in between leaves the guest and tries again, as for a page whose writes
   are logged; a logged range stays read-only, which logs a write too many and never one too few. So does
   a cache operation that needs the right to write, which QEMU skipped on such a page. The
   next try comes after 2, 4, 8 looks, so that the guest gets to enter its pages. The watch is on the
   virtual clock: a machine that is stopped is not looked at. The trace event `hvf_vcpu_held` has each
   look that found one.
8. `ui/egl-helpers.c`: a rectangle read back from OpenGL goes to the rows it comes from. Upstream puts
   each one at the top of the picture.
9. `ui/egl-helpers.c`: OpenGL ES by ANGLE on Metal, the only one macOS has a place for in EGL.
10. `ui/dbus-listener.c`, `ui/iosurface-frames.m`, `system/main-xpc.c`: a frame that OpenGL drew is copied
   on the GPU into one of three IOSurfaces, a Metal shared event says when that is done, and the app is
   told the surface's number. Without the interface, or if a surface cannot be made, the frame is read
   back into the memory that the app maps for any other. A size that could not be made is not tried
   again, and another one ten seconds later at the earliest: the guest chooses the sizes. A frame that the event passed over is not shown: Metal may have thrown it away.
11. `hw/display/virtio-gpu-virgl.c`: ten lines in ten seconds is what a guest can have written to the log.
   virglrenderer does not say whose a line is. `kind_of_line` knows those that no command asks for by
   their beginnings: four about fences and the thread that waits for them, three about a context that
   cannot be made current. These are counted apart, so that a
   program that draws wrongly does not silence them, and every other line is the guest's. A beginning says
   whose a line is only because none begins with words of the guest's: virglrenderer's `0019` puts the name
   that a program gives its context at the end.
   `helper/test/bounds.py` runs both bounds against a clock of its own, asks `kind_of_line` about
   every line in virglrenderer's source, and refuses a source in which a line begins with a `%s` that is not
   the function's name.
12. `hw/audio/virtio-snd.c`, 0012 to 0026: the sound device has states and can be saved. A message is on
   one list at a time: its stream's, from the ring until it is played, recorded or flushed, then `done`,
   from which a guarded bottom half puts it into the used ring. `virtqueue_push()` and `virtio_notify()`
   write where the guest says, at the device's own registers too, and a reset can come of it; nothing is
   held over them. When the machine stops, `virtio_snd_set_status()` empties `done`, for the memory is
   saved next. A stream's messages are saved as they are (`qemu_put_virtqueue_element`), with how far
   each was played; what was recorded into one is not, nor what QEMU's mixer had taken and not played. One message has at most 1 MiB, and memory of its
   own only while the backend is at it. What is left of a message below a whole frame counts as played, for the
   backend takes and gives whole frames. The voice is open from the first PREPARE to a reset of the device.
   `qemu_try_get_virtqueue_element()` reads a message from a state and answers NULL where
   `qemu_get_virtqueue_element()` ends QEMU: when the state is cut off, when its counts are out of bounds, and
   when an address in it cannot be mapped. The state is refused then.
13. `audio/coreaudio.m`, 0027 and 0028: one listener for the Mac's default output, which goes through the open
   voices once it has the BQL. And a voice says whether the device has played all that it was given
   (`drained_out`, which `audio_run_out` asks at each tick once the voice has stopped): it has when the device
   asked twice and found nothing, or did not ask for a second. The last frames, fewer than the device asks for,
   are given to it with silence behind them. `draining`, `quiet` and `unasked` belong to `buf_mutex`, for the
   device's thread writes them too.
14. `audio/audio_template.h`, 0029: the two lines about a voice that cannot be opened are said once.
15. `hw/virtio/virtio-bus.c`, 0030: `ioeventfd_stopping` stands while `stop_ioeventfd` runs, and a stop within
   it returns. A start within it returns too, since `ioeventfd_started` stands until the outer stop is through.
   Stopping hands on the pending notifications, whose handlers take messages, and taking one writes to the ring
   where the guest has put it.
16. `hw/input/virtio-input.c` and `virtio-input-hid.c`, 0031: the keyboard's lamps are saved with it, in a
   subsection that is there only when one is lit, and QEMU's display is told of them as the keyboard becomes the
   active one again. The subsection hangs on the class's description (`vdc->vmsd`), which `virtio_load` reads
   before `vmstate_virtio`. On the device's own it would come after that one, whose loader takes every name that
   begins with `virtio` for a subsection of its own and refuses the machine for one it does not know.
   A keyboard that is reset has its lamps out, so a guest that starts anew does not find the last one's lit.
17. `hw/input/virtio-input-hid.c`, 0032: a lamp that a guest sets on a device without keys (a mouse, a tablet) is
   logged as the guest's error. QEMU's input layer asserts that only a handler of keys has lamps.

**OpenGL in the helper** (`docs/MAC-RUNNER.md` 4.3). virglrenderer turns what the guest sends into OpenGL
ES calls; ANGLE carries them out on Metal; epoxy finds ANGLE's functions, by opening `libangle.dylib` at
the first call, so a machine without `--gl` never loads it. ANGLE is WebKit's copy, built by our own
`angle/CMakeLists.txt` over its file lists, with two locks WebKit's build leaves out: contexts that share
are used on two threads here. virglrenderer's own thread waits for the guest's fences. It waits on an EGL
sync without asking for a flush, because ANGLE holds the lock of all sharing contexts through a
`glClientWaitSync`, and the main thread's drawing would wait with it.

**A fence is always told.** QEMU answers the guest's commands in order, so one fence that is never told
is all of them, and the guest's display with them. Three things kept one back, and each has its patch: a
command buffer that Metal ended with an error (by ANGLE's default the whole display counts as lost from
then on), a sync object that cannot be made, and a reset while the thread waited for a poll. The thread
tells a fence with the mutex held that a context's end takes, so it never calls into a context that is gone,
and it keeps nothing of the list while the mutex is away: that end frees every fence of the context's in it.

**Nobody waits for an event of a lost command buffer.** virglrenderer goes from a program's context to its
own for a copy that OpenGL has no call for, and back, with a fence each time. ANGLE had the GPU wait for the
fence's event. The buffer that signals it may be the one that Metal threw away, and all contexts have one
queue, so the wait stood before everybody's work. The queue's order is what the wait was for:
`EventSyncImpl::serverWait` encodes nothing. `helper/test/angle.m` loses one signal and looks whether the
next context's work is done. ANGLE also takes a buffer for over when a later one of the queue is: the test
commits short buffers behind long ones, asks that Metal tells their ends in the order of the commits, and
that some ended on the GPU before one ahead of them, without which nothing was tried.

**A copy by way of the guest's memory.** OpenGL ES 3.0 copies no compressed texture, so virglrenderer reads
the box from the texture's backing, writes it to the other's backing and uploads it. That holds only if the
backing has every upload. One that comes from a staging buffer or in the commands is written into the
backing too (`vrend_upload_to_backing`), for the formats that are copied this way, and says nothing of where
a level lies: only an upload out of the backing does.

**A guest's command ends its own context and not the helper.** epoxy aborts the program at a function that
the host's OpenGL lacks. Each such call in virglrenderer has a guard, but for one that had been forgotten
(a surface of several layers), and epoxy's hook makes the next forgotten one an error of the context.
`helper/test/virgl.m` gives the library these commands as a guest would, without a machine.

**A query that OpenGL ES lacks is answered by the library.** ANGLE on Metal has no timestamps and, without
geometry shaders, no `GL_PRIMITIVES_GENERATED`. The first never became available, the second was an error
that cost the program its context, and no capability tells a guest that either is missing. A timestamp is
the Mac's clock (`timestamps_by_clock`). Primitives are counted at each draw while a query is active
(`count_primitives`, `vrend_count_primitives`): of the vertices, the instances and, where an index can
restart, the index buffer, which is mapped for reading before the draw. ANGLE keeps what it converted of a
buffer over such a map (its patch 0003): every unmap threw it away, and the draw behind it read the whole
buffer again, however few indices it had. Each of a context's sub contexts has one such query at a time, as
in OpenGL. What only a GPU knows is left out, and the log says so: an indirect or a tessellated draw, and
one under a render condition, none of which ANGLE on Metal has. The leg `counts` hooks epoxy's draw
functions to see a number of more than 32 bits and a draw that cannot be counted; `angle.m` compares the time
of draws after a map for reading with that after one for writing.

**Why a listening socket for the line to the Mac** when the display, the monitor and the console are
inherited: that line is mended by connecting again (MAC-RUNNER 4.4), and an inherited socket is one
connection. Its path is in a directory of mode 0700 made for the run, under the user's own
temporary directory, and the app removes both as it leaves (`private::Private`). The app has a lock on
the directory. At a start, one of that name that nobody has locked and that is a minute old is a
killed app's: the socket in it is removed, and it, if it is empty then.

**Why the libraries are ours.** A library from Homebrew is built for the macOS it was installed on. On
a Mac with macOS 27, glib and libslirp from there start on nothing older, and vote M3 promises 15.
glib is a dylib in the service's own `Contents/Frameworks` (LGPL: whoever has the app can put another
in its place); the rest is in the program. The prefix compiled in is `/var/empty/thylacine-vmm`:
glib and QEMU look there for modules and configuration, and only root can put anything in it.

**What is new is made under another name.** The first run writes some 440 MB on a thread of its own while a small window
has a bar. A version is `versions/new`, and a system `system.new`, until all of it is on the disk (`F_FULLFSYNC` for each file and
directory), and the rename makes it one. A page is written beside the old one and takes its name. What is removed gets another
name first, in one step. So whatever is found under a name of its own is whole. The host tests end the app before each of these
steps (`step`), in a first run, an update, a way back and a removal, and start it again. A bundle has the guest packed because its
signature covers every byte a file appears to have, holes too.

**The archive has its version in its name** (`ramfs-<sum>.cpio`). With one name for all, the page and the archive would have to change in
one step, and there is none for two files.

**The page is the last to come and the first to go.** A memory belongs to its disks as they were at one
moment. A state beside disks that ran on would put blocks back that the file server has freed, so nothing
may load it twice, or after the machine went on. A state without a page is what a crash left and is thrown
away at the next start. A state that can never be loaded, or that QEMU does not take, is thrown away too, with a
notice, and the system starts from the beginning: for the disk that is a power cut at the save. One that the Mac
refuses now stays, and so does one that a Close finds unread. A page that is gone is gone on the disk (the directory is
flushed) before a machine runs, on whichever way that comes. QEMU lets go of the images when the memory is out, so
between `whole` and `keep` nothing writes to them, and an image that changed there means a machine that went on.

**A copy is a clone or it is not made** (`clone::file`). `fs::copy` reads and writes where the file system cannot clone, and a pool of 64 GB in
appearance would then take 64 GB. On such a disk there is no update, and the person is told so.

**A machine that was put away belongs to its version.** Its memory has files of that version's disk, so it goes on with it, and the
update waits for a start from the beginning. The app that comes with a newer version has another helper most times, and such a machine cannot go on then.

**The disks.** The pool, the system's files (`fixtures/system.img`, `readonly=on`) and the block tests' disk have
the slots 31, 8 and 0 of the virtio-mmio bank by name, and the first two are said to the guest
(`thylacine.pool-disk`, `thylacine.system-disk`; `docs/SYSTEM-DISK-DESIGN.md`). A person's machine has not the third (`Guest::disk`): a kernel
with tests writes to the first disk that it finds, and an image for people cannot have one (`BC_NOT_FOR_PEOPLE`, [[sub-substrate-build]]). A build directory from before there was a disk for the system's files has no
`system.img`: `Guest::as_it_is` leaves that drive and its word out, and everything is in the pool. `Boot::machine` asks at
each start and at each save, since a person can go from one of their systems to another in between, and an update gives one another version.
`Running` keeps the mark of the disk that its machine was given, and a save that finds none or another fails (`Belongs::of_one_with`): the machine stays open. A saved machine belongs to that disk too, since
its memory has files of it. The packer refuses a disk whose key or version is not the ramfs's.

**The keyboard's layout.** A machine with a line to the Mac has the word `thylacine.keymap=mac` on its kernel's command line
(`docs/TAPESTRY.md` 18.4): without it no guest asks a Mac for a layout. A test's own words come behind it, and the last one counts.

**A restart** is another process: launchd starts one at the next message, once the last has ended. The
two images are locked by QEMU while it runs, so a second machine on them is refused by QEMU, whoever
starts it.

## Data structures

`Machine` (the images, the CPUs, the memory, sound or not, the line's path, extra boot words);
`main::Boot`, the machine with its log directory, the line's directory and the person's `Home`, kept for a restart;
`main::Running`, the machine that is there now: its number, the `Helper`, the record of QEMU's words.

## Concurrency

- `gone` runs on a thread of XPC's and only sends the main queue a word, with the machine's number. The
  main thread looks at whether that number is the one that is running: a machine that never came up,
  or was ended by the app, has nothing more to tell. So every change of what is running is the main
  thread's.
- Nothing that waits for a person runs in a block of the main queue: the queue brings no other block
  meanwhile, and a signal comes as one. So the end of a first run goes through the run loop
  (`performBlock`), and may show an alert.
- The start waits on the main thread for the service's reply, up to 20 s (launchd may hold a program
  back for ten that ran for a moment only), and then for QEMU's display, under the attach's own
  deadline (10 s). SIGTERM and Quit wait for as long.
- A pause is heard on the monitor's thread and told on the main one, with the machine's number, as the
  end is.
- That the guest asks for a name is heard on the console's thread and told on the main one, with the machine's number, and written
  there: one page, flushed to the medium, once for each version.
- In the service, the message's handler and the machine are on different threads. The handler touches
  the machine once: `qemu_system_killed`, which QEMU's own signal handler calls.

- The seal runs on a thread of its own, and QEMU's answer and that thread's both have to come before the
  state is whole; each is told to the main thread with the machine's number. A pause that comes meanwhile is only noted:
  the save ends in a state, or the machine is back and the pause is asked about then. The last of a
  state goes to the disk before that, and the input's thread is the one that waits for it, so a slow disk
  does not stop the app from asking. After 20 s without an
  end the person is asked: keep waiting, or cut the power. A Quit that comes meanwhile waits for the save, and
  is a shutdown if that fails. A load has the same 20 s, and the question is whether to go on without it.
- The keychain is called on the main thread where a key is kept and read, and stands for as long as macOS asks the
  person for its password. Nothing is lost by that: the window is still there, or no machine runs yet.

## Invariants enforced

No section-28 invariant names the host half (I-45 leaves it trusted). What this side keeps: a guest's
flush is on the medium when the guest is told so (Stratum's integrity rests on it, I-14); the
guest's console cannot fill the Mac's disk; nothing on the serial port has the trusted path (no
`thylacine.serial-sak`, I-27).

## Error paths

- A service that cannot be reached, a message it refuses, a QEMU that ends before its display answers:
  the start fails with that and with QEMU's last line. A person gets an alert and the app ends with
  1; a run under a test (`--exit-after`) only says it.
- No guest in the bundle, a system in use by another app, a disk too full for the first run, a list of
  shared folders that cannot be read: the same alert, with that reason, and no machine. What was
  written of the system is removed.
- An update that does not work (no room, a disk without clones, a bundle that does not read): the machine starts with the version it
  had, a sheet says why once it runs, and the next start tries again.
- A system whose page does not read does not start, and the alert names the file. One beside it is not listed, and stays.
- A machine that stops under a test ends the app with 3.
- The machine cannot be put away (less than 1 GB would stay free, no keychain, QEMU's refusal): nothing of the state is
  kept, the window comes back with the reason, and the machine runs on. It can never go on from its state: a notice, and
  a start from the beginning. It cannot now: Try Again, Quit, or Start From the Beginning; a run under a test ends with 1.
- The service killed: no word from the monitor, and the sheet says so.
- A log that cannot be written is said once, the console is read on, and the next words are tried again.
- The Mac's disk full: a person gets the sheet; a run under a test says `the machine is paused` and
  goes on waiting. A Continue without room is another pause (`the machine is still paused`).

## Performance

One guest with a ci image, which runs its tests at each boot, on an Apple M2 (four fast cores and four
slow ones), macOS 27.2, 2026-12-23. Seconds from the machine's start to `Thylacine boot OK`; QEMU's CPU
time on the way there is macOS's own account of the process.

| QEMU | seconds | CPU time on fast cores | instructions per second of CPU |
|---|---|---|---|
| the plain program | 92.4 | 98% | 5.8 G |
| the helper | 93.3 | 98% | 5.8 G |
| the helper, the app hidden | 91.6 | 98% | 5.8 G |
| the plain program, held in macOS's background class (`taskpolicy -c background`) | 244.6 | 0% | 2.2 G |
| a helper that owes no answer (`wait` not sent) | a quarter done in 120 | 0% | 1.5 G |
| the helper, the app hidden, 2026-12-25 | 95.1 | 94% | 5.9 G |
| the same, the app without its activity | 229.6 | 32% | 3.1 G |

The last two rows are of another image, and of an app started as a click starts it. Some 40 s after it
is hidden macOS takes an app without the activity for one at rest, and puts it and its helper in the
background class: both get priority 4, and with the activity the app has 20 and the helper 31. A leg of
[[gate-mac-app-boot]] looks at it.

The row without `wait` shared the Mac with three busy programs; a second run without them had 0% on the fast cores
too, and ended at a check of the guest's own that took a fast machine for granted. The row above it is
the same image with that check mended. Most of a boot is waiting (0.55 cores busy of the guest's four),
so the time says less than the last two columns. After the boot an idle guest takes 0.04 cores.

## Prosecution

Prosecute: a descriptor that outlives its use on either side (one kept open in the app hides QEMU's
end for as long as the app's own limits, 6 to 10 s); a path where the images are open twice; what the service does with a second start, a message
from a connection that is not the app's, and an app that goes before QEMU is up; anything in the
bundle that is read from outside it; an entitlement on anything but the service; a guest that can make
QEMU exit, or make the logs grow; anything that answers `wait`, or lets go of it, while a machine runs; a patch that no longer applies as it stands (`patch -F0` refuses a
shifted guess); a state that could be loaded beside disks that went on, or twice; the plain memory or a key in a
file, a log or an argument; a way to a `Free` or an `Ended` that is not one; a refusal that passes taken for one that
does not; a key that no list names; a device whose order in `argv()` changed (the guest's interrupt lines follow it); a first run that ends
at any point and leaves a `system` that is not whole, or two apps on one;
an update, a way back or a removal that ends at any point and leaves no system that starts, or takes one that somebody has worked in;
a number taken for a word; a version removed that a system names; a key in a version, in the bundle, in a log or in an argument; a disk made
by another Stratum than the one that opens it.

## Seams

- A guest's OpenGL runs in the helper, which has the user's rights and no sandbox
  (`docs/GPU-DESIGN.md` 9.2). `--gl` is off by default, and turning it on by default is a decision that
  has not been taken.
- QEMU's command line, its monitor (`SHUTDOWN`'s reasons, `cont`, `quit`) and its device order.
- `tools/run-vm.sh`, by `test/machine.py`.
- The line to the Mac ([[sub-mac-app-line]]) at the path in `Boot`.
- launchd, XPC and the code signature: an ad hoc one, with no hardened runtime.

## Caveats

- **A state is marked as nothing for a backup** (`no_backup_takes`, on `state` and on its page, whose mark goes with it at
  its rename). If macOS does not take the mark, the log says so and the state is kept all the same.
- **The keychain is used by one test, and only on a Mac that is nobody's** (`a_keychain_that_is_nobodys`, on GitHub's);
  every other one names a directory. There, on 2026-12-26 with macOS 15.8: a copy that is signed apart, as the next
  version of an app that is signed ad hoc is, is asked about before it reads a key, and is refused the deletion (-25244)
  without a question. With the keychain locked, keeping, reading and deleting all ask, and the call stands meanwhile.
- **A key of a version before stays in the keychain** when its state was refused. It opens only copies that
  somebody made of that state.
- **A saved machine is a session that is open** for whoever opens the app as that user of the Mac.
- **With OpenGL a closed window saves nothing**: the machine waits in memory, and a Mac that is restarted ends it.
- **Any program of the same user can take the line to the Mac** (MAC-RUNNER 4.1): QEMU serves whoever
  connects first, and nothing checks who that is.
- **A Quit during the guest's start** waits until the start is over, which can take longer than the 20 s:
  the question comes then, and Power Off is a power cut. Stratum's commits survive it.
- **A guest from before the power button had a driver** does not hear the press, with the same result.
- **Images on a file system that reports a full disk at the flush** (a network share may; the Mac's own
  disk refuses the write): QEMU remembers a failed `fsync` for as long as it has the file open, so
  Continue pauses again at once, with room or without, and only a new start helps. No such file system
  has been tried.
- **A server on the Mac that listens on every interface is within the guest's reach**, at the Mac's own
  address on its network. The connection is made by the helper, a program of the Mac's own user.
- **No image has gone to people yet.** One that is made for them asks for its owner at the first start
  ([[sub-founding]]) and does not name its builder ([[sub-substrate-build]]).
- **A person's key lies beside their disk** (vote M148), in the clear and with mode 0600, and in the archive that the machine starts with. Who can
  read the one can read the other, so what is outside the homes is as protected as the Mac's own disk. A home has a key of its own under
  its user's passphrase.
- **The key of the disk with the system's files is in the bundle**, the same in every copy. Nothing of a person's is on that disk.
- **Any program in the guest that writes the line to the log makes its version a good one.** What it spares the person is a question.
- **Which of two versions is the older is told by the app's build number alone.** Two builds with one number replace each other, whichever was made first.
- **The start test's legs for an update and the way back have not run yet.** They need a bundle with a guest for people. What ran is the host tests of `systems.rs`.
- **An update's own signature is ad hoc.** What vouches for it is the EdDSA key alone, and that key cannot
  be changed in the apps that are out: with its private half lost there is no further update for them.
- **The guest does not say what commit it is of**, so `release.sh` cannot see that the app and the guest in it
  come from two.
- **A feed's signature does not say how old it is.** Whoever has the network or the account can show an old one for
  ever, and the app says that it is the newest. It never installs an older version.
- **`--boot` writes to the build directory's images**; a person's system never touches the bundle's.
- **QEMU's release was checked by hash, not by signature.** The pins agree with Homebrew's record for
  the same releases; the release's PGP signature has not been verified.
- **An external abort for a page table outside RAM** is reported as one of the access, not of the walk's
  level: the syndrome has the level of the hypervisor's own fault, not the guest's.
- QEMU asserts still for a write to a read-only RAM region (`assert(!mr->readonly)`), which a machine
  with an option ROM would have. This one has none.

## Provenance
