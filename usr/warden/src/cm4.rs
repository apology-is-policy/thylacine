//! Private RAM and guest programs, never selected by Warden's installed entry.
//! BOARD-STORAGE-DESIGN §§11–13. Only the dedicated write comparison
//! and QEMU pool examples can start writable cardfs. The diagnostic cannot start it.

#[path = "write.rs"]
mod write;
pub use write::{qemu_owner_write, write_comparison};

#[path = "pool.rs"]
mod pool;
pub use pool::qemu_owner_card;

use super::libthyla_rs;
use super::{
    board, card, driver_command, spawn_driver, start_required, stop_required, Hardware,
    READY_POLL_MS,
};
// Deadlines and rollback detection can take adjacent samples. Always
// order the counter here, including when ordered-counter is disabled.
use libthyla_rs::time::ordered_monotonic_ns;
use super::{sleep, Child, Duration, File, PollEvents, PollSet, PollTimeout, Stdio};
use super::{Read, Write};
use alloc::string::String;
use libdriver::supervise::READY_WAIT_MS;

type Result<T> = core::result::Result<T, &'static str>;
const MS: u64 = 1_000_000;

// A periodic firmware query may already be in flight when we send '?'.
// Allow three seconds for it and three for the fresh query, plus margin.
// One deadline covers both and every reply fragment. EOF still revokes
// immediately, even during the first query (BOARD-STORAGE-DESIGN §12).
const SAME_WAIT_MS: u64 = 8_000;

// Own each child until reaped. There is no any-child wait here. On a
// wait error the PID may no longer be ours, so never signal it again.
struct Watch(Option<Child>);

impl Watch {
    fn new(child: Child) -> Self {
        Self(Some(child))
    }

    fn child(&mut self) -> Result<&mut Child> {
        self.0.as_mut().ok_or("lost child")
    }

    // A nonzero exit is still a positive reap. Preserve that distinction
    // when waiting for a refusing owner to finish its diagnostic.
    fn completion(&mut self) -> Result<Option<bool>> {
        match self.child()?.try_wait() {
            Ok(None) => Ok(None),
            Ok(Some(status)) => {
                self.0.take();
                Ok(Some(status.success()))
            }
            Err(_) => {
                self.0.take();
                Err("cannot track child")
            }
        }
    }

    fn ended(&mut self) -> Result<bool> {
        match self.completion()? {
            None => Ok(false),
            Some(true) => Ok(true),
            Some(false) => Err("child failed"),
        }
    }

    fn live(&mut self) -> Result<()> {
        if self.ended()? {
            return Err("required child exited");
        }
        Ok(())
    }

    fn output(&mut self) -> Result<File> {
        self.child()?.stdout.take().ok_or("no readiness pipe")
    }
}

impl Drop for Watch {
    fn drop(&mut self) {
        if let Some(child) = self.0.take() {
            stop_required(child);
        }
    }
}

struct Deadline {
    last: u64,
    end: u64,
}

impl Deadline {
    fn new(ms: u64) -> Result<Self> {
        let last = ordered_monotonic_ns();
        if last == 0 {
            return Err("no monotonic clock");
        }
        Ok(Self {
            last,
            end: last.checked_add(ms * MS).ok_or("deadline overflow")?,
        })
    }

    fn left(&mut self) -> Result<u32> {
        let now = ordered_monotonic_ns();
        if now < self.last {
            return Err("board clock lost or reversed");
        }
        if now >= self.end {
            return Err("board deadline expired");
        }
        self.last = now;
        Ok((self.end - now).div_ceil(MS).min(u64::from(READY_POLL_MS)) as u32)
    }
}

// Warden selects the contract before spawning the provider. The record
// cannot select its own authority or turn a read grant into a pool grant.
#[derive(Clone, Copy)]
enum Contract {
    Read,
    Pool,
}

enum CardWords {
    Read([&'static str; 3]),
    Pool([&'static str; 2]),
}

// A closed pipe can precede child exit. Report the missing reply
// without claiming that the process is dead or attempting another read.
enum Reply {
    OwnerReady(Contract),
    CardReady,
    Same,
}

// One bounded read per readable poll, including HUP. Never read a second
// time to finish a partial line. The owner's stdout is reused for SAME,
// so accepting a prefix and discarding the remainder would lose framing.
fn exchange(
    until: &mut Deadline,
    output: &mut File,
    reply: Reply,
    record: Option<(&mut File, u64)>,
    withdrawn: Option<&File>,
    live: impl FnMut() -> Result<()>,
) -> Result<Option<CardWords>> {
    receive(&mut PollSet::with_capacity(2), until, output, reply, record, withdrawn, live)
}

// The writable QEMU watcher keeps one poll set for its lifetime.
fn receive(
    ps: &mut PollSet,
    until: &mut Deadline,
    output: &mut File,
    reply: Reply,
    record: Option<(&mut File, u64)>,
    withdrawn: Option<&File>,
    mut live: impl FnMut() -> Result<()>,
) -> Result<Option<CardWords>> {
    let (mut expected, closed): (&[u8], _) = match reply {
        Reply::OwnerReady(_) => (b"READY\n", "owner closed stdout before READY"),
        Reply::CardReady => (b"READY\n", "cardfs closed stdout before READY"),
        Reply::Same => (b"SAME\n", "owner closed stdout before SAME"),
    };
    let mut record = record;
    let mut receiver = emc1::Receiver::default();
    let mut words = None;
    loop {
        live()?;
        let ms = until.left()?;
        if expected.is_empty() && record.is_none() {
            return Ok(words);
        }
        ps.clear();
        if !expected.is_empty() {
            ps.add(output, PollEvents::READ);
        }
        if let Some((pipe, _)) = record.as_ref() {
            ps.add(&**pipe, PollEvents::READ);
        }
        // During the card probe the owner can withdraw by closing stdout
        // before reporting a fault to a possibly blocked console.
        if let Some(owner) = withdrawn {
            ps.add(owner, PollEvents::READ);
        }
        let before = until.last;
        let events = ps
            .poll(PollTimeout::Millis(ms))
            .map_err(|_| "board poll failed")?;
        until.left()?;
        let mut idle = true;
        for event in events {
            idle = false;
            if withdrawn.is_some_and(|o| o.as_raw_fd() == event.fd) {
                return Err("owner withdrew during probe");
            }
            if event.is_err() || !(event.is_readable() || event.is_hup()) {
                return Err("board pipe error");
            }
            if event.fd == output.as_raw_fd() && !expected.is_empty() {
                let mut buf = [0; 64];
                let n = output
                    .read(&mut buf)
                    .map_err(|_| "cannot read board line")?;
                if n == 0 {
                    return Err(closed);
                }
                if !expected.starts_with(&buf[..n]) {
                    return Err("wrong board line");
                }
                expected = &expected[n..];
            } else if let Some((pipe, base)) = record.as_mut() {
                if event.fd != pipe.as_raw_fd() {
                    return Err("unknown board pipe");
                }
                let mut buf = [0; emc1::SIZE + 1];
                let n = pipe.read(&mut buf).map_err(|_| "cannot read owner record")?;
                if n == 0 {
                    let record_bytes = core::mem::take(&mut receiver);
                    words = Some(match reply {
                        Reply::OwnerReady(Contract::Read) => CardWords::Read(record_bytes.finish(*base).ok_or("invalid EMC1")?),
                        Reply::OwnerReady(Contract::Pool) => CardWords::Pool(record_bytes.finish_pool(*base).ok_or("invalid EMC2")?),
                        _ => return Err("unexpected owner record"),
                    });
                    record = None;
                } else if !receiver.feed(&buf[..n]) {
                    return Err("long owner record");
                }
            } else {
                return Err("unknown board pipe");
            }
        }
        // A timeout must advance the clock. Adjacent reads of data can
        // legitimately share a tick, but a full idle poll must not.
        if idle && until.last == before {
            return Err("board clock stalled");
        }
    }
}

// A record owner withdraws stdout before explaining a refusal on the
// console. The card server lives inside run, so its stop always precedes
// this grace period. A hung-up pipe stays hung up even after reading EOF.
// Never signal a PID that ended or whose targeted wait failed.
fn with_owner(child: Child, run: impl FnOnce(&mut Watch, &mut File) -> Result<()>) -> Result<()> {
    let mut owner = Watch::new(child);
    let mut output = owner.output()?;
    let result = run(&mut owner, &mut output);
    if result.is_err() && owner.0.is_some() {
        let _ = finish_report(&mut owner, &output);
    }
    result
}

fn finish_report(owner: &mut Watch, output: &File) -> Result<()> {
    let mut ps = PollSet::with_capacity(1);
    ps.add(output, PollEvents::READ);
    if !ps
        .poll(PollTimeout::Zero)
        .map_err(|_| "cannot check withdrawal")?
        .any(|e| e.is_hup())
    {
        return Ok(());
    }
    wait_for_report(owner)
}

// Only after the server is gone. An owner that withdrew stdout is
// allowed to finish its diagnostic. A blocked console cannot delay
// withdrawal. Losing the wait consumes the PID even during this grace.
fn wait_for_report(owner: &mut Watch) -> Result<()> {
    let mut until = Deadline::new(1_000)?;
    // Bound attempts as well as time, even on repeated early wakeups.
    for _ in 0..1_000u32.div_ceil(READY_POLL_MS) {
        if owner.completion()?.is_some() {
            return Ok(());
        }
        let ms = until.left()?;
        sleep(Duration::from_millis(u64::from(ms))).map_err(|_| "owner wait failed")?;
        let now = ordered_monotonic_ns();
        if now <= until.last {
            return Err("owner wait clock stalled");
        }
        until.last = now;
    }
    owner.completion()?;
    Ok(())
}

// The first diagnostic has neither an inherited descriptor nor a card
// grant. READY means the diagnostic began. Only its exit ends the run.
fn ask() -> Result<()> {
    let b = board::diagnostic(&Hardware)?;
    say!(
        "warden: board-owner ask-only mmio={:#x}+{:#x} page=0xfe00b000 dma-max={} no card",
        b.grant.mmio[0].0,
        b.grant.mmio[0].1,
        b.grant.dma_max
    );
    let mut start = Deadline::new(READY_WAIT_MS)?;
    let child = spawn_driver(&b.driver, &b.grant, false, &["ask-only".into()], None)
        .map_err(|_| "cannot start board diagnostic")?;
    with_owner(child, |owner, stdout| {
        exchange(&mut start, stdout, Reply::OwnerReady(Contract::Read), None, None, || {
            owner.live()
        })?;
        let mut run = Deadline::new(75_000)?;
        while !owner.ended()? {
            let ms = run.left()?;
            let before = run.last;
            sleep(Duration::from_millis(u64::from(ms))).map_err(|_| "diagnostic wait failed")?;
            run.left()?;
            if run.last == before {
                return Err("diagnostic clock stalled");
            }
        }
        run.left()?;
        Ok(())
    })
}

pub fn ask_only() -> i64 {
    if super::notice::admit(super::notice::Profile::NoCard).is_err() {
        say!("warden: wrong private card notice profile");
        return 1;
    }
    match ask() {
        Ok(()) => 0,
        Err(why) => {
            say!("warden: board diagnostic failed: {}", why);
            1
        }
    }
}

fn quiet(output: &File) -> Result<()> {
    watch_output(output, PollTimeout::Zero)
}

// EOF revokes the record even while the owner is still alive. Any
// other event outside an exchange is an error too.
fn watch_output(output: &File, timeout: PollTimeout) -> Result<()> {
    watch_on(&mut PollSet::with_capacity(1), output, timeout)
}

fn watch_on(ps: &mut PollSet, output: &File, timeout: PollTimeout) -> Result<()> {
    ps.clear();
    ps.add(output, PollEvents::READ);
    if let Some(event) = ps.poll(timeout).map_err(|_| "owner poll failed")?.next() {
        return Err(if event.is_hup() {
            "owner closed stdout"
        } else {
            "unexpected owner output"
        });
    }
    Ok(())
}

// The sole writer has no requests outstanding. Refuse unsolicited output
// before asking for a fresh observation. Even if the owner dies between
// the poll and write, the native runtime masks the pipe note (EPIPE).
fn confirm(owner: &mut Watch, output: &mut File, live: impl FnMut() -> Result<()>) -> Result<()> {
    confirm_time(owner, output, live).map(|_| ())
}

fn confirm_time(
    owner: &mut Watch,
    output: &mut File,
    live: impl FnMut() -> Result<()>,
) -> Result<u64> {
    challenge(&mut PollSet::with_capacity(1), 0, owner, output, live)
}

// The write comparison reuses one poll set and carries the last watch
// sample across each new deadline. No allocation during supervision.
fn challenge(
    ps: &mut PollSet,
    floor: u64,
    owner: &mut Watch,
    output: &mut File,
    mut live: impl FnMut() -> Result<()>,
) -> Result<u64> {
    let mut until = Deadline::new(SAME_WAIT_MS)?;
    if until.last < floor {
        return Err("challenge clock reversed");
    }
    owner.live()?;
    live()?;
    watch_on(ps, output, PollTimeout::Zero)?;
    owner
        .child()?
        .stdin
        .as_mut()
        .ok_or("owner input closed")?
        .write_all(b"?")
        .map_err(|_| "cannot ask owner")?;
    receive(ps, &mut until, output, Reply::Same, None, None, || {
        live()?;
        owner.live()
    })?;
    watch_on(ps, output, PollTimeout::Zero)?;
    live()?;
    owner.live()?;
    until.left()?;
    Ok(until.last)
}

fn launch_owner<const EMULATED_OWNER: bool>(
    provider: &board::Binding,
    contract: Contract,
) -> Result<(Child, File, Deadline)> {
    let task = match contract {
        Contract::Read => "record=3",
        Contract::Pool if EMULATED_OWNER => "pool-record=3",
        Contract::Pool => return Err("physical pool not enabled"),
    };
    launch_task::<EMULATED_OWNER>(provider, task)
}

// The private write entry supplies its own fixed task. No caller passes
// a word acquired from the environment, device tree or owner.
fn launch_task<const EMULATED_OWNER: bool>(
    provider: &board::Binding,
    task: &'static str,
) -> Result<(Child, File, Deadline)> {
    let (reader, writer) = libthyla_rs::process::pipe().map_err(|_| "cannot make owner pipe")?;
    let mut cmd = driver_command(
        &provider.driver,
        &provider.grant,
        false,
        &[task.into()],
    )
    .map_err(|_| "cannot prepare owner")?;
    if EMULATED_OWNER {
        // driver_command normally gives a driver hardware creation.
        // Explicitly replace that mask before spawn. The manifest also
        // confers an empty allowance and no service posting permission.
        cmd.caps(0);
        say!("warden: board-owner {} no hardware, DMA or driver rights", task);
    } else {
        say!(
            "warden: board-owner {} mmio={:#x}+{:#x} page=0xfe00b000 dma-max={}",
            task,
            provider.grant.mmio[0].0,
            provider.grant.mmio[0].1,
            provider.grant.dma_max
        );
    }
    cmd.stdin(Stdio::Piped).inherit_fd(writer.as_raw_fd());
    let start = Deadline::new(READY_WAIT_MS)?;
    let child = cmd.spawn().map_err(|_| "cannot start owner")?;
    drop(writer);
    Ok((child, reader, start))
}

fn compare<const EMULATED_OWNER: bool>() -> Result<()> {
    // The calling example fixes the choice at link time. Never fall
    // through from failed physical discovery to a simulated provider.
    let (provider, slot, die) = if EMULATED_OWNER {
        board::owner_rehearsal(&Hardware)?
    } else {
        let (owner, slot) = board::comparison(&Hardware)?;
        (owner, slot, false)
    };
    let &[(base, 0x100)] = slot.grant.mmio.as_slice() else {
        return Err("bad slot grant");
    };

    // No ordinary binds, bus drivers or restarts in this RAM image.
    // Reverse drop order on failure stops the consumer before its owner.
    let (key, empty) = card::shutdown()?;
    let mut keeper = Watch::new(start_required(&key, &empty, &[], None).ok_or("no shutdown keeper")?);
    let (child, mut reader, mut start) = launch_owner::<EMULATED_OWNER>(&provider, Contract::Read)?;
    with_owner(child, |owner, output| {
        let Some(CardWords::Read(words)) = exchange(
            &mut start,
            output,
            Reply::OwnerReady(Contract::Read),
            Some((&mut reader, base)),
            None,
            || {
                keeper.live()?;
                owner.live()
            },
        )? else {
            return Err("no read-only owner record");
        };
        let words = words.map(String::from);
        drop(reader);
        say!(
            "warden: cardfs mmio={:#x}+0x100 irq=none dma=none restart=never read-only",
            base
        );
        quiet(output)?;
        keeper.live()?;
        owner.live()?;
        start.left()?;
        serve_read(&mut keeper, &slot, words, Some((owner, output)), die)
    })
}

// Only the separate rehearsal entry can supply the synthetic rate.
// The shared transaction has no writable mode. The server belongs to
// this scope so unwinding always stops it before either caller's children.
fn serve_read(
    keeper: &mut Watch,
    slot: &board::Binding,
    words: [String; 3],
    witness: Option<(&mut Watch, &mut File)>,
    die: bool,
) -> Result<()> {
    let mut witness = witness;
    let mut probe = Deadline::new(READY_WAIT_MS)?;
    let mut server = Watch::new(
        spawn_driver(&slot.driver, &slot.grant, false, &words, None)
            .map_err(|_| "cannot start cardfs")?,
    );
    // Take stdout only. The server Watch retains the unique stdin
    // writer until we have reaped cardfs or lost track of it.
    let mut ready = server.output()?;
    // cardfs posts before READY. The PID 1 comparison program must wait
    // for STAYING before opening it and withhold its result until exit.
    if let Some((owner, output)) = &mut witness {
        exchange(
            &mut probe,
            &mut ready,
            Reply::CardReady,
            None,
            Some(&**output),
            || {
                keeper.live()?;
                owner.live()?;
                server.live()
            },
        )?;
        confirm(owner, output, || {
            keeper.live()?;
            server.live()
        })?;
    } else {
        exchange(&mut probe, &mut ready, Reply::CardReady, None, None, || {
            keeper.live()?;
            server.live()
        })?;
    }
    drop(ready);
    let mut last = ordered_monotonic_ns();
    if last < probe.last {
        return Err("card watch lost its clock");
    }
    libthyla_rs::io::stdout()
        .write_all(b"STAYING\n")
        .map_err(|_| "cannot report card")?;
    // SAFETY: this program owns stdout, and there are no more writers.
    if unsafe { libthyla_rs::t_close(1) } < 0 {
        return Err("cannot close publication pipe");
    }
    let published = ordered_monotonic_ns();
    if published < last {
        return Err("card publication lost its clock");
    }
    let mut checked = last;
    last = published;
    while server.0.is_some() && !server.ended()? {
        keeper.live()?;
        if die && last - published >= 3_000 * MS {
            // Only the owner rehearsal with a healthy fixture. Exit with
            // cardfs live, bypassing Watch::drop and every explicit kill.
            // SAFETY: this ends our own process and does not return.
            unsafe { libthyla_rs::t_exit_group(1) }
        }
        if let Some((owner, output)) = &mut witness {
            // An open pipe is not progress. Challenge even an idle server's
            // owner, with one outstanding byte and the same eight-second
            // bound as at publication. Reap an exit during the exchange.
            // A clean exit still needs a new, post-exit observation below.
            if last - checked >= 2_000 * MS {
                confirm(owner, output, || {
                    keeper.live()?;
                    if server.0.is_some() {
                        server.ended()?;
                    }
                    Ok(())
                })?;
                let now = ordered_monotonic_ns();
                if now < last {
                    return Err("card challenge lost its clock");
                }
                checked = now;
                last = now;
                continue;
            }
            owner.live()?;
            watch_output(output, PollTimeout::Millis(READY_POLL_MS))?;
        } else {
            sleep(Duration::from_millis(u64::from(READY_POLL_MS)))
                .map_err(|_| "card watch failed")?;
        }
        let now = ordered_monotonic_ns();
        if now <= last {
            return Err("card watch clock stalled");
        }
        last = now;
    }
    if die {
        return Err("cardfs ended before the planned Warden exit");
    }
    // A clean server exit proves only that the client disconnected.
    // PID 1 must additionally have verified the bytes it received.
    match witness {
        Some((owner, output)) => confirm(owner, output, || keeper.live()),
        None => keeper.live(),
    }
}

/// For the dedicated RAM comparison client only. Neither installed
/// Warden nor the diagnostic selects this path. No writable mode.
pub fn read_only() -> i64 {
    if super::notice::admit(super::notice::Profile::Comparison).is_err() {
        say!("warden: wrong private card notice profile");
        return 1;
    }
    match compare::<false>() {
        Ok(()) => 0,
        Err(why) => {
            say!("warden: discard board comparison: {}", why);
            1
        }
    }
}

/// Exercise the record, stdin challenges and withdrawal with a fake
/// firmware transport. The actual owner example has no hardware.
pub fn qemu_owner_read_only() -> i64 {
    if super::notice::admit(super::notice::Profile::Comparison).is_err() {
        say!("warden: wrong private card notice profile");
        return 1;
    }
    say!("warden: QEMU ONLY owner rehearsal");
    match compare::<true>() {
        Ok(()) => 0,
        Err(why) => {
            say!("warden: discard owner rehearsal: {}", why);
            1
        }
    }
}

fn rehearse() -> Result<()> {
    let slot = board::rehearsal(&Hardware)?;
    let (key, empty) = card::shutdown()?;
    let mut keeper = Watch::new(start_required(&key, &empty, &[], None).ok_or("no shutdown keeper")?);
    let words = [
        "emmc2-hz=100000000-100000000".into(),
        "emmc2-io-mv=3300".into(),
        "read-only".into(),
    ];
    serve_read(&mut keeper, &slot, words, None, false)
}

/// For the emulator's comparison client alone. No mailbox or write access.
pub fn qemu_read_only() -> i64 {
    if super::notice::admit(super::notice::Profile::Comparison).is_err() {
        say!("warden: wrong private card notice profile");
        return 1;
    }
    say!("warden: QEMU ONLY read rehearsal, synthetic 100 MHz and 3.3 V");
    match rehearse() {
        Ok(()) => 0,
        Err(why) => {
            say!("warden: discard emulator comparison: {}", why);
            1
        }
    }
}
