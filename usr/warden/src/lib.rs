// /warden -- the Menagerie hardware broker (MENAGERIE.md sections 3-6), build-arc
// steps 5c + 5d. The warden is the TCB component that turns the discovery sources
// into capability-sandboxed driver Procs: it enumerates device nodes (the DTB
// source over /hw + the virtio-mmio bus source), matches each node's typed
// identity against a driver-manifest database, intersects the node's resources
// with the matched manifest's needs to compute the narrowed allowance (the
// auditable I-34 grant), and spawns the driver with exactly that allowance plus a
// descriptor of what it was granted.
//
// The warden binds on a node's IDENTITY, never the transport, and NEVER reads a
// device register itself (MENAGERIE section 3): a bus whose device type is only
// knowable at runtime is enumerated by ITS source. 5d-2 adds the virtio-mmio bus
// source -- a separate, capability-sandboxed Proc the warden spawns granted only
// the virtio-mmio bank; it reads each slot's DeviceID and reports typed
// `virtio:<id>` nodes back over a pipe, so the DeviceID-poke stays out of the TCB.
//
// Built through 5e-2: long-lived serve + DeviceRemoved revoke+terminate (5e-1);
// bounded restart-on-crash supervision (5e-2 -- the `crash-probe` bind exercises
// it: restart with back-off up to the bound, then give up SOFT). What remains:
// the device-gone CQE reaching a consumer (5e-3); the other bus sources
// (PCIe/USB) + a manifest-file database. v1.0 compiles the bind DB in.
//
// The warden holds CAP_HW_CREATE + the broad allowance (joey spawns it without a
// narrowing), so it can confer a narrowed allowance + CAP_HW_CREATE on each driver
// AND on the bus source. Runs PRE-pivot (so the driver + source binaries resolve
// in devramfs by absolute path). Exit 1 = a bound driver failed. Otherwise it stays
// resident for what it keeps: the compositor (COMPOSITOR-SUPERVISION.md section 3)
// and each standing driver without a name, or whose clients open its name again
// (`Manifest::is_kept`; NET-SUPERVISION-DESIGN.md). It writes one line
// on its stdout, joey's readiness pipe -- READY when it keeps the compositor, STAYING
// when it keeps only drivers -- and restarts what dies under the driver policy until
// a clean stop or the budget is spent; with nothing left to keep it exits 0. With
// nothing kept from the start it exits 0 after binding, writing nothing.
// A card boot requires a live shutdown keeper before the disk service
// starts. Without a physical key, only this path can grant power and
// TCB dial to a software-only keeper, confined to an empty allowance.
// The sole consumer owns its card mount for this boot. On loss, retire
// just the card PID and keep supervising the remaining services. Exit 1
// once the last keeper has finished.
//
// #230: the warden runs in EVERY build shape, not only joey's THYLA_BOOT_PROBES
// ladder. It entered the tree at 5c as a bind-loop PROOF and was gated as one;
// netd landed a day later and made it the thing that brings up the network, but
// nothing revisited the gate -- so the lean production image had no drivers, no
// network and no compositor. A hardware broker is not a test. What IS a test is
// the fixture half of its bind database, which is now opt-in via
// `--with-fixtures` (see FIXTURE_MANIFESTS).

#![no_std]


extern crate alloc;

use alloc::string::{String, ToString};
use alloc::vec;
use alloc::vec::Vec;

use libthyla_rs::fs::{File, OpenOptions};
use libthyla_rs::io::{slurp_capped, Read, Write};
use libthyla_rs::poll::{PollEvents, PollSet, PollTimeout};
use libthyla_rs::process::{Child, Command, ExitStatus, Stdio};
use libthyla_rs::time::{monotonic_ns, sleep, Duration};
use libthyla_rs::{
    self, T_CAP_CSPRNG_READ, T_CAP_HW_CREATE, T_CAP_POWER, T_CAP_TCB_DIAL, T_SPAWN_PERM_MAY_POST_SERVICE,
};

use libdriver::driver::to_allowance;
use libdriver::{
    best_match, feed_ready_line, next_step, reconcile_reported_node, resolve, resolve_gathered,
    BoundResources, DeviceId, DeviceNode, DiscoverySource, Disposition, DtbSource, Due,
    KeeperStep, KeptExit, Lifecycle, Manifest, PciSource, ReadyLine, Restart, RunOutcome,
    SuperviseStep, Watch, EXIT_REFUSED, READY_LINE_MAX, RESTART_LIMIT,
};

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

/// Console-direct diagnostics (T_SYS_PUTS), visible in the boot log regardless of
/// fd wiring -- a boot probe loses fd-2 (eprintln) output.
macro_rules! say {
    ($($a:tt)*) => {{
        let mut s = alloc::format!($($a)*);
        s.push('\n');
        let _ = libthyla_rs::t_putstr(&s);
    }};
}

mod board;
mod card;
mod notice;
pub mod cm4;

/// The compiled-in bind database (v1.0). Each entry is a section-6 manifest; the
/// driver's binary is `<manifest.name>` (resolved in the namespace by name). The
/// fw-cfg window -> `menagerie-probe` proves the I-34 grant on a trivial device; the
/// `virtio:1` -> `netdev-driver` bind (5d-3) is the first useful driver, bound
/// through the virtio-mmio bus source's typed identity; the `virtio:16` (GPU id,
/// undriven) -> `crash-probe` bind (5e-2) exercises bounded restart supervision
/// -- a driver that always fails `probe`, restarted with back-off up to the bound
/// then given up on (a SOFT per-device failure that does not fail the boot); the
/// `virtio-pci:1` -> `netd` bind (net-2) is the network daemon -- it owns the NIC
/// over the PCI transport, narrowed to its (bus,dev,fn) + DMA pool (no
/// MMIO axis: a PCI function's registers are in BARs, mapped off the claimed
/// KObj_PCI), and runs the TCP/IP stack (the live I-34-on-PCI proof, evolved from
/// the 6b-3 ARP demo). v1.x reads `/lib/driver/*.manifest`.
// The PRODUCTION bind database: real hardware, bound in every build shape.
//
// #230: this set used to be interleaved with the two TEST FIXTURES below, which
// mattered the moment the warden stopped being probe-only. `menagerie-probe`
// binds a node QEMU-virt really does provide, so leaving it here would spawn a
// test fixture on a production boot.
const BUILTIN_MANIFESTS: &[&str] = &[
    r#"
driver "netdev-driver" {
    abi   = 1
    binds = ["virtio:1"]
    needs {
        mmio = "node:reg"
        irq  = "node:interrupts"
        dma  = "pool: 64 KiB"
    }
    serves  = "/dev/net/%instance"
    restart = on-crash
}
"#,
    r#"
driver "lictor" {
    abi   = 1
    binds = ["virtio-pci:16", "virtio-pci:18"]
    needs {
        pci = "node"
        # The BDF claim authorizes function-bound interrupt endpoints.
        irq = "none"
        # WEAVE-SKEIN: matches KOBJ_DMA_WEAVE_MAX_SIZE, the kernel's own
        # per-object envelope. It read 32 MiB and was the FIRST of the two
        # bounds a 2560x1664 display hit -- allowance_permits refuses a
        # 48.75 MiB weave before kobj_dma_create_weave is ever called, so the
        # allocator's order-14 problem was never even reached. Two bounds at
        # the SAME 32 MiB threshold read as one failure, which is why the
        # first diagnosis named only the allocator.
        #
        # Confers no reach the kernel did not already permit for this object
        # class: the weave and GPU-BO envelopes are both 64 MiB, so a number
        # below that only makes the envelope unreachable in a second,
        # invisible way. The other axes (mmio, irq, pci) are untouched.
        dma = "pool: 64 MiB"
    }
    serves    = "/srv/lictor"
    restart   = on-crash
    lifecycle = persistent
    gather    = all
    caps      = ["csprng"]
}
"#,
    r#"
driver "netd" {
    abi   = 1
    binds = ["virtio-pci:1"]
    needs {
        pci = "node"
        # The BDF claim authorizes function-bound interrupt endpoints.
        irq = "none"
        dma = "pool: 64 KiB"
    }
    serves    = "/net"
    restart   = on-crash
    lifecycle = persistent
    clients   = reopen
    # Sequence numbers, transaction ids and local ports nobody can guess.
    caps      = ["csprng"]
}
"#,
    r#"
driver "nocturned" {
    abi   = 1
    binds = ["virtio-pci:25"]
    needs {
        pci = "node"
        # The BDF claim authorizes function-bound interrupt endpoints.
        irq = "none"
        dma = "pool: 256 KiB"
    }
    serves    = "/dev/nocturne"
    restart   = on-crash
    lifecycle = persistent
}
"#,
    r#"
driver "virtio-serial" {
    abi   = 1
    binds = ["virtio-pci:3"]
    needs {
        pci = "node"
        # The BDF claim authorizes function-bound interrupt endpoints.
        irq = "none"
        # Ten queue pages, the control buffers and 16 x 4 KiB each way: 176 KiB.
        dma = "pool: 256 KiB"
    }
    serves    = "/srv/mac"
    restart   = on-crash
    lifecycle = persistent
}
"#,
    r#"
driver "power-key" {
    abi   = 1
    binds = ["arm,pl061"]
    needs {
        mmio = "node:reg"
        irq  = "node:interrupts"
        dma  = "none"
    }
    serves    = "none"
    restart   = on-crash
    lifecycle = persistent
    # It ends the machine and stops the file server (POWER-DESIGN.md).
    caps      = ["power", "tcb-dial"]
}
"#,
];

// The TEST FIXTURES: bound only when the caller passes `--with-fixtures`
// (joey does, from inside its THYLA_BOOT_PROBES ladder). They prove the bind
// machinery itself -- `menagerie-probe` is the 5c grant/narrowing proof on
// QEMU-virt's fw-cfg window, which no driver of ours uses, `crash-probe` drives the
// 5e-2 restart-with-backoff loop -- and neither is a device anyone wants brought up
// on a shipped box.
//
// Kept in ONE binary rather than behind a cargo feature deliberately: the
// production warden then runs the SAME code the gates exercise, differing only
// in the length of its bind database. A compile-time split would ship an
// artifact no gate had ever run.
const FIXTURE_MANIFESTS: &[&str] = &[
    r#"
driver "menagerie-probe" {
    abi   = 1
    binds = ["qemu,fw-cfg-mmio"]
    needs {
        mmio = "node:reg"
        irq  = "none"
        dma  = "none"
    }
    serves  = "/dev/fw-cfg/%instance"
    restart = on-crash
}
"#,
    r#"
driver "crash-probe" {
    abi   = 1
    binds = ["restart-test"]
    needs {
        mmio = "none"
        irq  = "none"
        dma  = "none"
    }
    serves  = "/dev/restart-test/%instance"
    restart = on-crash
}
"#,
];

// /hw is a read-only kernel view. Treat a short, failed or oversized
// property as an error. Only ENOENT can mean implicit status "okay".
struct Hardware;

impl card::Tree for Hardware {
    fn prop(&self, path: &str) -> card::Result<Option<Vec<u8>>> {
        let limit = card::property_limit(path);
        let path = alloc::format!("/hw{path}");
        let mut f = match File::open(path.as_str()) {
            Ok(f) => f,
            Err(libthyla_rs::err::Error::NotFound) => return Ok(None),
            Err(_) => return Err("cannot open device tree property"),
        };
        slurp_capped(&mut f, limit)
            .map(Some)
            .map_err(|_| "unreadable or oversized device tree property")
    }

    fn dirs(&self, path: &str) -> card::Result<Vec<String>> {
        let path = alloc::format!("/hw{path}");
        let mut names = Vec::new();
        let dir = libthyla_rs::fs::read_dir(path.as_str()).map_err(|_| "cannot open device tree bus")?;
        for entry in dir {
            let entry = entry.map_err(|_| "cannot enumerate device tree bus")?;
            if entry.is_dir() {
                if names.len() == 256 {
                    return Err("too many device tree children");
                }
                names.push(entry.into_file_name());
            }
        }
        Ok(names)
    }
}

/// A card is required storage. Neither a clean early exit nor exhaustion
/// of a retry budget constitutes success. This child is never restarted.
fn start_card(plan: &card::Plan, notice: Option<&mut notice::Notice>) -> Option<Child> {
    let &[(pa, size)] = plan.grant.mmio.as_slice() else { return None };
    say!("warden: bind {} -> cardfs mmio={:#x}+{:#x} irq=none dma=none restart=never",
         plan.grant.compatible, pa, size);
    start_required(&plan.driver, &plan.grant, &plan.words, notice)
}

// A clean one-shot exit counts as Up in ordinary device discovery. Here
// both services have to remain alive, so use the stricter handshake.
fn start_required(driver: &Manifest, grant: &BoundResources, words: &[String],
                  notice: Option<&mut notice::Notice>) -> Option<Child> {
    let mut child = spawn_driver(driver, grant, false, words, notice.as_deref()).ok()?;
    // The startup observer may see a death or a lost PID before the
    // supervisor takes over. Retire our notice writer here as well.
    let withdraw = || {
        if let Some(pair) = notice { pair.withdraw(); }
    };
    let pid = child.pid();
    let name = &driver.name;
    // Reporting can block. Stop a tracked child first. A failed wait
    // leaves no safe PID to signal. Dropping the Child also closes the
    // only writer to cardfs, even if the driver never reported READY.
    match await_readiness(&mut child) {
        Readiness::Exited(status) => {
            withdraw();
            drop(child);
            say!("warden: {} pid={} exited before READY (status {})", name, pid, status.raw());
        }
        Readiness::Signalled(line) if line == "READY" => match child.try_wait() {
            Ok(None) => return Some(child),
            Ok(Some(status)) => {
                withdraw();
                drop(child);
                say!("warden: {} pid={} exited at READY (status {})", name, pid, status.raw());
            }
            Err(_) => {
                withdraw();
                drop(child);
                say!("warden: cannot check {} pid={} at READY", name, pid);
            }
        },
        Readiness::Signalled(_) => {
            withdraw();
            stop_required(child);
            say!("warden: {} pid={} sent an invalid readiness line", name, pid);
        }
        Readiness::Timeout => {
            withdraw();
            stop_required(child);
            say!("warden: {} pid={} timed out waiting for READY ({} ms budget)",
                 name, pid, libdriver::supervise::READY_WAIT_MS);
        }
        Readiness::Untracked => {
            withdraw();
            drop(child);
            say!("warden: cannot track {} pid={} before READY", name, pid);
        }
    }
    None
}

// Only a PL061 driver which actually found a button said READY and
// entered the keep set. A matching node alone proves nothing. Never add
// a second carrier after a real one has started, even on a wait error.
fn require_shutdown(residents: &mut Residents) -> Option<(i32, Option<Child>)> {
    let mut keys = residents.kept.iter().filter(|k| {
        matches!(&k.what, Keep::Driver(m) if m.name == "power-key")
    });
    if let Some(key) = keys.next() {
        if keys.next().is_some() || !keeper_alive(key.pid) {
            return None;
        }
        return Some((key.pid, None));
    }

    let (m, grant) = match card::shutdown() {
        Ok(pair) => pair,
        Err(why) => {
            say!("warden: {}", why);
            return None;
        }
    };
    let child = start_required(&m, &grant, &[], None)?;
    let pid = child.pid();
    residents.kept.push(Kept::new(Keep::Driver(m), pid, &grant));
    say!("warden: power-key pid={} up (READY) without a button", pid);
    Some((pid, Some(child)))
}

fn keeper_alive(pid: i32) -> bool {
    if pid <= 0 {
        return false;
    }
    let mut status = 0;
    // SAFETY: this PID belongs to a kept child. Reap only that child
    // and only if it has exited, in which case startup fails immediately.
    unsafe { libthyla_rs::t_wait_pid_for(pid, libthyla_rs::T_WAIT_WNOHANG, &mut status) == 0 }
}

fn stop_required(mut child: Child) {
    // A failed termination must not lead to an unbounded wait for a live
    // service. The boot is failed either way. Never start a replacement.
    if child.kill().is_ok() {
        let _ = child.wait();
    } else {
        let _ = child.try_wait();
    }
}

/// The installed entry supplies None. The separate QEMU example supplies
/// its fixture at link time. No argv switch can select a clock provider.
pub fn run(qemu_card_hz: Option<u32>) -> i64 {
    let card = match card::plan(&Hardware, qemu_card_hz) {
        Ok(plan) => plan,
        Err(why) => {
            say!("warden: card boot refused: {}", why);
            return 1;
        }
    };

    let profile = match (&card, qemu_card_hz) {
        (None, _) => notice::Profile::NoCard,
        (Some(_), Some(_)) => notice::Profile::Emulator,
        (Some(_), None) => notice::Profile::Installed,
    };
    let notice = match notice::admit(profile) {
        Ok(pair) => pair,
        Err(why) => {
            say!("warden: card notice refused: {}", why);
            return 1;
        }
    };

    bind(notice, |residents| finish_bind(residents, card))
}

// The executable chooses the storage transaction before discovery.
// All installed profiles use the same bind and restart policy.
fn bind(notice: Option<notice::Notice>, finish: impl FnOnce(Residents) -> i64) -> i64 {
    // #230: the fixture manifests are opt-in, and the log SAYS which database
    // this run used -- a boot that silently bound a different device set than
    // the reader assumes is the whole class of bug this arc has been closing.
    let with_fixtures = {
        let mut it = libthyla_rs::env::args();
        let _ = it.next(); // argv[0]
        let mut found = false;
        while let Some(a) = it.next() {
            if a == b"--with-fixtures" {
                found = true;
            }
        }
        found
    };

    // Parse the bind database. A malformed built-in is a build bug, not
    // a runtime condition -- fail loud.
    let mut texts: Vec<&str> = Vec::with_capacity(
        BUILTIN_MANIFESTS.len() + FIXTURE_MANIFESTS.len(),
    );
    texts.extend_from_slice(BUILTIN_MANIFESTS);
    if with_fixtures {
        texts.extend_from_slice(FIXTURE_MANIFESTS);
    }
    say!(
        "warden: bind database {} manifests ({} production{})",
        texts.len(),
        BUILTIN_MANIFESTS.len(),
        if with_fixtures { " + fixtures" } else { ", no fixtures" }
    );
    let mut db: Vec<Manifest> = Vec::with_capacity(texts.len());
    for text in &texts {
        match Manifest::parse(text) {
            Ok(m) => db.push(m),
            Err(e) => {
                say!("warden: FAIL -- built-in manifest parse error {:?}", e);
                return 1;
            }
        }
    }

    // Discovery. The DTB source publishes the static fabric (MENAGERIE section 7);
    // the virtio-mmio bus source enumerates the bank and re-emits typed virtio:<id>
    // nodes. The warden suppresses the raw `virtio,mmio` transport nodes (claimed
    // by the source) and binds the typed children by id.
    let dtb_nodes = DtbSource::new().enumerate();
    say!("warden: /hw discovered {} device nodes", dtb_nodes.len());

    let mut discovered: Vec<DeviceNode> = Vec::new();
    let mut virtio_slots: Vec<&DeviceNode> = Vec::new();
    for n in &dtb_nodes {
        if is_virtio_mmio(n) {
            virtio_slots.push(n);
        } else {
            discovered.push(n.clone());
        }
    }
    if !virtio_slots.is_empty() {
        match bank_window(&virtio_slots) {
            Some(bank) => {
                say!(
                    "warden: virtio-mmio bank {:#x}/{:#x} ({} slots) -> spawning bus source",
                    bank.0,
                    bank.1,
                    virtio_slots.len()
                );
                // The warden's OWN trusted view of the slots -- the source supplies
                // identity, the warden supplies resources (reconcile_reported_node).
                let trusted: Vec<DeviceNode> = virtio_slots.iter().map(|n| (*n).clone()).collect();
                let typed = run_virtio_mmio_source(bank, &trusted);
                say!(
                    "warden: virtio-mmio source reported {} typed node(s)",
                    typed.len()
                );
                for n in &typed {
                    let id = n.ids.first().map(|i| i.as_string()).unwrap_or_default();
                    say!("warden: discovered {} ({})", id, n.label);
                }
                discovered.extend(typed);
            }
            None => say!("warden: virtio-mmio slots present but no reg window; skipping source"),
        }
    }

    // PCI fabric. The kernel mediates PCIe topology at /hw/pci (devpci, 6b-1): it
    // boot-enumerates the functions and re-publishes each as a read-only <bdf>/ctl
    // node -- no raw ECAM and no config-space write reaches userspace (the pci-3
    // I-5 property). PciSource reads that mediated view IN-PROCESS (the DtbSource
    // analog), NOT via a spawned source Proc, and -- crucially -- with NO
    // reconcile step: the kernel enumeration IS the trusted view, so a reported
    // (bus,dev,fn) + INTID is sound by construction. There is no non-TCB reporter
    // to vet here, unlike the virtio-mmio bus source (whose DeviceID-poke runs in
    // a sandboxed Proc and whose resources the warden therefore rebuilds from its
    // own trusted DTB view). The warden binds these typed virtio-pci:<id> nodes by
    // identity -- the conferred PCI allowance axis (the function's bdf) is what the
    // kernel SYS_PCI_CLAIM gate then enforces (I-34).
    let pci_nodes = PciSource::new().enumerate();
    say!(
        "warden: /hw/pci discovered {} PCI function(s)",
        pci_nodes.len()
    );
    for n in &pci_nodes {
        let id = n.ids.first().map(|i| i.as_string()).unwrap_or_default();
        say!("warden: discovered {} ({})", id, n.label);
    }
    discovered.extend(pci_nodes);

    // The SYNTHETIC restart-test node (TAPESTRY.md section 18.12 F15): the
    // supervision demo (crash-probe) binds a node no real device backs -- it
    // crashes before any claim, so it never needed one -- freeing virtio:16
    // (the GPU) for its real driver (gpud, G-1). Empty resources: the demo's
    // grant is mmio=0 irq=0 dma=0, exercising the restart ladder alone.
    discovered.push(DeviceNode {
        label: String::from("synthetic-restart-demo"),
        ids: alloc::vec![DeviceId::parse("restart-test")],
        resources: Default::default(),
    });

    // A per-manifest instance counter so each bound device of a driver gets a
    // distinct %instance in its served path.
    let mut instance = vec![0u32; db.len()];
    let mut bound = 0u32;
    let mut up = 0u32;
    let mut gave_up = 0u32;
    let mut failed = 0u32;
    let mut residents = Residents {
        notice,
        kept: Vec::new(),
        services: Vec::new(),
    };

    // `gather = all` manifests collect EVERY matched node into one grant/Proc
    // (TAPESTRY section 18.7: the compositor's allowance carries all its
    // devices); per-node manifests spawn per match as before.
    let mut gathered: Vec<Vec<usize>> = alloc::vec![Vec::new(); db.len()];

    for (ni, node) in discovered.iter().enumerate() {
        let Some(idx) = best_match(&db, node) else {
            continue;
        };
        if db[idx].gather {
            gathered[idx].push(ni);
            continue;
        }
        let inst = instance[idx];
        let grant = match resolve(&db[idx], node, inst) {
            Ok(g) => g,
            Err(e) => {
                say!(
                    "warden: resolve {} ({}) failed {:?}",
                    db[idx].name,
                    node.label,
                    e
                );
                continue;
            }
        };
        instance[idx] += 1;
        bound += 1;
        match supervise(&db[idx], &grant, &node.label, &mut residents) {
            Disposition::Up => up += 1,
            Disposition::GaveUp => gave_up += 1,
            Disposition::Failed => failed += 1,
        }
    }

    for (idx, nodes) in gathered.iter().enumerate() {
        if nodes.is_empty() {
            continue;
        }
        let refs: Vec<&DeviceNode> = nodes.iter().map(|&ni| &discovered[ni]).collect();
        let grant = match resolve_gathered(&db[idx], &refs, instance[idx]) {
            Ok(g) => g,
            Err(e) => {
                say!("warden: gather-resolve {} failed {:?}", db[idx].name, e);
                continue;
            }
        };
        instance[idx] += 1;
        bound += 1;
        match supervise(&db[idx], &grant, &discovered[nodes[0]].label, &mut residents) {
            Disposition::Up => up += 1,
            Disposition::GaveUp => gave_up += 1,
            Disposition::Failed => failed += 1,
        }
    }

    // A device that crashed and exhausted its restarts (`gave_up`) is a SOFT
    // failure -- the device is unavailable but the system is fine -- so it does
    // NOT fail the boot. Only a structural `failed` (the warden could not spawn a
    // bound driver, e.g. a missing binary) is hard.
    say!(
        "warden: {} bound, {} up, {} gave up, {} failed",
        bound,
        up,
        gave_up,
        failed
    );
    if failed > 0 {
        return 1;
    }
    finish(residents)
}

fn publish(residents: &mut Residents) -> bool {
    // joey waits for this line, not for the warden's exit, and reads from it
    // whether a display is to be expected, and by their names which services come
    // back under the same one. Nothing is written to stdout after it, and closing
    // it makes sure: joey has closed its end, and a write there would raise a pipe
    // note.
    let kept = || residents.kept.iter();
    let display = kept().any(|k| matches!(k.what, Keep::Compositor));
    let mut line = String::from(if display { "READY" } else { "STAYING" });
    for k in kept() {
        if let Keep::Driver(m) = &k.what {
            if m.reopen {
                line.push(' ');
                line.push_str(&m.name);
            }
        }
    }
    line.push('\n');
    let published = libthyla_rs::io::stdout().write_all(line.as_bytes());
    // No second cardfs will ever be started. Leave it the sole notice
    // writer before any console wait, even if keep() never runs. The
    // independent stop writer stays with the Child or the slot worker.
    if let Some(pair) = &mut residents.notice { pair.withdraw(); }
    published.is_ok()
}

fn finish_bind(mut residents: Residents, card: Option<card::Plan>) -> i64 {
    // Launch last. An earlier structural failure leaves no card service
    // or MMIO owner behind. Its PID is watched outside the restart set.
    let mut new_keeper = None;
    let mut card_child = if let Some(plan) = card {
        let Some((pid, started)) = require_shutdown(&mut residents) else {
            say!("warden: card boot requires a live shutdown keeper");
            return 1;
        };
        let Some(child) = start_card(&plan, residents.notice.as_mut()) else {
            if let Some(keeper) = started {
                stop_required(keeper);
            }
            say!("warden: required cardfs failed before readiness; cannot boot");
            return 1;
        };
        // Probing the card can take seconds. Never publish after having
        // observed the keeper's death or lost track of it during the probe.
        if !keeper_alive(pid) {
            if let Some(pair) = &mut residents.notice { pair.withdraw(); }
            stop_required(child);
            say!("warden: shutdown keeper disappeared during card startup");
            return 1;
        }
        new_keeper = started;
        Some(child)
    } else {
        None
    };
    if residents.kept.is_empty() && card_child.is_none() {
        return 0;
    }
    if !publish(&mut residents) {
        let failed_card = card_child.is_some();
        if let Some(child) = card_child.take() {
            stop_required(child);
            if let Some(keeper) = new_keeper {
                stop_required(keeper);
            }
        }
        say!("warden: readiness line not written");
        if failed_card {
            return 1;
        }
    }
    // SAFETY: closes the warden's own descriptor 1; nothing holds it.
    let _ = unsafe { libthyla_rs::t_close(1) };
    // Publication is done, but this console wait still delays keep().
    // Move it and keep's reports off this thread before it watches a slot owner.
    if let Some(child) = &card_child {
        say!("warden: cardfs pid={} up (READY) -> serving /srv/card", child.pid());
    }
    keep(residents, card_child)
}

const PAGE: u64 = 0x1000;
const VIRTIO_MMIO_COMPATIBLE: &str = "virtio,mmio";
const VIRTIO_MMIO_SOURCE_BIN: &str = "/bin/virtio-mmio-source";

/// Is this a raw virtio-mmio transport node (a `virtio,mmio` DTB slot)? Such nodes
/// are claimed by the virtio-mmio bus source, which re-emits typed `virtio:<id>`
/// children, so the warden suppresses the raw nodes from its bind set.
fn is_virtio_mmio(node: &DeviceNode) -> bool {
    node.ids
        .iter()
        .any(|id| matches!(id, DeviceId::Compatible(c) if c == VIRTIO_MMIO_COMPATIBLE))
}

/// The page-aligned MMIO window spanning every virtio-mmio slot -- the bank the
/// source is granted (one window: the ~32 slots cannot fit as separate allowance
/// windows, and the source needs all of them to read each slot's DeviceID).
/// Returns `None` if no slot exposes a reg window.
fn bank_window(slots: &[&DeviceNode]) -> Option<(u64, u64)> {
    let mut lo = u64::MAX;
    let mut hi = 0u64;
    for s in slots {
        for (base, size) in &s.resources.reg {
            lo = lo.min(*base);
            hi = hi.max(base.saturating_add(*size));
        }
    }
    if lo == u64::MAX || hi <= lo {
        return None;
    }
    let lo = lo & !(PAGE - 1); // round the base down to a page
    let hi = hi.saturating_add(PAGE - 1) & !(PAGE - 1); // round the end up to a page
    Some((lo, hi - lo))
}

/// Spawn the virtio-mmio bus source granted ONLY the bank, read its typed
/// `DeviceNode` records off the pipe (bounded, to EOF), reap it, reconcile each
/// reported node against the warden's `trusted` DTB view, and return the typed
/// nodes. The source -- not the warden -- reads the slot DeviceID registers, so
/// the warden never touches a device register (MENAGERIE section 3); but the
/// source is non-TCB, so the warden does NOT trust its reported resources: it uses
/// the source only for the slot identity and rebuilds reg/INTID from its own
/// trusted view (`reconcile_reported_node`), so a source can never fabricate a
/// resource or inflate a driver's allowance. A source failure is non-fatal: the
/// warden returns an empty set and binds whatever else it found.
fn run_virtio_mmio_source(bank: (u64, u64), trusted: &[DeviceNode]) -> Vec<DeviceNode> {
    let mut out_nodes = Vec::new();

    // The source's grant: the bank MMIO window, no IRQ, no DMA. Both the kernel
    // allowance (the authority) and the argv descriptor (the information) come from
    // this one BoundResources, so they cannot drift -- the driver-bind discipline.
    let source_grant = BoundResources {
        instance: 0,
        compatible: "virtio-mmio-bank".to_string(),
        serves: String::new(),
        mmio: vec![bank],
        irq: Vec::new(),
        dma_max: 0,
        pci_extra: Vec::new(),
        pci: None, // the bus source takes only its MMIO bank, no PCI
    };
    let desc = match source_grant.to_descriptor() {
        Ok(d) => d,
        Err(e) => {
            say!(
                "warden: virtio-mmio-source descriptor encode failed {:?}",
                e
            );
            return out_nodes;
        }
    };
    let allow = to_allowance(&source_grant);

    let mut cmd = Command::new(VIRTIO_MMIO_SOURCE_BIN);
    cmd.arg(desc).caps(T_CAP_HW_CREATE).allowance(allow);
    // The source has no stdio of its own (the boot-probe-no-fds gap; see
    // run_once): /dev/null for stdin + stderr, a PIPE for stdout -- the warden
    // reads its node records off the pipe.
    let open_null = || OpenOptions::new().read(true).write(true).open("/dev/null");
    let (Ok(nin), Ok(nerr)) = (open_null(), open_null()) else {
        say!("warden: /dev/null open failed; skipping virtio-mmio source");
        return out_nodes;
    };
    cmd.stdin(Stdio::File(nin))
        .stdout(Stdio::Piped)
        .stderr(Stdio::File(nerr));
    let mut child = match cmd.spawn() {
        Ok(c) => c,
        Err(e) => {
            say!("warden: spawn virtio-mmio-source failed {:?}", e);
            return out_nodes;
        }
    };

    // Read the records to EOF (the source closes stdout on exit) BEFORE reaping --
    // the bounded read drains the pipe concurrently, so the small (<= ~32 records)
    // output never deadlocks on a full pipe; the 64 KiB cap stops a runaway/hostile
    // source from OOMing the warden (the TCB) -- the source is non-TCB.
    let buf = match child.stdout.take() {
        Some(mut so) => slurp_capped(&mut so, 64 * 1024).unwrap_or_default(),
        None => Vec::new(),
    };
    let _ = child.wait();

    // Parse each newline-delimited record into a typed DeviceNode. parse_record is
    // strict + bounds the resource counts -- the discovery-source trust boundary.
    match core::str::from_utf8(&buf) {
        Ok(text) => {
            for line in text.lines() {
                if line.is_empty() {
                    continue;
                }
                match DeviceNode::parse_record(line) {
                    Ok(n) => match reconcile_reported_node(&n, trusted) {
                        Some(node) => out_nodes.push(node),
                        None => say!(
                            "warden: virtio-mmio-source reported out-of-domain node {:?}; rejected",
                            n.ids.first().map(|i| i.as_string())
                        ),
                    },
                    Err(e) => say!("warden: bad virtio-mmio-source record {:?} ({})", e, line),
                }
            }
        }
        Err(_) => say!("warden: virtio-mmio-source emitted non-UTF8 records"),
    }
    out_nodes
}

/// The outcome of waiting for a freshly-spawned driver to declare itself.
enum Readiness {
    /// The driver wrote a readiness line ("READY" = up) and is still alive.
    Signalled(String),
    /// The driver exited on its own (a one-shot proof, or a bring-up crash) and
    /// has been reaped; its status is attached.
    Exited(ExitStatus),
    /// The driver neither signalled nor exited within the bound -- misbehaving.
    Timeout,
    /// The child could not be tracked for readiness (no stdout pipe, or it is
    /// no longer ours).
    Untracked,
}

/// Milliseconds per readiness poll -- the cadence at which the warden re-checks
/// whether a still-silent driver has exited (the pipe cannot report that; see
/// `await_readiness`).
const READY_POLL_MS: u32 = 100;
/// Readiness give-up bound: `READY_WAIT_TRIES` polls of `READY_POLL_MS` make
/// libdriver's `READY_WAIT_MS`, the figure the keeper's horizon is built on. A
/// driver that neither signals nor exits within this is torn down.
const READY_WAIT_TRIES: u32 = (libdriver::supervise::READY_WAIT_MS / READY_POLL_MS as u64) as u32;
const _: () = assert!(libdriver::supervise::READY_WAIT_MS % READY_POLL_MS as u64 == 0);

/// Wait for a freshly-spawned driver to either signal readiness on its stdout
/// pipe ("READY") or exit.
///
/// The pipe alone cannot answer that: a live service may hold it open for its
/// whole life, and a driver that neither signals nor exits would hold a
/// blocking read forever. So the warden detects an exit with `try_wait` (off
/// the pipe) and polls the pipe only for the readiness DATA, bounded by a
/// give-up.
fn await_readiness(child: &mut Child) -> Readiness {
    let Some(mut pipe) = child.stdout.take() else {
        return Readiness::Untracked;
    };
    let mut ps = PollSet::with_capacity(1);
    ps.add(&pipe, PollEvents::READ);
    let mut acc: Vec<u8> = Vec::new();
    // Once the pipe yields no more usable readiness data (EOF, a read error, or
    // a garbled over-long line) we stop reading it and only watch for the exit,
    // so a hostile stream cannot keep us busy past the give-up budget.
    let mut pipe_done = false;
    for _ in 0..READY_WAIT_TRIES {
        // Catch an exit independent of the pipe.
        match child.try_wait() {
            Ok(Some(status)) => return Readiness::Exited(status),
            Ok(None) => {}
            Err(_) => return Readiness::Untracked,
        }
        if pipe_done {
            // No readiness line is coming; pace the exit-poll so we neither spin
            // nor block, still bounded by READY_WAIT_TRIES -> Timeout -> kill.
            let _ = sleep(Duration::from_millis(READY_POLL_MS as u64));
            continue;
        }
        // Poll the pipe for readiness data, bounded.
        let mut readable = false;
        if let Ok(results) = ps.poll(PollTimeout::Millis(READY_POLL_MS)) {
            for ev in results {
                if ev.fd == pipe.as_raw_fd() && (ev.is_readable() || ev.is_hup()) {
                    readable = true;
                }
            }
        }
        if readable {
            // ONE bounded read: poll guaranteed >= 1 byte, and a single read
            // returns the AVAILABLE bytes without blocking for a full buffer, so
            // a PARTIAL line never stalls us mid-line (the F1 fix -- the old
            // per-byte blocking read could hang forever on a driver that wrote a
            // partial readiness line and held, escaping this loop's give-up
            // budget). feed_ready_line accumulates across polls and scans for
            // the line; the accumulator is capped at READY_LINE_MAX.
            let mut chunk = [0u8; READY_LINE_MAX];
            match pipe.read(&mut chunk) {
                Ok(0) => pipe_done = true, // EOF (write end closed) -- try_wait catches the exit
                Ok(n) => match feed_ready_line(&mut acc, &chunk[..n]) {
                    ReadyLine::Line(line) => return Readiness::Signalled(line),
                    ReadyLine::NeedMore => {} // keep polling
                    ReadyLine::Garbled => pipe_done = true,
                },
                Err(_) => pipe_done = true, // read error
            }
        }
    }
    Readiness::Timeout
}

/// Supervise one bound device: spawn its driver, watch it come up or crash, and
/// restart it (with back-off, bounded) per the manifest's restart policy until it
/// settles. The pure restart-vs-settle decision lives in
/// `libdriver::supervise::next_step` (host-tested); this owns the impure half --
/// the confer (grant -> allowance + descriptor), spawn, readiness, reap, sleep.
/// Returns the device's terminal disposition for the warden's tally.
fn supervise(m: &Manifest, grant: &BoundResources, node_name: &str,
             residents: &mut Residents) -> Disposition {
    say!(
        "warden: bind {} ({}) -> {} inst={} [mmio={} irq={} dma={:#x} pci={:?}] restart={:?}",
        grant.compatible,
        node_name,
        m.name,
        grant.instance,
        grant.mmio.len(),
        grant.irq.len(),
        grant.dma_max,
        grant.pci,
        m.restart
    );

    let mut restarts = 0u32;
    loop {
        let outcome = run_once(m, grant, residents, restarts > 0);
        match next_step(outcome, m.restart, restarts) {
            SuperviseStep::Settle(d) => {
                match d {
                    Disposition::Up => {} // run_once already logged the bring-up
                    Disposition::GaveUp => say!(
                        "warden: {} gave up after {} restart(s) -- device unavailable (soft)",
                        m.name,
                        restarts
                    ),
                    Disposition::Failed => {
                        say!("warden: {} failed structurally (hard)", m.name)
                    }
                }
                return d;
            }
            SuperviseStep::Restart { delay_ms } => {
                restarts += 1;
                say!(
                    "warden: {} crashed -> restart {}/{} after {}ms",
                    m.name,
                    restarts,
                    RESTART_LIMIT,
                    delay_ms
                );
                // A timed torpor sleep; death-interruptible, but the warden is not
                // being terminated here, so it always runs the full back-off.
                let _ = sleep(Duration::from_millis(delay_ms as u64));
            }
        }
    }
}

/// What the warden is left with after the bind phase: what it keeps, and the
/// services left running, by pid, so their exits can be named.
struct Residents {
    notice: Option<notice::Notice>,
    kept: Vec<Kept>,
    services: Vec<(i32, String)>,
}

/// One process the warden starts again when it dies.
struct Kept {
    what: Keep,
    /// Its incarnation, until that is reaped; 0 while there is none.
    pid: i32,
    /// Where it stands, and its restart budget.
    watch: Watch,
    /// What a restart is cut from again.
    grant: BoundResources,
    /// Refusals in a row, so a long run of them is said sparsely.
    refusals: u32,
    /// Its incarnation while that is not ready yet.
    start: Option<Start>,
}

enum Keep {
    Compositor,
    Driver(Manifest),
}

/// An incarnation that has not said READY yet.
struct Start {
    child: Child,
    /// Its readiness pipe, until no such line can come any more.
    pipe: Option<File>,
    said: Vec<u8>,
}

fn now_ms() -> u64 {
    monotonic_ns() / 1_000_000
}

impl Kept {
    /// One that is ready already.
    fn new(what: Keep, pid: i32, grant: &BoundResources) -> Kept {
        Kept {
            what,
            pid,
            watch: Watch::running(now_ms()),
            grant: grant.clone(),
            refusals: 0,
            start: None,
        }
    }

    fn name(&self) -> &str {
        match &self.what {
            Keep::Compositor => "compositor",
            Keep::Driver(m) => m.name.as_str(),
        }
    }

    /// Starts its next incarnation. False: it is not kept any longer.
    fn begin(&mut self, notice: Option<&notice::Notice>) -> bool {
        let spawned = match &self.what {
            Keep::Compositor => spawn_compositor(&self.grant),
            Keep::Driver(m) => spawn_driver(m, &self.grant, true, &[], notice).ok(),
        };
        let Some(mut child) = spawned else {
            return self.ended(None);
        };
        self.pid = child.pid();
        self.watch.started(now_ms());
        self.start = Some(Start { pipe: child.stdout.take(), child, said: Vec::new() });
        true
    }

    /// The readiness pipe, while there is something to hear.
    fn pipe(&self) -> Option<&File> {
        self.start.as_ref()?.pipe.as_ref()
    }

    /// Takes what its incarnation has said: one read, which does not block where
    /// the pipe is readable.
    fn hear(&mut self) {
        let Some(s) = self.start.as_mut() else { return };
        let Some(pipe) = s.pipe.as_mut() else { return };
        let mut chunk = [0u8; READY_LINE_MAX];
        let heard = match pipe.read(&mut chunk) {
            Ok(n) if n != 0 => feed_ready_line(&mut s.said, &chunk[..n]),
            _ => ReadyLine::Garbled, // closed or broken: no line can come
        };
        match heard {
            ReadyLine::NeedMore => {}
            ReadyLine::Garbled => s.pipe = None, // its exit or its time decides
            ReadyLine::Line(line) if line == "READY" => {
                self.start = None;
                self.watch.ready(now_ms());
                match self.what {
                    Keep::Compositor => say_compositor_up(self.pid),
                    Keep::Driver(_) => say!("warden: {} pid={} up again (READY)", self.name(), self.pid),
                }
            }
            ReadyLine::Line(_) => self.end(),
        }
    }

    /// Ends an incarnation that did not get ready. It is reaped as any other.
    fn end(&mut self) {
        if let Some(s) = self.start.take() {
            say!("warden: {} failed readiness", self.name());
            let _ = s.child.kill();
            self.watch.ending();
        }
    }

    /// An exit as the keeper reads it. Only the compositor can be refused by the
    /// seat; a driver whose policy is `always` is wanted back after a clean one.
    fn exit(&self, code: Option<i32>) -> KeptExit {
        match (&self.what, code) {
            (Keep::Driver(m), Some(0)) if m.restart == Restart::Always => KeptExit::Crashed,
            (_, Some(0)) => KeptExit::Clean,
            (Keep::Compositor, Some(c)) if c as i64 == EXIT_REFUSED => KeptExit::Refused,
            _ => KeptExit::Crashed,
        }
    }

    /// Its incarnation has exited with `code` (`None`: it was killed, or could not
    /// be spawned), so the next one starts after a back-off. False: it is not kept
    /// any longer.
    fn ended(&mut self, code: Option<i32>) -> bool {
        self.pid = 0;
        self.start = None;
        let exit = self.exit(code);
        let before = self.watch.restarts();
        match self.watch.ended(exit, now_ms()) {
            KeeperStep::Stop => {
                say!("warden: {} stopped cleanly -> not restarted", self.name());
                false
            }
            KeeperStep::GiveUp => {
                say!(
                    "warden: {} gave up after {} restart(s) -- {}",
                    self.name(),
                    self.watch.restarts(),
                    match self.what {
                        Keep::Compositor => "the display stays Lictor's",
                        Keep::Driver(_) => "device unavailable",
                    }
                );
                false
            }
            KeeperStep::Restart { delay_ms } => {
                if exit == KeptExit::Refused && self.watch.restarts() == before {
                    self.refusals = self.refusals.saturating_add(1);
                    if self.refusals.is_power_of_two() {
                        say!(
                            "warden: {} refused by the seat ({} so far) -> retry after {}ms, not counted",
                            self.name(),
                            self.refusals,
                            delay_ms
                        );
                    }
                } else {
                    self.refusals = 0;
                    say!(
                        "warden: {} -> restart {}/{} after {}ms",
                        self.name(),
                        self.watch.restarts(),
                        RESTART_LIMIT,
                        delay_ms
                    );
                }
                true
            }
        }
    }
}

/// Keeps what is to be kept: starts each again after it has ended, under its own
/// `libdriver::Watch` (the driver budget, cleared by an incarnation that served 60 s;
/// a start the seat broker refused is retried apart from it for 30 s). One loop serves
/// all, so an end is reaped whatever another waits for. The other services left running
/// are the warden's children too: one that exits is reaped here and named, and none is
/// restarted. Returns the warden's exit status once there is nothing to keep.
fn keep(residents: Residents, card_child: Option<Child>) -> i64 {
    supervise_residents(residents, card_child, |_| {})
}

// One reaper across all profiles. Retire a dependent watch before
// reporting a reaped PID. None means tracking failed, with no safe PID.
fn supervise_residents(residents: Residents, mut card_child: Option<Child>,
                       mut retired: impl FnMut(Option<i32>)) -> i64 {
    // The Child or the independent worker owns the sole writer to cardfs stdin. Never write to it
    // or pass it to a restarted service. Losing Warden closes it even if
    // no user code unwinds. Keep it through other children's restarts.
    // A card boot cannot outlive this server. Remember that verdict even
    // after retiring its PID, without abandoning the display or power key.
    let card_required = card_child.is_some();
    let Residents { mut kept, services, notice } = residents;
    while !kept.is_empty() || card_child.is_some() {
        let now = now_ms();
        let idle = kept.iter().filter_map(|k| k.watch.idle_ms(now)).min();
        if let Some(ms) = idle {
            listen(&mut kept, ms.min(READY_POLL_MS as u64) as u32);
        }
        if !reap(&mut kept, &services, &mut card_child, idle.is_none(), &mut retired) {
            break;
        }
        kept.retain_mut(|k| match k.watch.due(now_ms()) {
            Due::Start => k.begin(notice.as_ref()),
            Due::End => {
                k.end();
                true
            }
            Due::Nothing => true,
        });
    }
    i64::from(card_required)
}

/// Waits for at most `ms`, or until one that is not ready yet says something, and
/// takes what was said. No pipe reports that its writer has exited while another
/// holds it, so the caller looks for ends in between.
fn listen(kept: &mut [Kept], ms: u32) {
    let mut ps = PollSet::with_capacity(kept.len());
    for pipe in kept.iter().filter_map(|k| k.pipe()) {
        ps.add(pipe, PollEvents::READ);
    }
    let mut fds: Vec<i32> = Vec::new();
    let mut waited = false;
    if ps.len() != 0 {
        if let Ok(results) = ps.poll(PollTimeout::Millis(ms)) {
            // An error too: the read finds it, and that pipe is not asked again.
            fds.extend(results.map(|ev| ev.fd));
            waited = true;
        }
    }
    if !waited {
        let _ = sleep(Duration::from_millis(ms as u64));
    }
    for k in kept.iter_mut() {
        if k.pipe().is_some_and(|p| fds.contains(&p.as_raw_fd())) {
            k.hear();
        }
    }
}

/// Reaps every child that has ended; `wait`: waits for one where none has. False:
/// a blocking wait found no child. A card exit consumes just its own
/// PID. Drain the rest of the ready children in the same round.
fn reap(kept: &mut Vec<Kept>, services: &[(i32, String)], card_child: &mut Option<Child>,
        mut wait: bool, retired: &mut impl FnMut(Option<i32>)) -> bool {
    loop {
        let mut word: i32 = 0;
        let hang = if wait { 0 } else { libthyla_rs::T_WAIT_WNOHANG };
        // SAFETY: SVC wrapper; `word` outlives the call.
        let got = unsafe {
            libthyla_rs::t_wait_pid_for(-1, libthyla_rs::T_WAIT_PACKED | hang, &mut word)
        };
        if got <= 0 {
            if got == 0 && !wait {
                return true;
            }
            retired(None);
            // Lost track. Close the stop pipe before any console wait. The
            // PID is uncertain, so neither signal it nor claim a reap.
            if let Some(child) = card_child.take() {
                let pid = child.pid();
                drop(child);
                say!("warden: cannot track cardfs pid={}. Both disks unavailable until restart", pid);
            }
            if wait {
                say!("warden: no child left to keep (wait {}); exiting", got);
            }
            return !wait;
        }
        wait = false;
        retired(Some(got as i32));
        let code = if libthyla_rs::t_wait_if_exited(word) {
            Some(libthyla_rs::t_wait_exitstatus(word))
        } else {
            None
        };
        let signal = if libthyla_rs::t_wait_if_signaled(word) {
            Some(libthyla_rs::t_wait_termsig(word))
        } else {
            None
        };
        if card_child.as_ref().map(Child::pid) == Some(got as i32) {
            // Even a clean exit is permanent. Retire the stop pipe and PID.
            *card_child = None;
            if code == Some(0) {
                say!("warden: cardfs pid={} ended normally (code 0). Both disks closed until restart", got);
            } else {
                say!("warden: lost cardfs pid={} code={:?} signal={:?}. Both disks unavailable until restart",
                     got, code, signal);
            }
            continue;
        }
        let Some(i) = kept.iter().position(|k| k.pid == got as i32) else {
            let name = services.iter().find(|s| s.0 == got as i32).map(|s| s.1.as_str());
            say!(
                "warden: {} pid={} exited code={:?} signal={:?} (not restarted)",
                name.unwrap_or("child"),
                got,
                code,
                signal
            );
            continue;
        };
        let k = &mut kept[i];
        if k.start.is_some() {
            say!("warden: {} pid={} exited code={:?} before readiness", k.name(), got, code);
        } else {
            say!(
                "warden: {} pid={} exited code={:?} signal={:?} after {} ms",
                k.name(),
                got,
                code,
                signal,
                k.watch.served_ms(now_ms())
            );
        }
        if !k.ended(code) {
            kept.remove(i);
        }
    }
}

/// The normal compositor is a separate DMA-only leaf, never a child of the
/// hardware service. Kernel designation binds its actual process incarnation.
fn spawn_compositor(grant: &BoundResources) -> Option<Child> {
    let mut normal = grant.clone();
    normal.mmio.clear(); normal.irq.clear(); normal.pci = None; normal.pci_extra.clear();
    let Ok(desc) = normal.to_descriptor() else {
        say!("warden: compositor descriptor encode failed");
        return None;
    };
    let open_null = || OpenOptions::new().read(true).write(true).open("/dev/null");
    let (Ok(nin), Ok(nerr)) = (open_null(), open_null()) else {
        say!("warden: /dev/null open failed; cannot spawn the compositor");
        return None;
    };
    let mut cmd = Command::new("/bin/tapestryd");
    cmd.arg(desc).caps(T_CAP_HW_CREATE | T_CAP_CSPRNG_READ)
        .allowance(to_allowance(&normal))
        .perm(T_SPAWN_PERM_MAY_POST_SERVICE | libthyla_rs::T_SPAWN_PERM_SEAT_CLIENT)
        .stdin(Stdio::File(nin)).stdout(Stdio::Piped).stderr(Stdio::File(nerr));
    match cmd.spawn() {
        Ok(child) => Some(child),
        Err(error) => {
            say!("warden: compositor spawn failed {:?}", error);
            None
        }
    }
}

fn say_compositor_up(pid: i32) {
    say!("warden: Tapestry pid={} READY with DMA-only allowance", pid);
}

/// Start the compositor in the bind phase, and wait until it says READY: its pid.
/// One that ends before, or says nothing, is reaped here.
fn start_compositor(grant: &BoundResources) -> Option<i32> {
    let mut child = spawn_compositor(grant)?;
    match await_readiness(&mut child) {
        Readiness::Signalled(ref line) if line == "READY" => {
            say_compositor_up(child.pid());
            return Some(child.pid());
        }
        Readiness::Exited(status) => {
            say!(
                "warden: compositor pid={} exited code={:?} before readiness",
                child.pid(),
                status.code()
            );
        }
        _ => {
            say!("warden: compositor failed readiness");
            let _ = child.kill();
            let _ = child.wait();
        }
    }
    None
}

/// Spawn the driver for a conferred grant: the confer. Encodes the grant into the
/// argv descriptor + the kernel allowance (both from one `BoundResources`) and
/// spawns the driver narrowed, its stdout a pipe for the readiness line. The confer
/// inputs are recomputed each time (pure functions of the grant -- cheap; a restart
/// re-confers cleanly). `again`: an earlier run of this driver crashed or was ended.
fn spawn_driver(m: &Manifest, grant: &BoundResources, again: bool, words: &[String],
                notice: Option<&notice::Notice>) -> Result<Child, RunOutcome> {
    let mut cmd = driver_command(m, grant, again, words)?;
    if let Some(pair) = notice {
        if !pair.attach(&m.name, &mut cmd) {
            return Err(RunOutcome::HardFail);
        }
    }
    cmd.spawn().map_err(|e| {
        say!("warden: spawn {} failed {:?}", m.name, e);
        RunOutcome::HardFail
    })
}

// The CM4 owner also needs a private response pipe and, for the read
// test, a parent-held input. Keep all authority and stdio defaults here.
fn driver_command(m: &Manifest, grant: &BoundResources, again: bool, words: &[String]) -> Result<Command, RunOutcome> {
    let desc = match grant.to_descriptor() {
        Ok(d) => d,
        Err(e) => {
            say!("warden: descriptor encode for {} failed {:?}", m.name, e);
            return Err(RunOutcome::HardFail);
        }
    };
    let allow = to_allowance(grant);

    // The warden runs PRE-pivot, where the driver binaries live in the initrd's
    // bin/; spawn by ABSOLUTE path (resolved from root_spoor, the same base the
    // warden's /hw reads use) rather than by bare name, so resolution does not
    // depend on the per-Proc cwd. /bin/<name> names the same binary after the
    // pivot too.
    let bin = alloc::format!("/bin/{}", m.name);

    // H-4b-1: the manifest's named caps ride beside CAP_HW_CREATE -- each a
    // fork-grantable bit the warden itself holds (joey confers the set it may
    // pass down; I-2 keeps the chain monotone). The vocabulary is the
    // manifest parser's (an unknown name never parses), so this map is total.
    // Said, so the extra grant sits in the log beside the allowance it rides.
    fn cap_bit(c: libdriver::manifest::Cap) -> u64 {
        match c {
            libdriver::manifest::Cap::Csprng => T_CAP_CSPRNG_READ,
            libdriver::manifest::Cap::Power => T_CAP_POWER,
            libdriver::manifest::Cap::TcbDial => T_CAP_TCB_DIAL,
        }
    }
    let extra = m.caps.iter().fold(0u64, |acc, c| acc | cap_bit(*c));
    if extra != 0 {
        say!("warden: {} caps +{:#x} (manifest)", m.name, extra);
    }

    let mut cmd = Command::new(bin.as_str());
    // A shutdown-only keeper has no device. Confer an explicit empty
    // allowance (I-34 leaf) and omit hardware creation on every spawn.
    let hardware = if grant.compatible == card::SHUTDOWN { 0 } else { T_CAP_HW_CREATE };
    cmd.arg(desc).caps(hardware | extra).allowance(allow);
    for word in words {
        cmd.arg(word.as_str());
    }
    if again && m.name == "lictor" {
        cmd.arg(libdriver::supervise::RESTARTED_ARG);
    }
    // A persistent service serves a namespace -- it posts a /srv listener (netd
    // posts /srv/net for joey to mount at /net), which requires
    // PROC_FLAG_MAY_POST_SERVICE. The warden confers it here, one hop: joey
    // grants the warden the bit at spawn (joey is console-attached + holds it),
    // so the kernel's per-bit grant gate (console-attached OR already-holds)
    // lets the warden confer it without being console-attached itself (the
    // #827b one-hop delegation, extended joey->warden->netd). Gated on the
    // persistent lifecycle and a name in the manifest: a transient driver (the
    // DeviceRemoved demo) and one that serves nothing (power-key) are conferred
    // nothing -- the grant is exactly as narrow as the service that needs it.
    if m.lifecycle == Lifecycle::Persistent && m.serves_a_name() {
        // Boot-compiled designation, never a manifest-supplied permission.
        // Both seat processes remain hardware-allowance leaves.
        let seat = if m.name == "lictor" {
            libthyla_rs::T_SPAWN_PERM_SEAT_SERVICE
        } else { 0 };
        cmd.perm(T_SPAWN_PERM_MAY_POST_SERVICE | seat);
    }
    // Never Command's default Stdio::Inherit: the warden's own stdout is joey's
    // readiness pipe, which no driver may write. stderr is /dev/null.
    // stdin defaults to /dev/null except for the cardfs death watch
    // and the owner's explicit challenge pipe. stdout is a PIPE.
    // A driver writes one readiness line
    // ("READY") to it once it is up (the section-5 "serves its file" readiness
    // analog), so the warden can tell a long-lived service from a one-shot
    // proof.
    //
    // THE READINESS CONTRACT (5e-4 audit F3): a long-lived driver's FIRST stdout
    // line MUST be exactly "READY". All other driver diagnostics go to the
    // CONSOLE (t_putstr), never to stdout -- as netdev/crash-probe/menagerie-probe
    // do. A driver whose first stdout line is anything else is treated as
    // misbehaving (terminated + restarted per policy, bounded by RESTART_LIMIT --
    // the await_readiness/Signalled arm), since a chatty driver that races a log
    // line onto stdout would otherwise be misread as up. A finer "bad readiness
    // token" vs "crash" distinction is a v1.x nicety; the bound makes it safe.
    let open_null = || OpenOptions::new().read(true).write(true).open("/dev/null");
    let (Ok(nin), Ok(nerr)) = (open_null(), open_null()) else {
        say!("warden: /dev/null open failed; cannot spawn {}", m.name);
        return Err(RunOutcome::HardFail);
    };
    // Both the installed bind and the private comparisons reach this
    // point. The kernel passes only the read end at fd 0 to cardfs.
    let input = if m.name == "cardfs" { Stdio::Piped } else { Stdio::File(nin) };
    cmd.stdin(input).stdout(Stdio::Piped).stderr(Stdio::File(nerr));

    Ok(cmd)
}

/// One run attempt: start the driver and watch it declare itself. A `persistent`
/// one (`READY`) is left running past the bind phase; a `transient` service
/// (`READY`) is brought up then torn down via DeviceRemoved (revoke +
/// group-terminate); a one-shot proof (EOF, no line) is reaped for its exit code.
/// Returns the run's outcome; `supervise` applies the restart policy.
fn run_once(m: &Manifest, grant: &BoundResources, residents: &mut Residents, again: bool) -> RunOutcome {
    let mut child = match spawn_driver(m, grant, again, &[], residents.notice.as_ref()) {
        Ok(c) => c,
        Err(outcome) => return outcome,
    };
    let pid = child.pid();

    // Wait for the driver to declare itself: "READY" (a long-lived service still
    // holding its device) or an exit (a one-shot proof, or a bring-up crash).
    // We must NOT block reading the pipe to EOF: a live service may hold it
    // open for its whole life, and a driver that neither says READY nor exits
    // would hold the read.
    // await_readiness detects the exit via try_wait and polls only for the data.
    match await_readiness(&mut child) {
        Readiness::Exited(status) => {
            // One-shot proof completed (or a bring-up crash); already reaped. The
            // code distinguishes a clean exit (Up) from a crash (GaveUp/restart),
            // decided by the supervisor.
            say!(
                "warden: {} pid={} exited code={:?}",
                m.name,
                pid,
                status.code()
            );
            RunOutcome::Exited(status.code())
        }
        Readiness::Signalled(line) => {
            // A bring-up declared itself. Only "READY" is clean; any other line is
            // a misbehaving driver -- terminate + treat as a crash so the
            // supervisor restarts it per policy.
            if line != "READY" {
                say!(
                    "warden: {} pid={} signalled {:?} (expected READY) -> terminating",
                    m.name,
                    pid,
                    line
                );
                let _ = child.kill();
                let _ = child.wait();
                return RunOutcome::Exited(None);
            }
            match m.lifecycle {
                Lifecycle::Persistent => {
                    // A standing service (netd): leave it RUNNING. The Child is
                    // dropped un-waited -- Child::drop neither reaps nor kills
                    // (process.rs) -- so the service keeps serving past the bind
                    // phase. While the warden stays it reaps the service if it
                    // exits, and starts it again if it is one to keep (`keep`);
                    // once the warden exits it reparents to the orphan-adopter.
                    // Its hardware allowance is
                    // bound to its own Proc (confer-at-spawn, #160), not the
                    // warden's, so the warden's exit neither revokes the device nor
                    // reaps the service.
                    say!(
                        "warden: {} pid={} up (READY) -> serving (persistent; left running)",
                        m.name,
                        pid
                    );
                    if m.name == "lictor" {
                        let Some(pid) = start_compositor(grant) else {
                            let _ = child.kill();
                            let _ = child.wait();
                            return RunOutcome::Exited(None);
                        };
                        residents.kept.push(Kept::new(Keep::Compositor, pid, grant));
                    }
                    if m.is_kept() {
                        residents
                            .kept
                            .push(Kept::new(Keep::Driver(m.clone()), pid, grant));
                    } else {
                        residents.services.push((pid, m.name.clone()));
                    }
                    RunOutcome::Served
                }
                Lifecycle::Transient => {
                    // The warden owns this driver's lifecycle: demonstrate
                    // DeviceRemoved -- a forced group-terminate that revokes the
                    // allowance FIRST (atomic, #160) then cascades the death-wake.
                    // The driver, blocked in a death-interruptible wait, unwinds
                    // cleanly; the reap frees the slot's exclusive MMIO/IRQ/DMA
                    // claims (so a later claimant -- stratumd's virtio-blk
                    // post-pivot -- finds the bank free).
                    say!(
                        "warden: {} pid={} up (READY) -> DeviceRemoved (revoke + terminate)",
                        m.name,
                        pid
                    );
                    let _ = child.kill();
                    match child.wait() {
                        Ok(status) => {
                            say!(
                                "warden: {} pid={} torn down (status={:?})",
                                m.name,
                                pid,
                                status.code()
                            );
                            RunOutcome::Served
                        }
                        Err(e) => {
                            say!(
                                "warden: reap {} (pid={}) after teardown failed {:?}",
                                m.name,
                                pid,
                                e
                            );
                            RunOutcome::HardFail
                        }
                    }
                }
            }
        }
        Readiness::Timeout => {
            // A hung driver (neither signalled nor exited): terminate it and treat
            // it as a crash so the supervisor restarts it per policy (a hang may
            // be transient), bounded by the give-up limit.
            say!(
                "warden: {} pid={} gave no readiness/exit signal -> terminating",
                m.name,
                pid
            );
            let _ = child.kill();
            let _ = child.wait();
            RunOutcome::Exited(None)
        }
        Readiness::Untracked => {
            // Unreachable while every driver is spawned with a piped stdout, but
            // kill-then-reap defensively: a bare wait() on a long-lived driver
            // we cannot observe would block the warden forever. Structural -- not
            // a restart candidate.
            say!(
                "warden: {} pid={} could not be tracked for readiness -> terminating",
                m.name,
                pid
            );
            let _ = child.kill();
            let _ = child.wait();
            RunOutcome::HardFail
        }
    }
}
