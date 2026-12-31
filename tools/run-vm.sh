#!/usr/bin/env bash
# tools/run-vm.sh — canonical QEMU launcher for Thylacine development.
#
# Per TOOLING.md §3. Always launch the dev VM via this script — direct
# qemu-system-aarch64 invocations diverge and accumulate inconsistencies.
#
# Usage:
#   tools/run-vm.sh                  — boot kernel, interactive UART, Ctrl-A x to quit
#   tools/run-vm.sh --gdb            — expose GDB stub on :1234, halted at entry
#   tools/run-vm.sh --cpus N         — override vCPU count (default 4)
#   tools/run-vm.sh --mem M          — override RAM in MiB (default 2048)
#   tools/run-vm.sh --no-share       — disable VirtIO-9P host share
#   tools/run-vm.sh --snapshot NAME  — restore from snapshot (Phase 5+)
#
# Phase-specific notes:
#   - At P1-A: kernel boots, prints banner, hangs. No disk image yet.
#     Disk + 9P share + virtio-net flags are commented out below; uncomment
#     as the corresponding subsystems land in P1-D, P1-F, etc.
#   - At Phase 8: graphical flags (virtio-gpu-pci, virtio-keyboard-pci,
#     virtio-mouse-pci, -display sdl) get added when Halcyon needs a display.

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# THYLACINE_QEMU=<path> runs another QEMU than the one on PATH, such as the Mac
# app's own (macrunner/helper/build.sh leaves it as helper/qemu-system-aarch64).
# That one shares no folder: THYLACINE_NO_SHARE=1 goes with it.
# One that cannot run is refused: the probes below read a QEMU that says nothing
# as one without the accelerator, and would go on without it. So is one of
# another name: tools/test-interactive.sh finds its guests, to end them, by this.
QEMU="${THYLACINE_QEMU:-qemu-system-aarch64}"
if [[ -n "${THYLACINE_QEMU:-}" ]]; then
    if [[ "${QEMU##*/}" != qemu-system-aarch64 ]]; then
        echo "run-vm.sh: THYLACINE_QEMU='$QEMU': the program has to be called qemu-system-aarch64" >&2
        exit 2
    fi
    if ! "$QEMU" --version > /dev/null; then
        echo "run-vm.sh: THYLACINE_QEMU='$QEMU' does not run" >&2
        exit 1
    fi
fi
# Allow the kernel build dir to be overridden so sanitizer / debug variants
# (P1-I: tools/test.sh --sanitize=ubsan) can boot without clobbering the
# production build artifacts.
KERNEL_BUILD_DIR="${THYLACINE_BUILD_DIR:-$REPO_ROOT/build/kernel}"
KERNEL_ELF="$KERNEL_BUILD_DIR/thylacine.elf"
# Flat-binary form, with Linux ARM64 image header. QEMU's load_aarch64_image()
# detects the ARM\x64 magic at offset 0x38 and treats us as a Linux Image
# (is_linux=1), which causes it to load the DTB and pass its address in x0.
# An ELF load (is_linux=0) skips the DTB entirely. See docs/reference/01-boot.md
# "Caveats > DTB pointer observed as 0x0" for the investigation.
KERNEL_BIN="$KERNEL_BUILD_DIR/thylacine.bin"

cpus=4
mem_mib="${THYLACINE_MEM_MIB:-2048}"
gdb_flags=()
share_flags=()
no_share=0
snapshot=""
extra_qemu_args=()

while [[ $# -gt 0 ]]; do
    case "$1" in
        --gdb)
            gdb_flags=(-s -S)
            echo "GDB stub on :1234. Connect with:"
            echo "  /opt/homebrew/opt/llvm/bin/lldb $KERNEL_ELF"
            echo "  (lldb) gdb-remote 1234"
            shift
            ;;
        --cpus)
            cpus="$2"
            shift 2
            ;;
        --mem)
            mem_mib="$2"
            shift 2
            ;;
        --no-share)
            no_share=1
            shift
            ;;
        --snapshot)
            snapshot="$2"
            shift 2
            ;;
        --)
            shift
            extra_qemu_args+=("$@")
            break
            ;;
        *)
            extra_qemu_args+=("$1")
            shift
            ;;
    esac
done

if [[ ! -f "$KERNEL_BIN" ]]; then
    echo "Kernel flat binary not found: $KERNEL_BIN" >&2
    echo "Build first: tools/build.sh kernel" >&2
    exit 1
fi

# P4-E: ramfs cpio archive loaded by QEMU at boot via -initrd. The
# kernel parses it via lib/dtb.c (linux,initrd-start/end probe) +
# kernel/cpio.c iterator and populates devramfs. tools/build.sh kernel
# also runs build_ramfs which writes this file; we point at the
# build/-relative path (NOT the per-build sanitizer dir, since the
# cpio is build-config-independent).
RAMFS_CPIO="${THYLACINE_RAMFS_CPIO:-$REPO_ROOT/build/ramfs.cpio}"
ramfs_flags=()
if [[ -f "$RAMFS_CPIO" ]]; then
    ramfs_flags=(-initrd "$RAMFS_CPIO")
fi

# P4-Ic5b2: virtio-blk-device backing store. tools/build.sh disk
# generates build/disk.img (1 MiB, block 0 = "THYLACINE-DISK-1\0..." +
# zeroes). The userspace virtio-blk-probe binary issues VIRTIO_BLK_T_IN
# for sector 0 and verifies the signature; absence of the file produces
# a graceful skip in test_virtio_blk_probe.c (it sees no DeviceID=2
# slot via virtio_mmio_find_by_device_id and reports SKIP rather than
# spawning a probe that would block forever on t_irq_wait).
#
# It has slot 0 by name. The programs of the tests take the lowest slot
# with a disk, stratumd the highest, and the system's disk is between.
DISK_IMG="${THYLACINE_DISK_IMG:-$REPO_ROOT/build/disk.img}"
disk_flags=()
if [[ -f "$DISK_IMG" ]]; then
    disk_flags=(
        -drive "if=none,id=disk0,format=raw,file=$DISK_IMG,cache=writeback"
        -device virtio-blk-device,drive=disk0,bus=virtio-mmio-bus.0
    )
fi

# P6-pouch-stratumd-boot sub-chunk 16b-beta: second virtio-blk-device
# backing the boot system pool. tools/build.sh::build_stratum_pool_fixture
# pre-generates build/fixtures/pool.img (64 MiB, populated by host
# stratum-mkfs with the bootstrap pool + a single root inode in dataset
# id=1). stratumd is spawned by joey holding CAP_HW_CREATE, claims the
# page of its disk's slot via bdev_thylacine.c (on Stratum's main), mounts the pool, binds /srv/stratum-fs.
#
# Slot assignment: QEMU's virt machine gives a virtio-mmio device without
# a bus the highest slot that is free. pool_flags is listed FIRST, so
# pool.img gets slot 31, and stratumd takes the highest slot with a disk.
POOL_IMG="${THYLACINE_POOL_IMG:-$REPO_ROOT/build/fixtures/pool.img}"
POOL_SLOT=31
pool_flags=()
if [[ -f "$POOL_IMG" ]]; then
    pool_drive="if=none,id=pool0,format=raw,file=$POOL_IMG,cache=writeback"
    # THYLACINE_POOL_BLKDEBUG=<config>: QEMU's blkdebug filter sits under the
    # pool drive and injects the I/O errors its config names (one bad sector,
    # say) into stratumd's virtio-blk device.
    if [[ -n "${THYLACINE_POOL_BLKDEBUG:-}" ]]; then
        if [[ ! -f "$THYLACINE_POOL_BLKDEBUG" ]]; then
            echo "run-vm: THYLACINE_POOL_BLKDEBUG=$THYLACINE_POOL_BLKDEBUG is not a file" >&2
            exit 2
        fi
        pool_drive="if=none,id=pool0,driver=raw,file.driver=blkdebug,file.config=$THYLACINE_POOL_BLKDEBUG,file.image.driver=file,file.image.filename=$POOL_IMG,cache=writeback"
        echo "==> run-vm: pool errors injected per $THYLACINE_POOL_BLKDEBUG" >&2
    fi
    pool_flags=(
        -drive "$pool_drive"
        -device "virtio-blk-device,drive=pool0,bus=virtio-mmio-bus.$POOL_SLOT"
    )
    # #101: say WHICH pool is being booted. run-vm does not produce the image,
    # so it cannot have the silent-re-bake defect -- but it is the last place
    # the choice is visible before a boot, and the CL-6 investigation burned
    # time on "which pool did those 40 boots actually use?". Size is a coarse
    # tell (64M bootstrap / 2560M goroot / 3072M clade / 5120M both), not a
    # verification -- build.sh verifies the payloads at bake time.
    echo "==> run-vm: pool $POOL_IMG ($(wc -c < "$POOL_IMG" | tr -d ' ') bytes)" >&2
else
    echo "==> run-vm: no pool image at $POOL_IMG -- booting without /srv/stratum-fs" >&2
fi

# The system's own disk (docs/SYSTEM-DISK-DESIGN.md): read-only, so that one file serves every machine
# that runs of it. A second stratumd serves it, and a daemon holds the page that its slot is in, eight
# slots, so it is not in the pool's. joey finds the slot in the word on the command line.
SYSTEM_IMG="${THYLACINE_SYSTEM_IMG:-$REPO_ROOT/build/fixtures/system.img}"
SYSTEM_SLOT=8
system_flags=()
if [[ -f "$SYSTEM_IMG" ]]; then
    system_flags=(
        -drive "if=none,id=system0,format=raw,file=$SYSTEM_IMG,readonly=on"
        -device "virtio-blk-device,drive=system0,bus=virtio-mmio-bus.$SYSTEM_SLOT"
    )
fi

# P4-Ja: virtio-net-device backing. QEMU's user-mode network (slirp)
# binds a host-side userspace TCP/UDP relay to a guest-visible NIC; no
# privilege needed (vs. -netdev tap which needs root + bridge config).
# The slirp gateway lives at 10.0.2.2; guest gets a DHCP-issued IP of
# 10.0.2.15; DNS at 10.0.2.3. The virtio-net-probe binary issues a
# broadcast ARP request "who-has 10.0.2.2 tell 10.0.2.15" purely to
# exercise the TX virtqueue path — it doesn't process the RX response.
#
# A network filter (-object filter-dump) is NOT installed by default;
# add via THYLACINE_NET_DUMP=path to capture frames for debugging.
#
# Slot assignment: the disks have slots by name, and QEMU virt gives each
# other virtio-mmio device the highest free one in the order of the command
# line: virtio-net 30, and those after it the next. The probe scans all 32
# slots, so the order is informational.
# NP-3 (M6): an OPTIONAL slirp guestfwd on net1 (netd's NIC -- the warden binds
# `virtio-pci:1` -> netd, which opens VirtioNetPci on net1). When THYLACINE_GUESTFWD
# is set, the guest's magic `10.0.2.100:7820` forwards to a HOST server on
# `127.0.0.1:$THYLACINE_GUESTFWD_HOSTPORT` (default 28099) -- the apples-to-apples
# NIC-path benchmark target (`tools/np3-bench.sh`). Unset (the standard boot/SMP
# gate): net1 is byte-identical, no forwarding rule.
#
# A CLOSED TARGET IS FATAL TO THE LAUNCH, not inert. This comment claimed the
# opposite until 2026-09-09 ("Inert without a host server (a closed target
# RSTs) ... a fast SKIP, never a hang") and that is measurably wrong: qemu
# connects to every guestfwd target EAGERLY at startup and refuses to run if any
# one is refused --
#   qemu-system-aarch64: -netdev user,id=net1,guestfwd=...:5642:
#     Failed to connect to '127.0.0.1:5642': Connection refused
#   ... Could not open guest forwarding device 'guestfwd.tcp.7822'
# np3-bench always starts all three servers before booting, so it never met the
# case its own comment described. The in-guest bounded-connect SKIP is real, but
# it can only protect a boot that HAPPENED.
#
# Hence THYLACINE_GUESTFWD_RULES: a caller that needs ONE forwarded endpoint
# (forage-npxf) asks for one, instead of having to stand up two unused listeners
# to satisfy a rule count it does not want. Default 3 keeps np3-bench's three
# metric lanes -- 7820/+1/+2 (rtt-echo / floor-delayed-echo / bw-sink) -> the
# host's 28099/+1/+2 -- one rule per metric so each gets its own host connection
# (a guestfwd rule maps to one connection; same-port dials coalesce).
#
# TWO CONSEQUENCES OF THE EAGER CONNECT, both measured, both worth knowing
# before reaching for a guestfwd:
#
#   1. The GUEST port is a rendezvous, not a private address. joey's NP-3 boot
#      probe dials 10.0.2.100:7820 expecting an ECHO server. Forwarding 7820 to
#      something that is not one does not make the probe skip -- it makes it
#      CONNECT and then wait for a reply that never comes, wedging the boot
#      before login. (Measured: pointing 7820 at a server that waits for a
#      40-byte handshake parked the boot at `netperf: NET-PERF NP-3` past 13
#      minutes.)
#   2. The host connection is opened AT LAUNCH, not when the guest dials -- so a
#      peer that expects to hear from its client promptly has already given up
#      by the time the guest boots. (Measured: npxf-server's 15 s handshake
#      timeout expires ~75 s before login; the guest's bytes then vanish into
#      the dead connection, with the client reporting a SUCCESSFUL 40-byte write
#      and the server reporting `read: Resource temporarily unavailable`.)
#
# For (2) there is no guestfwd setting that helps: use slirp's ordinary outbound
# path instead. **10.0.2.2 is the host** (TCP to it lands on the host's
# 127.0.0.1) and is dialled LAZILY, when the guest actually connects. That is
# what `tools/interactive/forage-npxf.exp` does, and what a real deployment
# would do anyway.
net1_opts="user,id=net1"
if [[ -n "${THYLACINE_GUESTFWD:-}" ]]; then
    gf_hostport="${THYLACINE_GUESTFWD_HOSTPORT:-28099}"
    gf_rules="${THYLACINE_GUESTFWD_RULES:-3}"
    for (( gf_i = 0; gf_i < gf_rules; gf_i++ )); do
        net1_opts="${net1_opts},guestfwd=tcp:10.0.2.100:$((7820 + gf_i))-tcp:127.0.0.1:$((gf_hostport + gf_i))"
    done
fi
# PCI interrupt verification topologies. Explicit high slots let all three
# resident interrupt users share INTA while unrelated devices auto-place.
# Two permutations detect authority/routing assumptions tied to slot order.
pci_net_addr=""; pci_gpu_addr=""; pci_sound_addr=""
case "${THYLACINE_PCI_LAYOUT:-default}" in
    default) ;;
    shared-a) pci_net_addr=",addr=0x9"; pci_gpu_addr=",addr=0xd"; pci_sound_addr=",addr=0x11" ;;
    shared-b) pci_net_addr=",addr=0x11"; pci_gpu_addr=",addr=0x9"; pci_sound_addr=",addr=0xd" ;;
    *) echo "THYLACINE_PCI_LAYOUT must be default, shared-a or shared-b" >&2; exit 1 ;;
esac
net_flags=()
if [[ "${THYLACINE_NO_NET:-0}" != "1" ]]; then
    net_flags=(
        -netdev "user,id=net0"
        -device "virtio-net-device,netdev=net0,mac=52:54:00:12:34:56"
        # pci-2: the virtio-net-pci NIC on its own page-aligned BAR (the #140
        # resolution). A SEPARATE slirp backend (net1) -- one -netdev binds one
        # device, and each user-mode net is its own 10.0.2.0/24 with its own
        # 10.0.2.2 gateway, so both ARP probes round-trip independently.
        # disable-legacy=on -> modern-only (device_id 0x1041, no legacy I/O BAR),
        # which the VirtioNetPci modern-common-cfg driver requires. netdev-pci-
        # test claims it (virtio_device_id=1); the warden-bound netdev-driver
        # claims the mmio net above (MENAGERIE 5d-3). The PCI function is not a
        # virtio-mmio slot (like rng-pci), so the mmio slot map below is unchanged.
        # romfile= -> no boot ROM: nothing here boots from the network, and a QEMU
        # without the file efi-virtio.rom, such as the Mac app's, would not start.
        -netdev "$net1_opts"
        -device "virtio-net-pci,netdev=net1,disable-legacy=on,mac=52:54:00:12:34:57,romfile=$pci_net_addr"
    )
fi
if [[ -n "${THYLACINE_NET_DUMP:-}" ]]; then
    net_flags+=(-object "filter-dump,id=netdump0,netdev=net0,file=$THYLACINE_NET_DUMP")
fi

# P4-K: virtio-keyboard-device on the MMIO transport, for the
# virtio-input probe. QEMU virt exposes a HID keyboard whose
# DeviceID=18 on the virtio bus; we don't actually consume events
# (would require -monitor send-key or QMP wiring on every CI run), but
# initializing it to DRIVER_OK + reading config-space + classifying via
# EV_BITS exercises a third VirtIO device class on the same composed
# substrate.
#
# Slot assignment: this -device sits AFTER net_flags in the exec
# invocation, so it has the slot below virtio-net's. The probe scans all
# 32 slots, so the order is informational. THYLACINE_NO_INPUT=1 disables
# for environments where the device isn't desired.
# G-3 adds virtio-keyboard-pci id=kbd-pci0: the RESIDENT compositor's input
# device. The G-1 co-page rule applies to input verbatim -- the MMIO keyboard
# slot shares the one page-exclusive 4-KiB slot page whose lifetime belongs
# to stratumd, so tapestryd (persistent) consumes events over its OWN PCI
# function; the MMIO device stays for the one-shot P4-K kernel-test probe
# (the exact gpu0/gpu-mmio0 split, applied to kbd). The warden's gather
# manifest confers BOTH graphics-path functions (GPU + keyboard) into
# tapestryd's one allowance.
# G-7c adds virtio-tablet-pci id=tab-pci0: the compositor's POINTER device
# (absolute coords -- right for QMP/VNC injection, which is positional).
# Same PCI-transport rationale as the keyboard; tapestryd's gather manifest
# (virtio-pci:18) collects the input functions, and its probe classifies
# them by the EV_BITS config query (order-independent).
# The relative-mouse arc adds virtio-mouse-pci id=mouse-pci0: the RELATIVE
# pointer (EV_REL deltas -- mouse-look). QEMU's input routing sends rel
# events to it uniquely (the tablet's handler masks BTN|ABS only; the
# wheel rides BTN), so an untargeted QMP `rel` injection is deterministic.
# Host frontends feed it only in relative/grabbed modes, and which mode a
# frontend is in is its console's: QEMU goes by the pointer device bound
# to the console, or with none bound by the one whose driver came up last
# (ui/input.c, qemu_input_is_absolute), which in a guest of ours is this
# mouse. Read that way cocoa turns relative once the guest's mouse is up
# (ui/cocoa.m asks qemu_input_is_absolute of its console), and holds the
# Mac's pointer from then if it is in the window already, or else from the
# next click in it; that has not been looked at in a cocoa window.
# tapestryd ALSO synthesizes rel deltas from consecutive abs motion, for a
# frontend that stays absolute.
# ORDERING IS LOAD-BEARING (mouse_flags expands AFTER gpu+rng, never
# here): qemu-virt PCI INTx has only FOUR shared lines ((slot+pin)%4)
# and KObj_IRQ is exclusive-per-INTID, so the IRQ-CLAIMING functions
# (the PCI NIC -> netd, the GPU -> tapestryd) must keep distinct lines.
# Inserting the mouse before the GPU shifted the GPU one slot onto the
# NIC's line (intid 35 -> 36) and its SYS_IRQ_CREATE failed on
# exclusivity. The input functions are POLL-MODE (no IRQ ever claimed),
# so the mouse can share any line -- it goes LAST.
input_flags=()
mouse_flags=()
if [[ "${THYLACINE_NO_INPUT:-0}" != "1" ]]; then
    input_flags=(
        -device "virtio-keyboard-device,id=kbd0"
        -device "virtio-keyboard-pci,id=kbd-pci0,disable-legacy=on"
        -device "virtio-tablet-pci,id=tab-pci0,disable-legacy=on"
    )
    mouse_flags=(
        -device "virtio-mouse-pci,id=mouse-pci0,disable-legacy=on"
    )
fi

# P4-L / G-1: TWO virtio-gpu devices, one per transport, one per
# consumer. Both work fully under -nographic (QEMU maintains the
# console surface for a bound scanout with no display backend --
# tools/screendump.sh captures either over QMP by qdev id).
#
#   - virtio-gpu-pci id=gpu0 (G-1; tapestryd since G-3): the RESIDENT
#     compositor's device. PCI because a persistent driver cannot claim
#     a shared virtio-mmio page: QEMU-virt packs all populated MMIO
#     slots into ONE 4-KiB page (stride 0x200) and userspace MMIO
#     claims are page-granular + exclusive, so the page belongs
#     temporally to the transient probes and then permanently to
#     stratumd (virtio-blk) -- a second persistent claimant starves the
#     disk (boot-fatal, measured at G-1). PCI BARs are per-function; no
#     co-residency. tapestryd owns scanout 0 for the life of the box;
#     its resident tapestry-demo client presents the P4-L 4-quadrant
#     pattern + live plasma, and tools/test.sh's pattern-persists gate
#     asserts it post-boot against THIS device (screendump -d gpu0).
#   - virtio-gpu-device id=gpu-mmio0 (P4-L): the one-shot /virtio-gpu
#     kernel-test probe's device (init handshake + the 2D scanout
#     pipeline over virtio-mmio). Its scanout legitimately dies at the
#     probe's reap (the RW-7 proc-death quiesce).
#
# MMIO slot assignment: the -device order puts gpu-mmio0 AFTER
# input_flags; with QEMU's reverse-creation slot allocation the MMIO
# gpu lands beside kbd/net/blk in the top slot page. gpu0 (PCI) takes
# the next free PCI slot alongside net1/rng_pci0. THYLACINE_NO_GPU=1
# disables both.
# THYLACINE_DISPLAY=console (DISPLAY-MODES.md mode 1) is serial-primary: it
# drops the whole GPU stack exactly as THYLACINE_NO_GPU=1 does, so the warden
# finds no virtio-pci:16, tapestryd never starts, and joey skips aurora. The
# guest learns it is console-primary from the thylacine.display=console bootarg
# appended below (aurora, absent here, is the thing that would silence serial).
gpu_flags=()
if [[ "${THYLACINE_NO_GPU:-0}" != "1" && "${THYLACINE_DISPLAY:-none}" != "console" ]]; then
    # THYLACINE_GPU_DEV overrides gpu0's device MODEL (default virtio-gpu-pci).
    # The Warp arc boots virtio-gpu-gl-pci on a Linux GL host (paired with
    # THYLACINE_DISPLAY=egl-headless -- the -gl models refuse to realise
    # without a GL-capable display backend). Same virtio device id (16), same
    # PCI function shape, so the guest driver claims it identically;
    # disable-legacy=on is valid on both (the -gl models are modern-only).
    gpu_dev="${THYLACINE_GPU_DEV:-virtio-gpu-pci}"
    # HiDPI (2026-09-08, the operator's retina look): THYLACINE_HIDPI=1 gives
    # gpu0 a 2560x1600 scanout (THYLACINE_GPU_RES=WxH sets any size) so a
    # cocoa window of 1280x800 POINTS on a 2x backing store shows one guest
    # pixel per physical pixel under zoom-to-fit -- the 1.0 framebuffer
    # upscaled 2x by the host was the "jittery" text. QEMU's EDID still
    # claims 100 DPI at any size, so the guest derives 100%: press Super+=
    # four times after login (Super+0 returns) and halcyond rasterizes at
    # 2.0 into the doubled pixels. Inert unless set.
    gpu_res=""
    if [[ -n "${THYLACINE_GPU_RES:-}" ]]; then
        gpu_res=",xres=${THYLACINE_GPU_RES%x*},yres=${THYLACINE_GPU_RES#*x}"
    elif [[ "${THYLACINE_HIDPI:-0}" != "0" ]]; then
        gpu_res=",xres=2560,yres=1600"
    fi
    gpu_flags=(
        -device "virtio-gpu-device,id=gpu-mmio0"
        -device "$gpu_dev,id=gpu0,disable-legacy=on$gpu_res$pci_gpu_addr"
    )
    # vnc/egl-headless display modes drop the vestigial MMIO gpu: a display
    # backend binds QemuConsole 0, and gpu-mmio0 (probe-only, driverless in
    # the resident boot) would squat it -- the client must land on gpu0's
    # head (the ls-gfx-live #31 leg). cocoa keeps the canonical device set
    # (its View menu switches consoles interactively).
    # Drop the vestigial MMIO gpu ONLY when a real display backend binds
    # QemuConsole 0 (vnc/egl-headless/dbus-gl/dbus/app, and gpu->cocoa): there
    # gpu0 must take console 0, and gpu-mmio0 would squat it. gpu-headless is -nographic
    # (NO backend), so QEMU only maintains a console surface for a BOUND scanout
    # -- keep gpu-mmio0 (exactly the default -nographic device set) or gpu0's
    # scanout gets no surface and aurora waits forever for its first present.
    if [[ "${THYLACINE_DISPLAY:-none}" == vnc:* || "${THYLACINE_DISPLAY:-none}" == "vnc-unix" || "${THYLACINE_DISPLAY:-none}" == "egl-headless" \
       || "${THYLACINE_DISPLAY:-none}" == "dbus-gl" || "${THYLACINE_DISPLAY:-none}" == "gpu" \
       || "${THYLACINE_DISPLAY:-none}" == "dbus" || "${THYLACINE_DISPLAY:-none}" == "app" ]]; then
        gpu_flags=(
            -device "$gpu_dev,id=gpu0,disable-legacy=on$gpu_res$pci_gpu_addr"
        )
    fi
    # The Mac app's posture binds the tablet to the display the app draws. The app addresses a
    # click to gpu0, and QEMU hands a console's own device all of an event, the place and the
    # button as one report; with the tablet bound to nothing the place goes to the tablet and
    # the button to the mouse (the handler taking BTN whose driver came up last), and QEMU hands
    # the mouse its report first: a guest can see the press before the move to its place. A bind
    # to a display that does not exist yet fails without a word, so here the tablet is declared
    # after gpu0: gpu0 is one PCI slot lower than in the other postures and the tablet one
    # higher (the NIC, the sound card and the GPU stay on three INTx lines). Only here, because
    # an unaddressed QMP `abs` finds no handler on a machine whose tablet is bound to a display,
    # and the gates inject unaddressed.
    if [[ "${THYLACINE_DISPLAY:-none}" == "app" && "${THYLACINE_NO_INPUT:-0}" != "1" ]]; then
        input_flags=(
            -device "virtio-keyboard-device,id=kbd0"
            -device "virtio-keyboard-pci,id=kbd-pci0,disable-legacy=on"
        )
        gpu_flags+=(-device "virtio-tablet-pci,id=tab-pci0,disable-legacy=on,display=gpu0,head=0")
    fi
fi
# The cocoa backend under HiDPI: zoom-to-fit maps the (doubled) guest
# scanout onto the window's points, nearest-neighbour so a 2x guest lands
# 1:1 on a 2x backing store instead of being resampled.
cocoa_display="cocoa"
if [[ "${THYLACINE_HIDPI:-0}" != "0" || -n "${THYLACINE_GPU_RES:-}" ]]; then
    cocoa_display="cocoa,zoom-to-fit=on,zoom-interpolation=off"
fi
# THYLACINE_FULLSCREEN=1: the cocoa window opens full-screen, so a scanout
# sized to the panel's physical pixels (THYLACINE_GPU_RES=2560x1664 on a
# 13" Air's 2560x1664 retina) lands 1:1 on the whole display instead of a
# window of half its points.
if [[ "${THYLACINE_FULLSCREEN:-0}" != "0" ]]; then
    cocoa_display="$cocoa_display,full-screen=on"
fi
# Under cocoa the guest's Super is the Mac's Cmd, and macOS takes several Cmd
# combos before any window sees them: Cmd+Tab (the app switcher), Cmd+H (Hide
# -- Halcyon's Super+H split), Cmd+Shift+Q (Log Out -- Halcyon's close). So
# the chord plane is unusable exactly where it collides. full-grab=on hands
# every key to the guest while the window has focus (operator-chosen
# 2026-09-16 over moving the chords off Super, which would have diverged from
# the kit's labels). macOS asks once for Accessibility permission for QEMU.
# THYLACINE_FULL_GRAB=0 opts out, for a session that needs Cmd+Tab back.
if [[ "${THYLACINE_FULL_GRAB:-1}" != "0" ]]; then
    cocoa_display="$cocoa_display,full-grab=on"
fi
# Halcyon supplies its own pointer through Lictor's cursor plane. Showing
# another host arrow would mask guest-pointer failures and duplicate it.
# The explicit override is useful only for diagnosing an older guest image.
if [[ "${THYLACINE_SHOW_CURSOR:-0}" != "0" ]]; then
    cocoa_display="$cocoa_display,show-cursor=on"
fi

# P4-K-events: QMP control socket for test-harness key injection.
# tools/test.sh polls the boot log for the userspace virtio-input
# probe's "AWAITING_QMP_KEY" sentinel and, upon match, connects to
# this socket and sends `send-key` for the target keycode. QEMU's
# virtio-keyboard-device translates that into eventq writes; the
# driver drains + validates.
#
# Disabled by THYLACINE_NO_QMP=1. The socket path lives under build/
# alongside other build artifacts; it's overwritten per run (server
# mode), so stale sockets from a previous run don't accumulate.
#
# TWO monitors, not one (#230). A QMP chardev in `server,nowait` mode serves
# ONE client at a time: while the key-injector holds the monitor for the whole
# boot (it connects at launch by design, #362), a second connect is REFUSED.
# That is invisible whenever the injector finishes early -- it sends its key on
# the AWAITING_QMP_KEY sentinel and exits -- and it bites the moment the
# sentinel never comes: the lean production shape does not build that probe, so
# the injector held the socket to teardown and the G-4 console gate failed with
# `ConnectionRefusedError`, reported as "the Aurora scanout did not verify".
# A gate blaming the renderer for a socket it could not open sends the reader to
# the wrong subsystem entirely.
#
# So the gate gets its own monitor. Ordering between the two consumers stops
# mattering, rather than being relied upon.
qmp_flags=()
if [[ "${THYLACINE_NO_QMP:-0}" != "1" ]]; then
    qmp_sock="${THYLACINE_QMP_SOCK:-$REPO_ROOT/build/qmp.sock}"
    qmp_sock2="${THYLACINE_QMP_SOCK2:-$REPO_ROOT/build/qmp-gate.sock}"
    mkdir -p "$(dirname "$qmp_sock")"
    rm -f "$qmp_sock" "$qmp_sock2"
    qmp_flags=(-qmp "unix:$qmp_sock,server,nowait"
               -qmp "unix:$qmp_sock2,server,nowait")
fi

# 9P host share — appears at /host inside the guest once the 9P client lands
# (P1-A: no client yet, so the QEMU virtfs entry is benign overhead). Per
# TOOLING.md §4 (the hot-reload mechanism). Default-on; --no-share disables.
if [[ "$no_share" != 1 && "${THYLACINE_NO_SHARE:-0}" != "1" ]]; then
    mkdir -p "$REPO_ROOT/share"
    share_flags=(
        -virtfs "local,path=$REPO_ROOT/share,mount_tag=host0,security_model=none,id=host0"
    )
fi

# Optional snapshot restore (Phase 5+; ignored if the QCOW2 backing isn't yet
# created). Placeholder for now — `tools/snapshot.sh save/restore` lands in
# a later sub-chunk.
if [[ -n "$snapshot" ]]; then
    echo "Snapshot restore not yet implemented (Phase 5+ deliverable)." >&2
fi

# Hardware-acceleration toggle. DEFAULT: HVF on a capable host (Apple Silicon
# with Hypervisor.framework), else TCG. This is the Lazarus M1 end-state -- HVF
# is the fast dev/test loop; TCG is the portable compat reference (PORTABILITY.md
# section 8). Auto-detection probes the host AND the qemu build, so the launcher
# still works on a non-Apple box (it falls back to TCG). Force either explicitly:
#   THYLACINE_ACCEL=hvf tools/run-vm.sh     # require HVF
#   THYLACINE_ACCEL=tcg tools/test.sh       # the full-emulation compat run
# Under HVF the guest sees the HOST CPU via -cpu host: Apple cores have
# LSE+PAC+BTI but NOT FEAT_RNG/RNDR, so the kernel CSPRNG seeds from the
# virtio-rng device (Lazarus W3) -- one software path on every target.

# Read once, then matched. `"$QEMU" -accel help | grep -q` is a race under pipefail:
# grep leaves at the first match, the writer dies of SIGPIPE, and an accelerator
# that is there reads as missing.
accels="$("$QEMU" -accel help 2>/dev/null || true)"
qemu_has() { grep -qw "$1" <<<"$accels"; }

detect_accel() {
    if [[ "$(uname -s)" == "Darwin" \
       && "$(sysctl -n kern.hv_support 2>/dev/null)" == "1" ]] \
       && qemu_has hvf; then
        echo hvf
    elif [[ "$(uname -sm)" == "Linux aarch64" && -r /dev/kvm && -w /dev/kvm ]] \
       && qemu_has kvm; then
        # ARM64 Linux hosts (thyla-pi): in-kernel GIC + -cpu host, same
        # probe shape as HVF -- host capability AND the qemu build's. The
        # arch match matters: -accel help lists COMPILED accels, so an x86
        # host with nested virt would otherwise pass this probe and fail
        # at qemu init (KVM cannot run a foreign-arch guest).
        echo kvm
    else
        echo tcg
    fi
}
accel="${THYLACINE_ACCEL:-$(detect_accel)}"

# Portability: a scenario (or the caller) may PIN an accel this host cannot
# provide -- the gfx/interactive .exp files pin `hvf` for the Apple-Silicon dev
# loop, which no Linux host has. Rather than die on `-accel hvf`, fall back to
# this host's native accel (detect_accel: kvm on an ARM64 Linux box like
# thyla-pi, else tcg) so an hvf-pinned scenario still runs -- under KVM on the
# Pi, the hardware-accel EQUIVALENT of the mac's HVF. A no-op where the pinned
# accel IS available (the mac keeps hvf: -accel help lists it). This lets the Pi
# serve as a QEMU offload host for the interactive E2Es when the mac is
# memory-starved. The -cpu/GIC case below re-derives from the final accel.
if ! qemu_has "$accel"; then
    native="$(detect_accel)"
    if [[ "$native" != "$accel" ]]; then
        echo "==> run-vm: accel '$accel' unavailable on this host; using '$native'" >&2
        accel="$native"
    fi
fi

# Display backend (the fbcon era: tapestryd + Aurora render the console on
# gpu0). Headless (-nographic) stays the default -- the CI/agent loop.
#   THYLACINE_DISPLAY=cocoa   the interactive window (switch the View menu
#                             to the virtio-gpu console; serial stays on
#                             this terminal)
#   THYLACINE_HIDPI=1        a 2560x1600 scanout shown 1:1 on a retina
#                             window (cocoa zoom-to-fit, no resampling);
#                             Super+= x4 after login for the 2.0 render.
#                             THYLACINE_GPU_RES=WxH for another size.
#   THYLACINE_FULLSCREEN=1   the cocoa window full-screen: with
#                             THYLACINE_GPU_RES at the panel's physical
#                             pixel size the guest fills the display 1:1.
#   THYLACINE_KEYMAP=<word>  the machine's keyboard layout: the name of a
#                             file of usr/lib/keymap, or mac (the default).
#   THYLACINE_SCALE=<pct>    declare the display scale to the guest
#                             (thylacine.scale=<pct> on the cmdline; the
#                             compositor boots at it instead of deriving
#                             100 from QEMU's DPI-less EDID). HIDPI=1
#                             implies 200.
#                             Pair both with THYLACINE_DISPLAY=gpu, not
#                             cocoa: gpu is the production posture (gpu0
#                             ALONE binds QemuConsole 0, the window opens
#                             on it); cocoa keeps the vestigial gpu-mmio0
#                             and opens on it, one View-menu switch away.
#   (Every mode passes -parallel none: QEMU's virt machine otherwise mints
#   a device-less `parallel0` virtual console that clutters the View menu.)
#   THYLACINE_DISPLAY=vnc:N   serve the gpu0 console on 127.0.0.1:590N
#                             (headless live-display; the ls-gfx-live #31
#                             leg -- gpu-mmio0 is dropped so gpu0 binds
#                             QemuConsole 0, see gpu_flags above)
#   THYLACINE_DISPLAY=app     the Mac app's display (docs/MAC-RUNNER.md 4.2):
#                             QEMU opens no window; the app attaches over
#                             a QMP socket and draws gpu0 itself. The gpu
#                             deployment, so serial goes quiet after boot.
#                             The app keeps the monitor it attaches through
#                             for as long as it runs, and a monitor serves
#                             one client at a time: attach it to
#                             build/qmp-gate.sock, and the tools' default,
#                             build/qmp.sock, stays theirs.
#   THYLACINE_DISPLAY=dbus    the same display with serial left live, for a
#                             test that logs in over serial and looks at
#                             the picture through a D-Bus client. The
#                             tablet is bound to nothing here, as in every
#                             posture but app: a run that tries the app's
#                             pointer uses app.
case "${THYLACINE_DISPLAY:-none}" in
    none)  display_flags=(-nographic) ;;
    # DISPLAY-MODES.md the two production postures. console (mode 1): serial is
    # the sole console, GPU dropped above, -nographic. gpu (mode 1a): aurora
    # owns a real window (cocoa on this host) and silences serial (1b) once it
    # reads thylacine.display=gpu. Bare cocoa/vnc/egl-headless/dbus-gl stay
    # testing-hybrid (serial LIVE, no bootarg) -- ls-gfx-live.exp logs in and
    # sweeps desync diagnostics over serial under vnc, so those must not silence.
    console) display_flags=(-nographic) ;;
    gpu)   display_flags=(-display "$cocoa_display") ;;
    # gpu-headless: gpu DEPLOYMENT (GPU present, aurora primary, serial silenced
    # by 1b) on a HEADLESS backend -- QEMU maintains the scanout surface under
    # -nographic (see the gpu_flags note), so aurora runs + screendump captures
    # it, and the serial-silence is assertable on -serial. The CI/E2E shape of
    # mode 1a; cocoa is the operator-facing one.
    gpu-headless) display_flags=(-nographic) ;;
    cocoa) display_flags=(-display "$cocoa_display") ;;
    vnc-unix)
        if [[ -z "${THYLACINE_VNC_SOCKET:-}" ]]; then
            echo "run-vm.sh: vnc-unix requires THYLACINE_VNC_SOCKET" >&2
            exit 2
        fi
        display_flags=(-display "vnc=unix:$THYLACINE_VNC_SOCKET")
        ;;
    vnc:*) display_flags=(-display "vnc=127.0.0.1:${THYLACINE_DISPLAY#vnc:}") ;;
    # Headless GL for the Warp arc: needs a Linux host with an openable DRM
    # render node (docs/GPU-HOST-SETUP.md; tools/gl-host-probe.sh rung 6 is
    # the substrate witness). Serial stays on -serial below -- only
    # `none` implies -nographic.
    egl-headless)
        display_flags=(-display egl-headless)
        # QEMU 10's QMP screendump refuses GL texture scanout. EGL readback
        # still feeds 2D listeners: an explicitly requested private Unix VNC
        # socket gives the visual test harness the actual displayed pixels.
        if [[ -n "${THYLACINE_EGL_VNC_SOCKET:-}" ]]; then
            display_flags+=(-vnc "unix:$THYLACINE_EGL_VNC_SOCKET")
        fi
        ;;
    # Headless GL WITHOUT the display readback (Warp-C C-4): the dbus display
    # in peer-to-peer mode with no listener attached gives the -gl models the
    # same render-node EGL context egl-headless does, but a RESOURCE_FLUSH
    # then updates nobody -- egl-headless's flush is a full-frame
    # glReadPixels into the console surface on every flush (measured 11-17 ms
    # of every frame on thyla-pi/V3D, GPU-DESIGN 4.5.12), which is a cost of
    # the INSTRUMENT, not of the guest. Nothing can look at this display
    # (no screendump, no VNC): it is the lane for measuring the guest's own
    # present costs, and only that.
    dbus-gl) display_flags=(-display dbus,p2p=on,gl=on) ;;
    # The 2D D-Bus display a client attaches to (the Mac app, or a probe): QMP
    # `getfd` + `add_client` hand it one end of a socket pair, and it registers
    # a listener on console 0. No GL, so the scanout is the guest's 2D resource
    # and QMP screendump still reads it. `dbus` is testing-hybrid; `app` is the
    # gpu deployment (the token below) on the same backend.
    # With a -gl model the display needs OpenGL too, and then nothing reads the scanout but the
    # client; on a Mac that is ANGLE in the app's own QEMU (THYLACINE_QEMU), which has ES only.
    dbus|app)
        display_flags=(-display dbus,p2p=on)
        case "${THYLACINE_GPU_DEV:-}" in
            *-gl|*-gl-*)
                if [[ "$(uname -s)" == Darwin ]]; then
                    display_flags=(-display dbus,p2p=on,gl=es)
                else
                    display_flags=(-display dbus,p2p=on,gl=on)
                fi ;;
        esac ;;
    *)     echo "run-vm.sh: unknown THYLACINE_DISPLAY='${THYLACINE_DISPLAY}' (none|console|gpu|gpu-headless|cocoa|vnc:N|vnc-unix|egl-headless|dbus-gl|dbus|app)" >&2
           exit 2 ;;
esac

# -cpu model + GIC version default off the chosen accel. HVF gets -cpu host +
# GICv2, the configuration its scenario fleet was measured on (Lazarus W2);
# THYLACINE_GIC=3 works under HVF too, QEMU's emulated GICv3 and ITS included,
# and is what QEMU 11.1's in-kernel HVF irqchip requires. KVM
# (Linux hosts, e.g. thyla-pi) wants -cpu host + gic-version=host so the guest
# GIC is the in-kernel one matching the silicon (GIC-400 = v2 on BCM2711 -- the
# kernel autodetects v2-vs-v3 from DTB either way). TCG wants -cpu max (full
# ISA incl. RNDR) + GICv3. THYLACINE_CPU / THYLACINE_GIC override.
case "$accel" in
    hvf) cpu="${THYLACINE_CPU:-host}"; gicv="${THYLACINE_GIC:-2}" ;;
    kvm) cpu="${THYLACINE_CPU:-host}"; gicv="${THYLACINE_GIC:-host}" ;;
    *)   cpu="${THYLACINE_CPU:-max}";  gicv="${THYLACINE_GIC:-3}" ;;
esac
# THYLACINE_EL2=1 (tcg) enters the kernel at EL2, as the firmware of a board does.
el2_opt=""
[[ "${THYLACINE_EL2:-}" != 1 ]] || el2_opt=",virtualization=on"
# Explicit controller-absence fixture: preserve QEMU's default unless requested.
# With GICv3 and ITS off, drivers must fall back to function-bound shared INTx.
its_machine_opt=""
case "${THYLACINE_ITS:-auto}" in
    auto) ;;
    on|off) its_machine_opt=",its=$THYLACINE_ITS" ;;
    *) echo "THYLACINE_ITS must be auto, on or off" >&2; exit 1 ;;
esac
echo "==> qemu: accel=$accel cpu=$cpu gic=v$gicv smp=$cpus its=${THYLACINE_ITS:-auto}" >&2

# task #70: QEMU TCG programs DBGWVR/DBGWCR but never raises EC 0x34, and a guest
# thread that touches a watched page then spins inside the emulator's retry of that
# one instruction -- it takes no timer IRQ, so it never reaches the EL0-return tail
# and CANNOT be killed. Under TCG's round-robin that wedged vCPU starves the guest
# and the boot never finishes. The kernel is correct here (the same encoding fires
# on real silicon under HVF), so the only safe move is to not arm a watchpoint at
# all on this substrate. Advertise that via the DTB: QEMU turns -append into
# /chosen/bootargs, which the guest reads back through the /hw FDT mount -- no
# kernel cmdline parser required. Absence of the token means "watchpoints work",
# so every other substrate keeps the hard assertion.
#
# #102: `thylacine.nostorm` rides the SAME channel. The CL-5 build storm
# (usr/joey clade_storm_gate) runs pre-login on any clade-baked pool, which
# costs 266-301 s per boot under TCG against LS-CI's 300 s login budget -- so
# a pool minted for the GL/clade gate made every interactive scenario fail by
# timeout with a perfectly healthy guest. Opting out removes the mismatch
# rather than merely detecting it: one pool now serves both gates. The storm
# still runs unconditionally on the normal boot (tools/test.sh), which is
# where the CL-5 charter proof lives, so the proof is not weakened -- it just
# stops being repeated 32 times by a harness that is not testing it.
#
# TOKENS COMPOSE. This array is built up, never assigned: `append_flags=(...)`
# would silently DROP nowatchpoint the moment a second token was added, and
# re-wedge #70 under TCG.
append_tokens=()
# This script is the QEMU development/recovery launcher. Real boot firmware
# gets no serial authorization without this explicit token. Set the knob to 0
# to exercise the production graphical-only posture (including in CI).
if [[ "${THYLACINE_SERIAL_SAK:-1}" == "1" ]]; then
    append_tokens+=("thylacine.serial-sak=1")
fi

if [[ "$accel" == "tcg" ]]; then
    append_tokens+=("thylacine.nowatchpoint")
fi
# Compared to "1", not tested with -n: `-n` is TRUE for the string "0", so
# THYLACINE_NOSTORM=0 would still emit the token and the documented way to turn
# this OFF would be dead on arrival. Same convention as THYLACINE_NO_NET.
if [[ "${THYLACINE_NOSTORM:-0}" == "1" ]]; then
    append_tokens+=("thylacine.nostorm")
fi
# Every page that says it is clean is read before the kernel believes it, for the whole run and not
# for the suite alone (a kernel with tests; mm/phys.h). The time a gate takes is another with it.
if [[ "${THYLACINE_DOUBT_CLEAN:-0}" == "1" ]]; then
    append_tokens+=("thylacine.doubt-clean")
fi
# How many seconds a change waits at most before the pool is saved (docs/POWER-DESIGN.md 10);
# 0 is never by the clock. Emitted only when set, so the guest has its own 5 else.
if [[ -n "${THYLACINE_COMMIT_INTERVAL:-}" ]]; then
    append_tokens+=("thylacine.commit-interval=${THYLACINE_COMMIT_INTERVAL}")
fi
# N-2a-2 (docs/NOCTURNE.md section 6.5): run the SDL audio backend witness
# (/sdl-audio-probe) INSTEAD of the N-1 nocturne-probe, so the wav capture is a
# clean SDL tone (the chord verdict forbids a second tone in one capture). Same
# "1" convention as THYLACINE_NOSTORM. tools/test-sdl-audio.sh sets it.
if [[ "${THYLACINE_SDLAUDIO:-0}" == "1" ]]; then
    append_tokens+=("thylacine.sdlaudio")
fi
# N-2a-3: no boot-time audio probe at all, so a wav capture carries ONLY what
# the session plays (the game-audio witness, tools/test-game-audio.sh).
if [[ "${THYLACINE_NOAUDIOPROBE:-0}" == "1" ]]; then
    append_tokens+=("thylacine.noaudioprobe")
fi
# N-2b-1: the zero-copy ring substrate witness (tools/test-ring-voice.sh runs
# /ring-voice-probe -- map a voice's Weft ring + validate the geometry, no audio).
# Gated off by default so ordinary boots and the other gates are unaffected.
if [[ "${THYLACINE_RINGPROBE:-0}" == "1" ]]; then
    append_tokens+=("thylacine.ringprobe")
fi
# N-3a-2: the sink-volume gate witness (tools/test-nocturne-volume.sh runs
# /nocturne-vol-probe -- the Plan 9 volume(3) grammar round-trip over a direct
# /srv/nocturne conn, a SYSTEM write ACCEPTED, and a user-principal write
# REFUSED). No wav capture; gated off by default.
if [[ "${THYLACINE_VOLPROBE:-0}" == "1" ]]; then
    append_tokens+=("thylacine.volprobe")
fi
# N-3c-1: the sink-tap (capture) authority witness (tools/test-nocturne-tap.sh
# runs /nocturne-tap-probe -- a SYSTEM reader captures a played tone on
# /srv/nocturne-ctl/tap, a mount /dev/nocturne/audio READ is refused, and a
# user-principal tap open is denied). No wav capture (the tap reads the software
# mirror, not the device); gated off by default.
if [[ "${THYLACINE_TAPPROBE:-0}" == "1" ]]; then
    append_tokens+=("thylacine.tapprobe")
fi
# N-3c-2: the device-capture (source) authority witness
# (tools/test-nocturne-capture.sh runs /nocturne-capture-probe -- a SYSTEM reader
# opens /srv/nocturne-ctl/source, the driver's periods-captured CLIMBS [the
# deterministic COUNT; content is silence under audiodev=none], a second open is
# EBUSY, the source is ABSENT on the shared mount, and a user-principal open is
# DENIED). Needs a SECOND virtio-snd stream (the capture stream), so it forces
# streams=2 in the device line below. Gated off by default.
if [[ "${THYLACINE_CAPTUREPROBE:-0}" == "1" ]]; then
    append_tokens+=("thylacine.captureprobe")
fi
# I-47 slice 1b (docs/HALCYON.md 14.7): the inline-image render-path witness.
# halcyond (the console renderer) injects a baked raster into the transcript so
# a boot proves Item::Image -> cartoon Op::Image on the REAL scanout, before the
# out-of-band channel (slice 3) or the decoder (slice 2) exist -- the de-risk
# the host layout/cartoon tests cannot do. Same "1" convention as the probes
# above; screendump the result (tools/screendump.sh). Gated off by default.
if [[ "${THYLACINE_VIEWTEST:-0}" == "1" ]]; then
    append_tokens+=("thylacine.viewtest")
fi
# Test lever (ls-gpu-dead): a test-mode tapestryd arms lictor to latch the GPU
# engine dead when a 97x89 surface retires, the state a command that missed
# its synchronous deadline leaves. Gated off by default.
if [[ "${THYLACINE_TEST_LATCH_DEAD:-0}" == "1" ]]; then
    append_tokens+=("thylacine.test-latch-dead")
fi
# Test lever (ls-graphical-sak-chained): a test-mode tapestryd has lictor make the
# next two trusted takeovers wait twice in series. Gated off by default.
if [[ "${THYLACINE_TEST_LATCH_CHAINED:-0}" == "1" ]]; then
    append_tokens+=("thylacine.test-latch-chained")
fi
# Test lever (ls-graphical-sak-blank): a test-mode tapestryd has lictor refuse the next
# trusted episode's rebind of its frame, so the seat returns to a blank output. Gated off
# by default.
if [[ "${THYLACINE_TEST_LATCH_RESTORE:-0}" == "1" ]]; then
    append_tokens+=("thylacine.test-latch-restore")
fi
# Test lever (ls-gfx-card-lost and two more): a test-mode Lictor with no card's
# notice makes itself one and ends it THYLACINE_TEST_CARD_LOSS_AFTER seconds (1 to 300) behind
# its start, as if both disks were gone. Gated off by default.
if [[ "${THYLACINE_TEST_CARD_LOSS_AFTER:-0}" != "0" ]]; then
    append_tokens+=("thylacine.test-card-loss-after=${THYLACINE_TEST_CARD_LOSS_AFTER}")
fi
# Test lever (ls-gpu-stall): a test-mode Lictor stalls its engine for as long as
# `warp-prove stall MS` asks. Gated off by default.
if [[ "${THYLACINE_TEST_STALL_FOR:-0}" == "1" ]]; then
    append_tokens+=("thylacine.test-stall-for")
fi
# Test lever (tools/warp/warp-pair-restart.exp): a test-mode tapestryd ends before it
# serves while the device offers Vulkan. Gated off by default.
if [[ "${THYLACINE_TEST_BRINGUP_DEATH:-0}" == "1" ]]; then
    append_tokens+=("thylacine.test-bringup-death")
fi
# Test lever (ls-gpu-sever): a test-mode tapestryd loses its own transport to
# lictor at the create of a 61x53 surface, so its GPU client latches failed with
# no news from the broker. Gated off by default.
# =boot (ls-gpu-sever-boot) also has a probes build's joey make that create just
# before its boot check of the compositor; =away (ls-gpu-sever-away) also has it skip
# that check, so the console renderer starts while the compositor is away.
# =late (ls-gpu-gap-late) also has a test-mode Lictor meet a device that answers every
# command of the gap past its deadline.
case "${THYLACINE_TEST_GPU_SEVER:-0}" in
    1)    append_tokens+=("thylacine.test-gpu-sever") ;;
    boot) append_tokens+=("thylacine.test-gpu-sever" "thylacine.test-boot-sever") ;;
    away) append_tokens+=("thylacine.test-gpu-sever" "thylacine.test-boot-sever" "thylacine.test-boot-away") ;;
    late) append_tokens+=("thylacine.test-gpu-sever" "thylacine.test-gap-late") ;;
esac
# Test lever (ls-gpu-set-aside): a test-mode Lictor takes one free of its first retire of a
# gone compositor's objects as refused by the device. Gated off by default.
if [[ "${THYLACINE_TEST_SET_ASIDE:-0}" == "1" ]]; then
    append_tokens+=("thylacine.test-set-aside")
fi
# Test lever (ls-graphical-keys-deaf): a test-mode Lictor switches off the interrupts of
# its input devices as its input thread starts. Gated off by default.
if [[ "${THYLACINE_TEST_DEAF_INPUT:-0}" == "1" ]]; then
    append_tokens+=("thylacine.test-deaf-input")
fi

# Test lever (net-again-boot): a probes build's joey kills netd just before it opens /srv/net
# for the mount at /net. Gated off by default.
if [[ "${THYLACINE_TEST_NET_AWAY:-0}" == "1" ]]; then
    append_tokens+=("thylacine.test-net-away")
fi
# Test lever (ls-graphical-sak-client-death): a test-mode tapestryd dies, saying nothing,
# in the boot's first trusted episode. Gated off by default.
if [[ "${THYLACINE_TEST_EPISODE_DEATH:-0}" == "1" ]]; then
    append_tokens+=("thylacine.test-episode-death")
fi
# Test levers: a test-mode halcyond holds session start at each window a chord can
# land in (ls-graphical-sak-start), or fails with its first Join unread
# (ls-graphical-sak-unread). Gated off by default.
if [[ "${THYLACINE_TEST_SEAT_START:-0}" == "1" ]]; then
    append_tokens+=("thylacine.test-seat-start")
fi
if [[ "${THYLACINE_TEST_SEAT_UNREAD:-0}" == "1" ]]; then
    append_tokens+=("thylacine.test-seat-unread")
fi
# DISPLAY-MODES.md the display-mode signal. The kernel has no cmdline parser;
# the guest reads this back through /hw/chosen/bootargs (aurora, joey). Only the
# two EXPLICIT production values emit it -- the testing-hybrid backends
# (cocoa/vnc/egl-headless/dbus-gl/dbus) and the -nographic default stay tokenless so
# serial keeps flowing and no existing gate churns. Substring-matched by both
# readers, so the full key=value token discriminates console from gpu.
case "${THYLACINE_DISPLAY:-none}" in
    console)            append_tokens+=("thylacine.display=console") ;;
    gpu|gpu-headless|app) append_tokens+=("thylacine.display=gpu") ;;
esac
# HALCYON-SCALE 3 (SC-5): the platform's scale declaration. QEMU's synthetic
# EDID claims 100 DPI at any size (the guest of a cocoa window is told no
# physical size at its start; virtio-gpu has no DPI property), so a HiDPI
# scanout derived 100 and cost four chords
# per boot. THYLACINE_SCALE=<pct> declares it (tapestryd reads the token at
# boot; one of 100/125/150/175/200, anything else is said and ignored);
# THYLACINE_HIDPI=1 implies 200 unless THYLACINE_SCALE says otherwise.
# Emitted only when set, so every gate at 1.0 stays tokenless.
scale_decl="${THYLACINE_SCALE:-}"
if [[ -z "$scale_decl" && "${THYLACINE_HIDPI:-0}" != "0" ]]; then
    scale_decl=200
fi
if [[ -n "$scale_decl" ]]; then
    append_tokens+=("thylacine.scale=${scale_decl}")
fi
# TAPESTRY 18.4: the keyboard layout of this machine for whoever has chosen none, by the
# last such word. `mac` also says that there is a Mac to ask for one.
if [[ -n "${THYLACINE_MAC_LINE:-}" ]]; then
    append_tokens+=("thylacine.keymap=mac")
fi
if [[ -n "${THYLACINE_KEYMAP:-}" ]]; then
    append_tokens+=("thylacine.keymap=${THYLACINE_KEYMAP}")
fi

# Nocturne N-1 (docs/NOCTURNE.md section 4.3): the virtio-sound function
# (virtio device id 25 -> the warden's `virtio-pci:25` bind -> nocturned).
# PRESENT ON EVERY BOOT so the driver path rides the boot-probe ladder; the
# HOST BACKEND is the switch:
#   THYLACINE_AUDIODEV=none      (default) no host sound; the guest still plays
#   THYLACINE_AUDIODEV=wav       capture what the guest played into
#                                THYLACINE_AUDIO_WAV (default build/audio-capture.wav)
#                                -- the deterministic gate witness. PLAYBACK-ONLY
#                                (QEMU's wav backend has no capture voice), so
#                                the device is declared with one stream.
#   THYLACINE_AUDIODEV=coreaudio the mac's speakers (a human listening)
#   THYLACINE_AUDIODEV=pipewire  thyla-pi's PipeWire -> HDMI (pa/alsa/sdl/dbus
#                                pass through likewise)
#   THYLACINE_NO_AUDIO=1         no device at all: the warden finds no
#                                virtio-pci:25, joey logs "/srv/nocturne absent"
# ORDER IS LOAD-BEARING (the INTx rule above): this function CLAIMS a line
# (nocturned irq-waits on it), so it sits after gpu0 + rng_pci0 -- the next PCI
# slot -- and before the poll-mode mouse. The guest's "nocturned: ... intid=N"
# line witnesses the line it got; an exclusivity clash with the NIC or the GPU
# fails the IRQ claim loudly at probe.
audio_flags=()
if [[ "${THYLACINE_NO_AUDIO:-0}" != "1" ]]; then
    audiodev="${THYLACINE_AUDIODEV:-none}"
    case "$audiodev" in
        none)
            audio_flags=(-audiodev "none,id=snd0") ;;
        wav)
            audio_wav="${THYLACINE_AUDIO_WAV:-$REPO_ROOT/build/audio-capture.wav}"
            audio_flags=(-audiodev "wav,id=snd0,path=$audio_wav,out.fixed-settings=on,out.frequency=48000,out.channels=2,out.format=s16") ;;
        coreaudio|pipewire|pa|alsa|sdl|dbus|oss|jack)
            audio_flags=(-audiodev "$audiodev,id=snd0") ;;
        *)
            echo "run-vm.sh: unknown THYLACINE_AUDIODEV '$audiodev' (none|wav|coreaudio|pipewire|pa|alsa|sdl|dbus|oss|jack)" >&2
            exit 2 ;;
    esac
    # streams default 1 (playback-only, N-1). The capture witness (N-3c-2) needs a
    # SECOND stream (QEMU exposes stream 1 as D_INPUT at streams=2); force it there.
    snd_streams="${THYLACINE_SND_STREAMS:-1}"
    if [[ "${THYLACINE_CAPTUREPROBE:-0}" == "1" ]]; then
        snd_streams=2
    fi
    audio_flags+=(-device "virtio-sound-pci,id=snd-pci0,audiodev=snd0,streams=$snd_streams,disable-legacy=on$pci_sound_addr")
fi

# THYLACINE_MAC_LINE=<socket path>: the line to the Mac (docs/MAC-RUNNER.md 4.4). A virtio
# console function whose one port, org.thylacine.mac, is a unix socket QEMU listens on (one
# client at a time, taken again after a disconnect); the Mac app, or tools/mac-app-fake.py,
# connects to it. The guest's usr/virtio-serial posts /srv/mac. Launched after every other
# PCI function, so it moves none of their slots.
mac_flags=()
if [[ -n "${THYLACINE_MAC_LINE:-}" ]]; then
    case "$THYLACINE_MAC_LINE" in
        *,*) echo "run-vm.sh: THYLACINE_MAC_LINE cannot hold a comma, QEMU's option separator: '$THYLACINE_MAC_LINE'" >&2
             exit 2 ;;
    esac
    mac_flags=(-chardev "socket,id=mac,path=$THYLACINE_MAC_LINE,server=on,wait=off"
               -device "virtio-serial-pci,id=mac-pci0,max_ports=2,disable-legacy=on"
               -device "virtserialport,chardev=mac,name=org.thylacine.mac,nr=1")
fi

# THYLACINE_QEMU_EXTRA: whitespace-separated arguments appended verbatim, for a
# caller that cannot reach this script's own argv (the interactive gates spawn
# it with a fixed command line). The diagnostic lever: e.g.
#   THYLACINE_QEMU_EXTRA="-trace virtio_gpu_cmd_set_scanout -D build/qemu-trace.log"
if [[ -n "${THYLACINE_QEMU_EXTRA:-}" ]]; then
    read -r -a _env_extra <<< "$THYLACINE_QEMU_EXTRA"
    extra_qemu_args+=("${_env_extra[@]}")
fi

# What this boot attached, declared to the kernel as bootargs words, one per
# instance (vote 17). QEMU's virt machine always has 32 virtio-mmio slots and an
# empty one reads DeviceID 0, and a PCI scan or a DTB read can miss a device the
# same way, so only the launcher knows what it asked for: a kernel test FAILS
# when what it needs was declared and is absent, or is present undeclared, and
# skips (counted) when it was not declared. Derived from every -device and
# -virtfs argument QEMU is given, extras included, so it cannot drift from them:
# thylacine.virtio-<kind> per virtio-mmio device and thylacine.virtio-pci-<kind>
# per virtio PCI function, where the kind names the virtio DeviceID, not the
# model (keyboard, mouse, tablet, multitouch and input-host are input; gpu-gl
# and gpu-rutabaga are gpu), and -virtfs is the virtio-9p PCI function it makes.
# QEMU also makes devices from -drive (unless if=none or if=pflash), -hd[a-d],
# -cdrom, -nic and -net, and takes a -device as JSON or with driver= after
# another key; the extras may use none of these, since the walk could not
# declare what they attach.
_prev=
for _arg in ${extra_qemu_args[@]+"${extra_qemu_args[@]}"}; do
    _implicit=
    case "${_prev#-}" in
        -drive|drive)
            case ",$_arg," in *,if=none,*|*,if=pflash,*) ;; *) _implicit=1 ;; esac ;;
        -hd[a-d]|hd[a-d]|-cdrom|cdrom) _implicit=1 ;;
        -nic|nic|-net|net) [[ "$_arg" == none ]] || _implicit=1 ;;
        -device|device)
            _spec=${_arg%%,*}
            [[ "$_arg" != \{* && ( "$_spec" != *=* || "$_spec" == driver=* ) ]] || _implicit=1 ;;
    esac
    if [[ -n "$_implicit" ]]; then
        echo "run-vm.sh: '$_prev $_arg' attaches a device the launcher cannot declare;" \
             "attach it with -device (a -drive if=none or -netdev backend beside it)" >&2
        exit 2
    fi
    _prev=$_arg
done
# THYLACINE_NO_RNG=1 attaches neither: on a CPU without RNDR (HVF, -cpu
# cortex-a72) the kernel then has no strong entropy and refuses userspace
# (vote 18; tools/test-fault.sh no_entropy). Like THYLACINE_NO_GPU, it moves
# every PCI function after rng_pci0 up a slot (audio, the mouse, the share,
# any extra). That puts the sound function on the NIC's INTx line (slot 5),
# which matters only where INTx is used (THYLACINE_ITS=off): there, add
# THYLACINE_NO_AUDIO=1.
rng_flags=()
if [[ "${THYLACINE_NO_RNG:-0}" != "1" ]]; then
    rng_flags=(-device virtio-rng-device,id=rng0 -device virtio-rng-pci,id=rng_pci0)
fi
_prev=
for _arg in ${pool_flags[@]+"${pool_flags[@]}"} ${system_flags[@]+"${system_flags[@]}"} ${disk_flags[@]+"${disk_flags[@]}"} \
            ${net_flags[@]+"${net_flags[@]}"} ${input_flags[@]+"${input_flags[@]}"} \
            ${gpu_flags[@]+"${gpu_flags[@]}"} ${rng_flags[@]+"${rng_flags[@]}"} ${audio_flags[@]+"${audio_flags[@]}"} \
            ${mouse_flags[@]+"${mouse_flags[@]}"} ${display_flags[@]+"${display_flags[@]}"} \
            ${share_flags[@]+"${share_flags[@]}"} ${mac_flags[@]+"${mac_flags[@]}"} ${extra_qemu_args[@]+"${extra_qemu_args[@]}"}; do
    if [[ "$_prev" == -device || "$_prev" == --device ]]; then
        _spec=${_arg%%,*}
        _spec=${_spec#driver=}
        _spec=${_spec%-non-transitional}
        _spec=${_spec%-transitional}
        case "$_spec" in
            virtio-*-device) _bus=; _kind=${_spec#virtio-}; _kind=${_kind%-device} ;;
            virtio-*-pci)    _bus=pci-; _kind=${_spec#virtio-}; _kind=${_kind%-pci} ;;
            *)               _kind= ;;
        esac
        case "$_kind" in
            keyboard|mouse|tablet|multitouch|input-host) _kind=input ;;
            gpu-gl|gpu-rutabaga) _kind=gpu ;;
        esac
        [[ -z "$_kind" ]] || append_tokens+=("thylacine.virtio-$_bus$_kind")
    elif [[ "$_prev" == -virtfs || "$_prev" == --virtfs ]]; then
        append_tokens+=("thylacine.virtio-pci-9p")
    fi
    _prev=$_arg
done
if [[ "$cpus" =~ ^[0-9]+$ ]] && (( cpus >= 2 )); then
    append_tokens+=("thylacine.smp")
fi
(( ${#pool_flags[@]} == 0 )) || append_tokens+=("thylacine.pool-disk=$POOL_SLOT")
(( ${#system_flags[@]} == 0 )) || append_tokens+=("thylacine.system-disk=$SYSTEM_SLOT")
# An MSI controller, when the launcher can know the machine has one: GICv2
# always carries a v2m frame, and GICv3 under TCG an ITS unless its=off. Under
# hvf with its=auto a GICv3 machine has one either way: QEMU's own GICv3 brings
# the ITS, and Apple's in-kernel one (QEMU 11.1), which has no ITS, makes the
# machine add the v2m frame. Under KVM, and under hvf with its=on, the ITS
# depends on what the host supports, which the launcher cannot see, so nothing
# is declared and the MSI tests do not require it.
case "$gicv:${THYLACINE_ITS:-auto}:$accel" in
    2:*|3:on:tcg|3:auto:tcg|3:auto:hvf) append_tokens+=("thylacine.msi") ;;
esac
append_flags=()
if (( ${#append_tokens[@]} > 0 )); then
    append_flags=(-append "${append_tokens[*]}")
fi

# Canonical QEMU flags per TOOLING.md §3.
#
# The guest MMIO drivers require VirtIO 1.0 (transport version 2).
# QEMU builds can default to legacy transport; pin the device contract on
# every host instead of relying on a distributor-specific default.
# QEMU 11.1 moved HVF's default irqchip into the host kernel (Apple's vGIC,
# GICv3 only) and refuses a GICv2 machine there. The userspace irqchip still
# offers v2, and only the -accel spelling can ask for it -- it cannot be
# combined with the machine's accel=. Older QEMU keeps the accel= spelling.
# Asked here, after every refusal above, so a refused launch never runs QEMU.
machine_accel=",accel=$accel"
accel_flags=()
if [[ "$accel" == hvf && "$gicv" == 2 ]]; then
    read -r qemu_major qemu_minor <<< "$("$QEMU" --version 2>/dev/null \
        | sed -n 's/^QEMU emulator version \([0-9][0-9]*\)\.\([0-9][0-9]*\).*/\1 \2/p' | head -1)"
    if [[ -n "${qemu_major:-}" ]] && (( qemu_major > 11 || (qemu_major == 11 && qemu_minor >= 1) )); then
        machine_accel=""
        accel_flags=(-accel hvf,kernel-irqchip=off)
        echo "==> qemu: HVF irqchip in userspace for GICv2 (QEMU $qemu_major.$qemu_minor)" >&2
    fi
fi
exec "$QEMU" \
    -global virtio-mmio.force-legacy=false \
    ${accel_flags[@]+"${accel_flags[@]}"} \
    -machine "virt,gic-version=$gicv$machine_accel$its_machine_opt$el2_opt" \
    -cpu "$cpu" \
    -smp "$cpus" \
    -m "$mem_mib" \
    -kernel "$KERNEL_BIN" \
    ${append_flags[@]+"${append_flags[@]}"} \
    ${ramfs_flags[@]+"${ramfs_flags[@]}"} \
    ${pool_flags[@]+"${pool_flags[@]}"} \
    ${system_flags[@]+"${system_flags[@]}"} \
    ${disk_flags[@]+"${disk_flags[@]}"} \
    ${net_flags[@]+"${net_flags[@]}"} \
    ${input_flags[@]+"${input_flags[@]}"} \
    ${gpu_flags[@]+"${gpu_flags[@]}"} \
    ${rng_flags[@]+"${rng_flags[@]}"} \
    ${audio_flags[@]+"${audio_flags[@]}"} \
    ${mouse_flags[@]+"${mouse_flags[@]}"} \
    ${display_flags[@]+"${display_flags[@]}"} \
    -serial "${THYLACINE_SERIAL:-mon:stdio}" \
    -parallel none \
    ${qmp_flags[@]+"${qmp_flags[@]}"} \
    ${gdb_flags[@]+"${gdb_flags[@]}"} \
    ${share_flags[@]+"${share_flags[@]}"} \
    ${mac_flags[@]+"${mac_flags[@]}"} \
    ${extra_qemu_args[@]+"${extra_qemu_args[@]}"}
