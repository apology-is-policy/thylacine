//! One RAM comparison, one trusted PID 1 and one leave to write.
//! BOARD-STORAGE-DESIGN §13. The server bounds writes to partition 3.
//! PID 1 alone enforces the comparison, health, write list and verdict.
use super::*;
use crate::notice::{admit, Notice, Profile};
use libthyla_rs::{last_words, t_close, t_poll, t_read, TPollFd, T_POLLHUP, T_POLLIN};

const MIN_READ_NS: u64 = 30_000 * MS;
const CHECK_NS: u64 = 2_000 * MS;

// A successful reply must be followed by EOF. On any failure before it,
// close the report pipe before printing even if the console is blocked.
struct Report(bool);

impl Report {
    fn close(&mut self) -> Result<()> {
        if core::mem::take(&mut self.0) {
            // SAFETY: this single-threaded entry owns stdout and will not reuse it.
            if unsafe { t_close(1) } < 0 {
                return Err("cannot close write report");
            }
        }
        Ok(())
    }
}

enum Request {
    Starting,
    Waiting(u64),
    Pending,
    Granted,
    Closed,
}

impl Request {
    // No blocking read on the watch thread. PID 1 is the only writer.
    // A buffered byte at hangup is still data, never a clean end.
    fn inspect(&mut self) -> Result<()> {
        if matches!(self, Self::Closed) {
            return Ok(());
        }
        let mut p = TPollFd {
            fd: 0,
            events: T_POLLIN,
            revents: 0,
        };
        // SAFETY: one live poll descriptor for the whole call.
        match unsafe { t_poll(&mut p, 1, 0) } {
            0 if p.revents == 0 => return Ok(()),
            1 if p.revents == T_POLLHUP && matches!(self, Self::Granted) => {
                *self = Self::Closed;
                return Ok(());
            }
            1 if p.revents == T_POLLIN => {}
            _ => return Err("write request pipe lost"),
        }
        let Self::Waiting(earliest) = *self else {
            return Err("unexpected write request");
        };
        let mut bytes = [0; 2];
        // SAFETY: sole reader of the checked, readable pipe. Read at
        // most two bytes to distinguish a request from a longer message.
        let n = unsafe { t_read(0, bytes.as_mut_ptr(), bytes.len()) };
        if n != 1 || bytes[0] != b'?' {
            return Err("wrong write request");
        }
        if ordered_monotonic_ns() < earliest {
            return Err("write request before 30 seconds");
        }
        *self = Self::Pending;
        Ok(())
    }

    fn granted(&self) -> bool {
        matches!(self, Self::Granted | Self::Closed)
    }

    fn check(&mut self, keeper: &mut Watch, server: &mut Watch) -> Result<()> {
        keeper.live()?;
        self.inspect()?;
        if self.granted() {
            if server.0.is_some() {
                server.ended()?;
            }
            Ok(())
        } else {
            server.live()
        }
    }
}

fn supervise(
    keeper: &mut Watch,
    owner: &mut Watch,
    output: &mut File,
    server: &mut Watch,
    pair: &mut Notice,
    report: &mut Report,
    probe: &mut Deadline,
    ready_ms: &mut Option<u64>,
) -> Result<()> {
    let mut ps = PollSet::with_capacity(2);
    let mut request = Request::Starting;
    let mut ready = server.output()?;
    let begun = probe.last;
    receive(
        &mut ps,
        probe,
        &mut ready,
        Reply::CardReady,
        None,
        Some(output),
        || {
            owner.live()?;
            request.check(keeper, server)
        },
    )?;
    *ready_ms = Some((probe.last - begun) / MS);
    drop(ready);

    let mut checked = challenge(&mut ps, probe.last, owner, output, || {
        request.check(keeper, server)
    })?;
    let mut last = ordered_monotonic_ns();
    if last < checked || last - checked >= CHECK_NS {
        return Err("stale comparison at publication");
    }
    let earliest = last
        .checked_add(MIN_READ_NS)
        .ok_or("write clock overflow")?;
    let published = libthyla_rs::io::stdout().write_all(b"STAYING\n");
    // Only the server retains a writer, even if publication failed.
    pair.withdraw();
    published.map_err(|_| "cannot publish write comparison")?;
    request = Request::Waiting(earliest);

    loop {
        request.check(keeper, server)?;
        if server.0.is_none() {
            // A clean server exit is not itself a successful comparison.
            // Always ask again after that exit, even during a renewal.
            challenge(&mut ps, last, owner, output, || {
                keeper.live()?;
                request.inspect()
            })?;
            return Ok(());
        }
        owner.live()?;
        let now = ordered_monotonic_ns();
        if now < last {
            return Err("write watch clock reversed");
        }
        // Snapshot BEFORE starting the challenge. A request collected
        // during an ordinary renewal always needs a second, fresh answer.
        let granting = matches!(request, Request::Pending);
        if granting || now - checked >= CHECK_NS {
            checked = challenge(&mut ps, now, owner, output, || {
                request.check(keeper, server)
            })?;
            last = checked;
            if granting {
                request.check(keeper, server)?;
                owner.live()?;
                watch_on(&mut ps, output, PollTimeout::Zero)?;
                let at = ordered_monotonic_ns();
                if at < checked || at - checked >= CHECK_NS {
                    return Err("stale leave to write");
                }
                last = at;
                libthyla_rs::io::stdout()
                    .write_all(b"WRITE\n")
                    .map_err(|_| "cannot grant write")?;
                report.close()?;
                request = Request::Granted;
            }
        } else {
            let wait = (CHECK_NS - (now - checked))
                .div_ceil(MS)
                .min(u64::from(READY_POLL_MS));
            watch_on(&mut ps, output, PollTimeout::Millis(wait as u32))?;
            last = ordered_monotonic_ns();
            if last <= now {
                return Err("write watch clock stalled");
            }
        }
    }
}

fn comparison<const SIMULATED: bool>(
    report: &mut Report,
    ready_ms: &mut Option<u64>,
) -> Result<()> {
    let Some(mut pair) = admit(Profile::WriteComparison)? else {
        return Err("missing write comparison pipes");
    };
    let (provider, slot) = if SIMULATED {
        board::write_rehearsal(&Hardware)?
    } else {
        board::comparison(&Hardware)?
    };
    let &[(base, 0x100)] = slot.grant.mmio.as_slice() else {
        return Err("bad write slot grant");
    };
    let (key, empty) = card::shutdown()?;
    let mut keeper =
        Watch::new(start_required(&key, &empty, &[], None).ok_or("no shutdown keeper")?);
    let (child, mut reader, mut start) = launch_task::<SIMULATED>(&provider, "pool-record=3")?;
    with_owner(child, |owner, output| {
        let Some(CardWords::Pool(words)) = exchange(
            &mut start,
            output,
            Reply::OwnerReady(Contract::Pool),
            Some((&mut reader, base)),
            None,
            || {
                keeper.live()?;
                owner.live()
            },
        )?
        else {
            return Err("missing write owner record");
        };
        drop(reader);
        let args = words.map(String::from);
        quiet(output)?;
        owner.live()?;
        keeper.live()?;
        start.left()?;
        let mut probe = Deadline::new(READY_WAIT_MS)?;
        if probe.last < start.last {
            return Err("write probe clock reversed");
        }
        let mut server = Watch::new(
            spawn_driver(&slot.driver, &slot.grant, false, &args, Some(&pair))
                .map_err(|_| "cannot start writable cardfs")?,
        );
        // On every error drop the sole stop writer before attempting
        // to kill, wait, let the owner explain or print any diagnostic.
        let _stop = server
            .child()?
            .stdin
            .take()
            .ok_or("missing write stop pipe")?;
        supervise(
            &mut keeper,
            owner,
            output,
            &mut server,
            &mut pair,
            report,
            &mut probe,
            ready_ms,
        )
    })
}

fn run<const SIMULATED: bool>() -> i64 {
    last_words::withhold();
    let mut report = Report(true);
    let mut ready_ms = None;
    let result = comparison::<SIMULATED>(&mut report, &mut ready_ms);
    let closed = report.close();
    if let Some(ms) = ready_ms {
        say!("warden: cardfs ready after {} ms", ms);
    }
    match result.and(closed) {
        Ok(()) => 0,
        Err(why) => {
            say!("warden: discard write comparison: {}", why);
            1
        }
    }
}

pub fn write_comparison() -> i64 {
    run::<false>()
}

pub fn qemu_owner_write() -> i64 {
    say!("warden: QEMU ONLY RAM write comparison");
    run::<true>()
}
