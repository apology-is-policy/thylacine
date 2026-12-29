//! Writable owner rehearsal (BOARD-STORAGE-DESIGN §12). Only the example
//! calls this entry. The simulated provider has no hardware allowance.
use super::*;
use alloc::sync::Arc;
use crate::{bind, keeper_alive, notice, publish, require_shutdown, supervise_residents, Residents};
use libthyla_rs::{
    err::Error,
    service_worker::{Control, ServiceWorker},
    sync::Mutex,
};

pub fn qemu_owner_card() -> i64 {
    // A panic must reach group exit without parking on a trusted console
    // while this process owns the stop writer. Only this example opts in.
    libthyla_rs::last_words::withhold();
    say!("warden: QEMU ONLY writable card with simulated owner");
    let (provider, slot) = match board::owner_pool(&Hardware) {
        Ok(pair) => pair,
        Err(why) => {
            say!("warden: writable owner rehearsal refused: {}", why);
            return 1;
        }
    };
    let Ok(Some(pair)) = notice::admit(notice::Profile::Installed) else {
        say!("warden: writable owner rehearsal needs the card notice pair");
        return 1;
    };
    bind(Some(pair), |residents| finish(residents, &provider, &slot))
}

// Before publication the main thread alone checks all three children by
// PID. A lost wait consumes a Watch, so rollback never signals a stale PID.
fn finish(mut residents: Residents, provider: &board::Binding, slot: &board::Binding) -> i64 {
    let Some((pid, started)) = require_shutdown(&mut residents) else {
        say!("warden: owner rehearsal needs a shutdown keeper");
        return 1;
    };
    let mut keeper = Watch(started);
    let mut pending = Pending {
        owner: Watch(None),
        output: None,
        reason: Arc::new(Mutex::new(None)),
    };
    let result = start(&mut residents, provider, slot, &mut pending, || {
        if keeper_alive(pid) {
            return Ok(());
        }
        keeper.0.take();
        Err("lost shutdown keeper during owner startup")
    });
    let (server, owner, worker) = match result {
        Ok(active) => active,
        Err(why) => {
            if let Some(pair) = &mut residents.notice { pair.withdraw(); }
            // new() can time out after spawning, before returning a
            // handle. Its internal Drop retains State on a failed join.
            // Never log, lock or continue with such a worker outstanding.
            if Arc::get_mut(&mut pending.reason).is_none() {
                // SAFETY: terminate only this Warden.
                unsafe { libthyla_rs::t_exit_group(1) }
            }
            // The server guard has already unwound. If stdout was
            // transferred, there is no longer a pipe to test for HUP.
            // In that case the same bounded wait covers a late refusal.
            if pending.owner.0.is_some() {
                if let Some(output) = &pending.output {
                    let _ = finish_report(&mut pending.owner, output);
                } else {
                    let _ = wait_for_report(&mut pending.owner);
                }
            }
            drop(pending.owner);
            drop(keeper);
            let detail = *pending.reason.lock();
            say!("warden: writable owner startup failed: {}", detail.unwrap_or(why));
            return 1;
        }
    };
    // Hand the keeper back to the ordinary restart policy. Never take
    // ownership of an already resident physical key during rollback.
    keeper.0.take();
    let server_pid = server.pid();
    let owner_pid = owner.pid();
    let reason = pending.reason;
    let mut running = Some((worker, owner));
    say!("warden: cardfs pid={} up (READY) -> serving /srv/card with board-owner pid={}",
         server_pid, owner_pid);
    supervise_residents(residents, Some(server), |retired| {
        if retired.is_some_and(|p| p != server_pid && p != owner_pid) {
            return;
        }
        let Some((worker, owner)) = running.take() else { return };
        // Join before consulting the reason. Never retain the lock over a
        // PID wait, signal or log. A failed join ends this Warden silently.
        drop(worker);
        let why = *reason.lock();
        let fate = if retired == Some(server_pid) {
            // Only a positively reaped server leaves a tracked owner.
            let mut owner = Watch::new(owner);
            let report = wait_for_report(&mut owner);
            let fate = if owner.0.is_some() {
                "stop requested"
            } else if report.is_ok() {
                "exited"
            } else {
                "untracked"
            };
            drop(owner);
            fate
        } else if retired == Some(owner_pid) {
            "reaped"
        } else {
            "untracked"
        };
        if let Some(why) = why {
            say!("warden: slot watch ended (owner pid={} {}): {}", owner_pid, fate, why);
        }
    })
}

// Per launch, never reused. The worker stores a fixed string only after
// closing the stop pipe. A successful join precedes the supervisor read.
type Reason = Arc<Mutex<Option<&'static str>>>;

struct Pending {
    owner: Watch,
    output: Option<File>,
    reason: Reason,
}

// Also cover rollback between worker startup and successful publication.
// ServiceWorker::drop alone cannot report a join error to its caller.
struct Worker(ServiceWorker<State>);

// Keep the second reference in the runtime's state for its full lifetime,
// including after watch takes the pipes and until shutdown frees State.
struct State {
    pipes: Mutex<Option<Pipes>>,
    reason: Reason,
}

impl Drop for Worker {
    fn drop(&mut self) {
        if self.0.shutdown().is_err() {
            // SAFETY: terminate only this Warden, without a console wait.
            unsafe { libthyla_rs::t_exit_group(1) }
        }
    }
}

fn start(
    residents: &mut Residents,
    provider: &board::Binding,
    slot: &board::Binding,
    pending: &mut Pending,
    mut keeper: impl FnMut() -> Result<()>,
) -> Result<(Child, Child, Worker)> {
    let &[(base, 0x100)] = slot.grant.mmio.as_slice() else {
        return Err("bad slot grant");
    };
    keeper()?;
    let (child, mut record, mut startup) = launch_owner::<true>(provider)?;
    let owner = &mut pending.owner;
    *owner = Watch::new(child);
    let output = pending.output.insert(owner.output()?);
    let [hz, mv, "read-only"] = exchange(
        &mut startup,
        output,
        Reply::OwnerReady,
        Some((&mut record, base)),
        None,
        || { keeper()?; owner.live() },
    )?.ok_or("missing EMC1")? else {
        return Err("unexpected EMC1 profile");
    };
    drop(record);
    // This is the only conversion to a writable profile. Both values
    // come from the complete, base-checked EMC1 record. The read-only
    // experiments still pass all three words through unchanged.
    let words = [String::from(hz), String::from(mv)];
    let pair = residents.notice.as_ref().ok_or("missing card notice")?;
    quiet(output)?;
    owner.live()?;
    keeper()?;
    startup.left()?;
    let mut probe = Deadline::new(READY_WAIT_MS)?;
    let mut server = Watch::new(
        spawn_driver(&slot.driver, &slot.grant, false, &words, Some(pair))
            .map_err(|_| "cannot start writable cardfs")?,
    );
    let mut ready = server.output()?;
    exchange(
        &mut probe,
        &mut ready,
        Reply::CardReady,
        None,
        Some(output),
        || { keeper()?; owner.live()?; server.live() },
    )?;
    drop(ready);
    let checked = confirm_time(owner, output, || { keeper()?; server.live() })?;
    if checked < probe.last {
        return Err("card probe lost its clock");
    }

    // Move, never duplicate. During worker startup and on every return
    // before publication the stop writer is owned by exactly one value.
    let pipes = Pipes {
        checked,
        stop: server.child()?.stdin.take().ok_or("missing stop pipe")?,
        input: owner.child()?.stdin.take().ok_or("missing challenge pipe")?,
        output: pending.output.take().ok_or("missing owner reply pipe")?,
    };
    let state = State {
        pipes: Mutex::new(Some(pipes)),
        reason: pending.reason.clone(),
    };
    let worker = Worker(ServiceWorker::new(state, watch)
        .map_err(|_| "cannot start owner watch")?);
    keeper()?;
    owner.live()?;
    server.live()?;
    worker.0.check().map_err(|_| "owner watch lost before publication")?;
    // The setup wait must not buy an extension of the last good reply.
    fresh(checked)?;
    if !publish(residents) {
        return Err("cannot publish writable card");
    }
    // SAFETY: publication is the sole use of this Warden's stdout.
    if unsafe { libthyla_rs::t_close(1) } < 0 {
        return Err("cannot close writable publication pipe");
    }
    Ok((server.0.take().unwrap(), owner.0.take().unwrap(), worker))
}

// No other thread waits here, speaks to the owner, or touches this
// server's stdin. The error path drops stop before reporting to the
// ServiceWorker framework. In particular, the console is never involved.
struct Pipes {
    checked: u64,
    stop: File,
    input: File,
    output: File,
}

const RENEW_NS: u64 = 2_000 * MS;

fn fresh(checked: u64) -> Result<()> {
    let now = ordered_monotonic_ns();
    if checked == 0 || now < checked || now.saturating_sub(checked) >= RENEW_NS {
        return Err("stale owner at handoff");
    }
    Ok(())
}

fn watch(state: &State, control: &Control) -> core::result::Result<(), Error> {
    let mut pipes = state.pipes.lock().take().ok_or(Error::Io)?;
    let mut set = PollSet::with_capacity(1);
    let result = (|| {
        watch_on(&mut set, &pipes.output, PollTimeout::Zero)?;
        fresh(pipes.checked)?;
        control.ready().map_err(|_| "cannot acknowledge owner watch")?;
        monitor(&mut set, &mut pipes, || control.stopping())
    })();
    drop(pipes.stop);
    result.map_err(|why| {
        *state.reason.lock() = Some(why);
        Error::Io
    })
}

// At most one byte outstanding to an empty pipe. The shared receiver
// checks cancellation and the original deadline between every fragment.
// Keep the preallocated poll set across challenges. No allocation, wait
// for a child or diagnostic on this path.
fn monitor(ps: &mut PollSet, pipes: &mut Pipes, stopping: impl Fn() -> bool) -> Result<()> {
    let mut checked = pipes.checked;
    let mut last = checked;
    if last == 0 { return Err("no clock for owner watch"); }
    while !stopping() {
        let now = ordered_monotonic_ns();
        if now < last { return Err("owner watch clock reversed"); }
        if now - checked >= RENEW_NS {
            let mut deadline = Deadline::new(SAME_WAIT_MS)?;
            if deadline.last < now { return Err("owner challenge clock reversed"); }
            watch_on(ps, &pipes.output, PollTimeout::Zero)?;
            if pipes.input.write_all(b"?").is_err() {
                // Withdrawal can race the preflight poll.
                watch_on(ps, &pipes.output, PollTimeout::Zero)?;
                return Err("cannot ask live owner");
            }
            // Only cancellation observed inside receive is a clean stop.
            // A later shutdown must not erase a fault we already saw.
            let mut cancelled = false;
            let reply = receive(ps, &mut deadline, &mut pipes.output, Reply::Same, None, None, || {
                cancelled = stopping();
                if cancelled { Err("owner watch stopped") } else { Ok(()) }
            });
            if cancelled { return Ok(()); }
            reply?;
            watch_on(ps, &pipes.output, PollTimeout::Zero)?;
            deadline.left()?;
            checked = deadline.last;
            last = checked;
        } else {
            let left = (RENEW_NS - (now - checked)).div_ceil(MS);
            let ms = left.min(u64::from(READY_POLL_MS)) as u32;
            watch_on(ps, &pipes.output, PollTimeout::Millis(ms))?;
            last = ordered_monotonic_ns();
            if last <= now { return Err("owner watch clock stalled"); }
        }
    }
    Ok(())
}
