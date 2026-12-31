// libthyla-rs::process — process spawn + wait.
//
// `Command` is a builder for a child-process spawn (mirror of
// std::process::Command). `Child` is the handle for the spawned
// process; `Child::wait` reaps via SYS_WAIT_PID and returns an
// `ExitStatus`. `Stdio` controls the child's stdin/stdout/stderr.
// `pipe()` creates a connected reader/writer pair (the substrate for
// stdio plumbing AND for explicit inter-process byte-streams).
//
// Foundation chunk: U-2d per docs/UTOPIA-SHELL-DESIGN.md §15.
//
// V1.0 SCOPE:
//   - SYS_SPAWN_FULL_ARGV: name + argv + cap_mask + perm_flags + a
//     positional fd_list (0..MAX_FDS): the child's stdin, stdout and
//     stderr at 0..2, then each `inherit_fd` in order.
//   - The kernel resolves `name` as an open does: an absolute path from
//     the Territory root, a relative one against the working directory.
//     There is no search path, so a system program is named absolutely.
//   - Inherited cap_mask defaults to the caller's full caps (`!0u64`);
//     the kernel intersects with parent->caps so a child cannot gain
//     capabilities the parent doesn't hold.
//   - The child starts with a copy of the caller's Territory, working
//     directory included, and of its environment.
//
// STDIO MODES:
//   - `Stdio::Inherit` — child gets parent's same-position fd (0/1/2).
//   - `Stdio::Piped`   — spawn creates a pipe; child gets the
//     relevant end; parent retains the other end in Child::stdin /
//     stdout / stderr. Parent's copy of the child's end is closed
//     after spawn so the child sees EOF on close.
//   - `Stdio::File(f)` — child gets f.as_raw_fd(); the parent's File
//     is held alive through the syscall (so the fd stays valid for
//     the kernel to refcount-bump on inheritance), then closed when
//     Command::spawn returns.
//   - `Stdio::Null`    — child gets /dev/null, which the spawn opens in the
//     caller's namespace: an input that has ended, or an output nobody reads.
//
// ENVIRONMENT: with no `env`/`env_remove`/`env_clear` the child inherits the
// caller's /env whole (the kernel's copy at spawn). Any of the three makes the
// spawn carry the T_SPAWN_EXT_ENV tail (ARCH 9.7): the caller's live /env, read
// from /env itself, with the changes applied in call order -- or only the
// changes after `env_clear` -- becomes the child's whole environment. The
// caller's own /env never changes. A caller variable the flat form cannot carry
// (a name holding '=', a value holding a NUL) does not reach a child given the
// tail.
//
// DEFERRED:
//   - Status decoding beyond `success() == (status == 0)` and
//     `code() == Some(status)`. Signal-terminated processes are
//     surfaced via t::notes (U-2e); status decode that distinguishes
//     them lands then.

use crate::err::{Error, Result};
use crate::fs::{read_dir, File, OpenOptions};
use crate::handle::{Handle, Rights};
use crate::io::{Read, Write};
use crate::{
    t_pipe, t_spawn_full_argv, t_wait_pid_for, TAllowanceDesc, TSpawnArgs, TSpawnExtAccount,
    TSpawnExtCwd, TSpawnExtEnv, TSpawnExtThreads, T_SPAWN_ALLOWANCE_SET, T_SPAWN_DEBUG_HELD, T_SPAWN_EXT_ACCOUNT,
    T_SPAWN_EXT_CWD, T_SPAWN_EXT_ENV, T_SPAWN_EXT_ROOT, T_SPAWN_EXT_THREADS, T_SPAWN_ROOT_CONFINED,
    T_SPAWN_ROOT_NONE, TSpawnExtRoot,
    T_SPAWN_EXT_JOB, T_SPAWN_JOB_FOREGROUND, TSpawnExtJob,
    T_SPAWN_IDENTITY_SET, T_SPAWN_MAX_FDS, T_SPAWN_NAME_MAX, T_SYS_SPAWN_ARGV_DATA_MAX,
    T_SYS_SPAWN_ARGV_MAX, T_WAIT_WNOHANG,
};
use alloc_crate::string::String;
use alloc_crate::vec::Vec;

// =============================================================================
// Stdio.
// =============================================================================

/// How the spawned child sees one of its standard file descriptors.
pub enum Stdio {
    /// Inherit the parent's same-position fd (0 for stdin, 1 for
    /// stdout, 2 for stderr). The most common case.
    Inherit,
    /// Create a pipe; the child gets the appropriate end, the parent
    /// retains the other end in `Child::stdin` / `stdout` / `stderr`.
    Piped,
    /// Use the given File. Consumed by the spawn (its handle is
    /// closed in the parent on spawn return; the child has the same
    /// underlying Spoor refcount-bumped).
    File(File),
    /// An input that has ended, or an output that is thrown away: `/dev/null`. In a namespace
    /// without that file the spawn fails as the open of it does.
    Null,
}

// PreparedStdio is the per-slot result of resolving a Stdio variant
// before the syscall. Carries (a) the fd the kernel will install into
// the child's positional slot, (b) any File the parent must keep
// alive through the syscall (so its fd stays open until SYS_SPAWN
// refcount-bumps the underlying Spoor), and (c) any File the parent
// will retain past the syscall (the "other end" of a Piped pair).
//
// `keep_through_syscall` and `parent_keeps` are distinct: the former
// drops at end of Command::spawn (so the parent's copy of the
// child-given end is released for EOF semantics); the latter is
// surfaced via Child::stdin / stdout / stderr.
struct PreparedStdio {
    child_fd: i32,
    keep_through_syscall: Option<File>,
    parent_keeps: Option<File>,
}


// The T_SPAWN_EXT_ENV block for `plan`: NUL-terminated "NAME=VALUE" records.
// The base is the caller's LIVE /env, listed and read variable by variable (no
// /proc needed: /env is the process's own), unless `env_clear` was called. A
// key that is empty or holds '=' or a NUL, or a value holding a NUL, cannot be
// encoded and is refused here rather than sent mangled. From the base, such a
// variable is left out, as is a name that is not UTF-8 (the listing names it
// lossily, so its open misses) and one removed while it is read.
fn env_block(plan: &EnvPlan) -> Result<Vec<u8>> {
    let mut vars: Vec<(Vec<u8>, Vec<u8>)> = Vec::new();
    if !plan.clear {
        for entry in read_dir("/env")? {
            let name = entry?.into_file_name();
            if name.as_bytes().contains(&b'=') {
                continue; // the flat form cannot carry it
            }
            let mut f = match File::open(&alloc_crate::format!("/env/{}", name)) {
                Ok(f) => f,
                Err(Error::NotFound) => continue, // unset since the listing
                Err(e) => return Err(e),
            };
            // One read takes the whole value under one hold of the group's
            // lock: a second read could meet a writer's replacement and send
            // the child half of each.
            let mut buf = [0u8; crate::env::ENV_VALUE_BUF];
            let n = match f.read(&mut buf) {
                Ok(n) => n,
                // An entry removed after the open reads as a bare -1 through
                // the handle that names it (devenv has no errno for it yet):
                // unset since the listing, like NotFound.
                Err(Error::Io) => continue,
                Err(e) => return Err(e),
            };
            if buf[..n].contains(&0) {
                continue; // the flat form cannot carry it
            }
            vars.push((name.into_bytes(), buf[..n].to_vec()));
        }
    }
    for (key, val) in &plan.ops {
        let k = key.as_bytes();
        if k.is_empty() || k.contains(&b'=') || k.contains(&0) {
            return Err(Error::InvalidArgument);
        }
        let at = vars.iter().position(|(name, _)| name.as_slice() == k);
        match (val, at) {
            (Some(v), _) if v.as_bytes().contains(&0) => return Err(Error::InvalidArgument),
            (Some(v), Some(i)) => vars[i].1 = v.as_bytes().to_vec(),
            (Some(v), None) => vars.push((k.to_vec(), v.as_bytes().to_vec())),
            (None, Some(i)) => {
                vars.remove(i);
            }
            (None, None) => {}
        }
    }
    let mut block = Vec::new();
    for (name, val) in &vars {
        block.extend_from_slice(name);
        block.push(b'=');
        block.extend_from_slice(val);
        block.push(0);
    }
    Ok(block)
}

fn resolve_stdio(stdio: &mut Stdio, slot_index: u32) -> Result<PreparedStdio> {
    // Replace the field with Inherit so we can move out by variant.
    let owned = core::mem::replace(stdio, Stdio::Inherit);
    match owned {
        Stdio::Inherit => Ok(PreparedStdio {
            child_fd: slot_index as i32,
            keep_through_syscall: None,
            parent_keeps: None,
        }),
        Stdio::Null => {
            *stdio = Stdio::Null; // nothing of it is used up, and the next child is to have it too
            let input = slot_index == 0;
            let null = OpenOptions::new().read(input).write(!input).open("/dev/null")?;
            resolve_stdio(&mut Stdio::File(null), slot_index)
        }
        Stdio::File(f) => {
            // The child gets f's fd. The parent must hold f alive
            // through the syscall (otherwise the fd is closed before
            // the kernel can refcount-bump). Caller drops it after
            // spawn returns.
            let fd = f.as_raw_fd();
            Ok(PreparedStdio {
                child_fd: fd,
                keep_through_syscall: Some(f),
                parent_keeps: None,
            })
        }
        Stdio::Piped => {
            // Create a pipe; decide which end goes to the child based
            // on the slot (0 = stdin -> child reads; 1/2 = stdout/err
            // -> child writes).
            // SAFETY: t_pipe is a SVC wrapper; on failure rd is a negative errno.
            let (rd, wr) = unsafe { t_pipe() };
            if rd < 0 {
                return Err(Error::from_syscall_return(rd)
                    .err()
                    .unwrap_or(Error::Io));
            }
            let rd_file = File::from_raw_handle(Handle::from_raw(
                rd as i32,
                Rights::READ | Rights::WRITE | Rights::TRANSFER,
            ));
            let wr_file = File::from_raw_handle(Handle::from_raw(
                wr as i32,
                Rights::READ | Rights::WRITE | Rights::TRANSFER,
            ));
            let (child_end, parent_end) = if slot_index == 0 {
                // stdin: child reads (rd), parent writes (wr).
                (rd_file, wr_file)
            } else {
                // stdout / stderr: child writes (wr), parent reads (rd).
                (wr_file, rd_file)
            };
            let child_fd = child_end.as_raw_fd();
            Ok(PreparedStdio {
                child_fd,
                keep_through_syscall: Some(child_end),
                parent_keeps: Some(parent_end),
            })
        }
    }
}

// =============================================================================
// Command builder.
// =============================================================================

/// Spawn a child process.
///
/// Mirror of `std::process::Command`. Construct via `Command::new(name)`,
/// chain configuration setters, call `spawn()` to launch.
///
/// Example:
///
/// ```ignore
/// use libthyla_rs::process::{Command, Stdio};
///
/// let mut child = Command::new("hello-rs")
///     .stdout(Stdio::Piped)
///     .spawn()?;
///
/// // ... read from child.stdout.unwrap() ...
///
/// let status = child.wait()?;
/// assert!(status.success());
/// ```
pub struct Command {
    name: String,
    args: Vec<String>,
    stdin: Stdio,
    stdout: Stdio,
    stderr: Stdio,
    cap_mask: u64,
    // A-5a: when Some, stamp the child's identity (SPAWN_IDENTITY_SET) instead
    // of inheriting the caller's. (principal_id, primary_gid, supp_gids). The
    // caller must hold T_CAP_SET_IDENTITY or the kernel rejects the spawn.
    // /sbin/login is the v1.0 consumer: it stamps the authenticated user.
    identity: Option<(u32, u32, Vec<u32>)>,
    // A-5b (#827b): SPAWN_PERM_* bits the kernel stamps onto the child (e.g.
    // T_SPAWN_PERM_MAY_POST_SERVICE so the child may post a /srv service). The
    // grant is gated per-bit (kernel spawn_perm_grant_check): MAY_POST_SERVICE
    // requires the caller be console-attached OR already hold the bit (one-hop
    // delegation); CONSOLE_TRUSTED stays console-attach-only. Default 0 = grant
    // nothing. /sbin/login confers MAY_POST_SERVICE on the per-user proxy
    // stratumd it spawns to back the encrypted home.
    perm_flags: u64,
    // #94-B-b: extra parent fds to inherit into the child at the positional
    // slots AFTER stdin/stdout/stderr -- child fd 3, then 4, ... -- in call
    // order. Each entry is a raw parent fd (a KOBJ_SPOOR handle) that must be
    // live at spawn time; the kernel refcount-bumps it into the child with the
    // parent's rights (I-6 monotonic) and the parent retains its own copy. The
    // first non-stdio surface to use it is login forwarding the inherited
    // /dev/consctl fd to the session shell (so the shell, not login, owns the
    // console line discipline). Total fd_list (3 stdio + these) <= MAX_FDS.
    inherit_fds: Vec<i32>,
    // Menagerie step 5: when Some, confer this NARROWED hardware allowance on
    // the child (SPAWN_ALLOWANCE_SET) instead of inheriting the caller's. The
    // warden is the v1.0 consumer: it computes a driver's allowance (the bound
    // node's resources INTERSECT the manifest needs) and confers it so the
    // driver may create KObj_MMIO/IRQ/DMA handles ONLY within its device. The
    // kernel gates it as a narrowing of the caller's own allowance.
    allowance: Option<TAllowanceDesc>,
    // The birth hold (DEBUG-FS-DESIGN 5f): spawn the child held before its first
    // instruction (T_SPAWN_DEBUG_HELD). A debugger's launch path; default off.
    debug_held: bool,
    // The cwd the child is born with (the T_SPAWN_EXT_CWD tail); None inherits
    // the caller's.
    cwd: Option<String>,
    // The child's environment changes (the T_SPAWN_EXT_ENV tail); None inherits
    // the caller's /env whole.
    env: Option<EnvPlan>,
    // The memory account the child is born under (the T_SPAWN_EXT_ACCOUNT tail): a
    // control handle of this Proc's; None is this Proc's own account.
    account: Option<(u32, u64)>,
    // The child's root (the T_SPAWN_EXT_ROOT tail): a directory this Proc holds open, or
    // none; not asked for, it is this Proc's own.
    root: Option<ChildRoot>,
    // The child's process group, 0 for a new one, and the terminal a new one takes (the
    // T_SPAWN_EXT_JOB tail); None is this Proc's group.
    job: Option<(u32, Option<i32>)>,
    // What the child may use, 0 for as much as this Proc: pages of its own memory, and
    // threads (the T_SPAWN_EXT_THREADS tail).
    page_budget: u32,
    thread_budget: u32,
}

enum ChildRoot {
    At(u32),
    Confined(u32),
    Nowhere,
}

// What the caller asked of the child's environment: start from nothing (after
// `env_clear`) or from the caller's live /env, then apply each (name, value)
// set -- or (name, None) removal -- in call order.
struct EnvPlan {
    clear: bool,
    ops: Vec<(String, Option<String>)>,
}

// The record with its tails, laid out as the kernel reads it: the first tail at
// the record's address + 104, the rest following in bit order. Every tail is a
// multiple of 8 bytes, so each lands aligned in `tails`, with room for all of
// the ones this builder writes.
#[repr(C)]
struct SpawnRecord {
    base:  TSpawnArgs,
    tails: [u64; 10],
    used:  usize,
}
const _: () = assert!(core::mem::offset_of!(SpawnRecord, tails) == 104);
const _: () = assert!(
    core::mem::size_of::<TSpawnExtCwd>()
        + core::mem::size_of::<TSpawnExtThreads>()
        + core::mem::size_of::<TSpawnExtEnv>()
        + core::mem::size_of::<TSpawnExtAccount>()
        + core::mem::size_of::<TSpawnExtRoot>()
        + core::mem::size_of::<TSpawnExtJob>()
        <= 10 * 8
);

impl SpawnRecord {
    fn push<T>(&mut self, tail: T) {
        // SAFETY: the assert above bounds the tails this builder pushes, each at one
        // place, and each is a multiple of 8 bytes, so `used` stays aligned for T.
        unsafe {
            let at = self.tails.as_mut_ptr().cast::<u8>().add(self.used).cast::<T>();
            core::ptr::write(at, tail);
        }
        self.used += core::mem::size_of::<T>();
    }
}

impl Command {
    /// Construct a Command that will spawn the binary at path `name`. The
    /// kernel resolves it as it does an open: an absolute path from the
    /// Territory root, a relative one against the working directory. There is
    /// no search path, so a system program is named absolutely (`/bin/view`);
    /// a bare `view` runs whatever file of that name the working directory holds.
    #[inline]
    pub fn new(name: impl Into<String>) -> Command {
        Command {
            name: name.into(),
            args: Vec::new(),
            stdin: Stdio::Inherit,
            stdout: Stdio::Inherit,
            stderr: Stdio::Inherit,
            cap_mask: !0u64, // inherit all caps; kernel intersects with parent
            identity: None,  // A-5a: inherit the caller's identity by default
            perm_flags: 0,   // A-5b: grant no SPAWN_PERM_* bits by default
            inherit_fds: Vec::new(), // #94-B-b: no extra inherited fds by default
            allowance: None, // step 5: inherit the caller's allowance by default
            debug_held: false, // 5f: run from the first instruction, as ever
            cwd: None,       // inherit the caller's working directory
            env: None,       // inherit the caller's environment
            account: None,   // this Proc's own account
            root: None,      // this Proc's own root
            job: None,       // this Proc's own process group
            page_budget: 0,  // this Proc's own budgets
            thread_budget: 0,
        }
    }

    /// Append one argv entry. (argv[0] is the binary name -- so the
    /// first `.arg()` call produces argv[1] from the child's view.)
    #[inline]
    pub fn arg(&mut self, arg: impl Into<String>) -> &mut Command {
        self.args.push(arg.into());
        self
    }

    /// Append multiple argv entries.
    pub fn args<I, S>(&mut self, args: I) -> &mut Command
    where
        I: IntoIterator<Item = S>,
        S: Into<String>,
    {
        for a in args {
            self.args.push(a.into());
        }
        self
    }

    /// Configure stdin.
    #[inline]
    pub fn stdin(&mut self, redir: Stdio) -> &mut Command {
        self.stdin = redir;
        self
    }

    /// Configure stdout.
    #[inline]
    pub fn stdout(&mut self, redir: Stdio) -> &mut Command {
        self.stdout = redir;
        self
    }

    /// Configure stderr.
    #[inline]
    pub fn stderr(&mut self, redir: Stdio) -> &mut Command {
        self.stderr = redir;
        self
    }

    /// Set the cap_mask the kernel intersects with the parent's caps
    /// to compute the child's cap set. Default: `!0u64` (inherit all).
    /// Use `0` to drop all caps; use specific `T_CAP_*` bits to grant
    /// a subset.
    #[inline]
    pub fn caps(&mut self, cap_mask: u64) -> &mut Command {
        self.cap_mask = cap_mask;
        self
    }

    /// A-5a: stamp the spawned child's identity (SPAWN_IDENTITY_SET) instead of
    /// inheriting the caller's. The caller must hold `T_CAP_SET_IDENTITY` (else
    /// the kernel rejects the spawn). `/sbin/login` is the v1.0 consumer: after
    /// corvus authenticates the user, login stamps `ut` with the user's
    /// `principal_id` / `primary_gid` / `supp_gids` so the shell is born AS the
    /// user, not PRINCIPAL_SYSTEM. The kernel bounds `supp_gids` (0..15).
    #[inline]
    pub fn identity(&mut self, principal_id: u32, primary_gid: u32, supp_gids: &[u32]) -> &mut Command {
        self.identity = Some((principal_id, primary_gid, supp_gids.to_vec()));
        self
    }

    /// A-5b (#827b): grant the child the given `SPAWN_PERM_*` bits (OR of
    /// `T_SPAWN_PERM_MAY_POST_SERVICE` / `T_SPAWN_PERM_CONSOLE_TRUSTED` /
    /// `T_SPAWN_PERM_CONSOLE_OWNER`). The kernel gates each bit at spawn
    /// (`spawn_perm_grant_check`): granting `MAY_POST_SERVICE` requires the caller
    /// be console-attached OR already hold it (the one-hop delegation);
    /// `CONSOLE_OWNER` (LS-5) requires console-attached OR the session factory's
    /// `SESSION_REGISTRY`; `CONSOLE_TRUSTED` is console-attach-only. A bit the
    /// caller may not confer fails the spawn. Default 0. `/sbin/login` (holding both
    /// from joey) confers `MAY_POST_SERVICE` on the per-user proxy stratumd and
    /// `CONSOLE_OWNER` on the session shell `ut`.
    #[inline]
    pub fn perm(&mut self, perm_flags: u64) -> &mut Command {
        self.perm_flags = perm_flags;
        self
    }

    /// #94-B-b: inherit an extra parent fd into the child at the next
    /// positional slot after stdin/stdout/stderr (child fd 3, then 4, ... in
    /// call order). `fd` is a raw parent fd referring to a `KOBJ_SPOOR` handle
    /// that must be live at spawn time; the kernel refcount-bumps it into the
    /// child with the parent's rights (I-6 monotonic), and the parent keeps its
    /// own fd (no transfer, no close). The child is told the slot out-of-band
    /// (e.g. an argv flag), since the kernel installs positionally.
    ///
    /// The v1.0 consumer is `/sbin/login` forwarding the inherited
    /// `/dev/consctl` fd to the session shell `ut`, so the shell -- not login --
    /// owns the console line discipline. The total fd_list (the 3 stdio slots
    /// plus every `inherit_fd`) must not exceed `SYS_SPAWN_MAX_FDS` (16); an
    /// over-long list fails the spawn with `InvalidArgument`.
    ///
    /// `fd` MUST refer to a `KOBJ_SPOOR` handle: the I-5 non-transferable kinds
    /// (`KObj_MMIO` / `KObj_IRQ` / `KObj_DMA` / `KObj_Loom`) are NOT inheritable.
    /// The kernel is the authoritative gate (`handle_table_endow` rejects a
    /// non-`KOBJ_SPOOR` or a stale fd -> the spawn fails `InvalidArgument`,
    /// fail-safe), so a wrong `fd` cannot leak -- but pass only Spoor handles.
    #[inline]
    pub fn inherit_fd(&mut self, fd: i32) -> &mut Command {
        self.inherit_fds.push(fd);
        self
    }

    /// Menagerie step 5: confer a NARROWED hardware allowance on the child
    /// (`SPAWN_ALLOWANCE_SET`) instead of inheriting the caller's. Build a
    /// `TAllowanceDesc` (push the device's MMIO windows / IRQ INTIDs / DMA cap),
    /// then pass it here. The kernel gates the conferred set as a *narrowing* of
    /// the caller's OWN allowance -- a broad caller (the warden) may confer
    /// anything; a narrowed caller only a subset of its own -- and confers it on
    /// the child before EL0, so the driver may create `KObj_MMIO`/`IRQ`/`DMA`
    /// handles only within it. The warden is the v1.0 consumer.
    #[inline]
    pub fn allowance(&mut self, desc: TAllowanceDesc) -> &mut Command {
        self.allowance = Some(desc);
        self
    }

    /// Spawn the child held (DEBUG-FS-DESIGN 5f): `spawn` returns once the child
    /// has loaded its image and parked before its first instruction. It runs
    /// only when a debugger attached to it stops and then starts it, or starts
    /// or detaches it; if this Proc exits first, the held child is killed.
    /// `spawn` blocks while the child loads, so a thread must not spawn held a
    /// child whose image comes from a server that same thread runs: neither
    /// would move until the spawner is killed.
    #[inline]
    pub fn debug_held(&mut self, held: bool) -> &mut Command {
        self.debug_held = held;
        self
    }

    /// Start the child under the memory account a control handle of this Proc's
    /// names, rather than this Proc's own. The kernel refuses anything else with
    /// `EBADF`, so a bad handle fails `spawn` and no child exists.
    #[inline]
    pub fn account(&mut self, handle: u32, incarnation: u64) -> &mut Command {
        self.account = Some((handle, incarnation));
        self
    }

    /// Start the child with the directory `dir` as its root: every path it uses starts
    /// there, and it stands there too. `dir` is an fd of this process, open for reading and
    /// still open when `spawn` is called. The program itself is looked up as always, by
    /// this process; a program that names an interpreter finds that in its own root. Not
    /// together with `current_dir` (`InvalidArgument`).
    #[inline]
    pub fn root(&mut self, dir: i32) -> &mut Command {
        self.root = Some(ChildRoot::At(dir as u32));
        self
    }

    /// Start the child with the directory `dir` as its root, as `root` does, and confined, as
    /// `no_root` does: it finds what is in that directory and what is mounted there, and
    /// otherwise what is said of a child without a root holds. Give it no other directory:
    /// from one on the same device it could cross mounts that its root does not lead to. Of
    /// `root`, `no_root` and this the last call counts.
    #[inline]
    pub fn confined_root(&mut self, dir: i32) -> &mut Command {
        self.root = Some(ChildRoot::Confined(dir as u32));
        self
    }

    /// Start the child without a root. It finds nothing by path, so it has what it was
    /// given and no more: its fds, its capabilities, and memory within its budget. It cannot
    /// turn a file into code, so a program that names an interpreter does not start; it
    /// cannot start children, start a session with a file server, print on the system console
    /// (`t_putstr`) or control a terminal; and it is killed when this process ends. A file it
    /// has for reading it cannot open again or change. It gets this process's standard files
    /// where nothing else is said, and an `O_PATH` handle or a directory gives it more than a
    /// file opened for reading does. Not together with `current_dir`.
    #[inline]
    pub fn no_root(&mut self) -> &mut Command {
        self.root = Some(ChildRoot::Nowhere);
        self
    }

    /// Put the child in a process group before it runs. `group` 0 makes it the leader of a
    /// new one; any other value names the group it joins, or, when no member of that group is
    /// running any more, it leads a new one all the same: `Child::group` says which it was.
    /// `terminal` is this process's fd of its controlling terminal: a new group becomes the
    /// foreground group there, and a group that is joined leaves the terminal as it is, since
    /// the group may have passed it on by then. With `None` no terminal changes hands. A
    /// terminal that this session does not control fails `spawn`, and no child exists.
    #[inline]
    pub fn job(&mut self, group: u32, terminal: Option<i32>) -> &mut Command {
        self.job = Some((group, terminal));
        self
    }

    /// Let the child have at most `pages` pages of its own memory, 4 KiB each, and hold
    /// no more than that in shared memory and channels; 0, the default, is as much as this
    /// process. Its children cannot have more either. Asking for more than this process
    /// has takes an authority few programs hold; without it `spawn` fails with `Io`.
    #[inline]
    pub fn page_budget(&mut self, pages: u32) -> &mut Command {
        self.page_budget = pages;
        self
    }

    /// Let the child have at most `threads` threads, by the rules of `page_budget`.
    #[inline]
    pub fn thread_budget(&mut self, threads: u32) -> &mut Command {
        self.thread_budget = threads;
        self
    }

    /// Start the child in `dir` rather than the caller's working directory. The
    /// kernel resolves `dir` as `chdir` would -- relative to the caller's working
    /// directory, a directory the caller can search -- before any child exists,
    /// so a bad `dir` fails `spawn` with chdir's error and the caller's own
    /// working directory never moves. A relative program name is then looked up
    /// from `dir`, as a child that changed directory before it ran would.
    #[inline]
    pub fn current_dir(&mut self, dir: impl Into<String>) -> &mut Command {
        self.cwd = Some(dir.into());
        self
    }

    /// Set `key` to `val` in the child's environment. The caller's own
    /// environment is untouched. A key that is empty or holds `=` or a NUL, or
    /// a value holding a NUL, fails `spawn` with `InvalidArgument`; a key `/env`
    /// refuses (one holding `/`, `.` or `..`, or 64 bytes or more) fails it in
    /// the kernel.
    pub fn env(&mut self, key: impl Into<String>, val: impl Into<String>) -> &mut Command {
        self.env_plan().ops.push((key.into(), Some(val.into())));
        self
    }

    /// Remove `key` from the child's environment. A key `env` would refuse
    /// fails `spawn` the same way.
    pub fn env_remove(&mut self, key: impl Into<String>) -> &mut Command {
        self.env_plan().ops.push((key.into(), None));
        self
    }

    /// Give the child none of the caller's variables, nor any set before this
    /// call: only what `env` sets afterwards.
    pub fn env_clear(&mut self) -> &mut Command {
        let plan = self.env_plan();
        plan.clear = true;
        plan.ops.clear();
        self
    }

    fn env_plan(&mut self) -> &mut EnvPlan {
        self.env.get_or_insert_with(|| EnvPlan { clear: false, ops: Vec::new() })
    }

    /// Spawn the child. Returns a `Child` handle; the parent retains
    /// any `Stdio::Piped` ends as `Child::stdin` / `stdout` / `stderr`.
    pub fn spawn(&mut self) -> Result<Child> {
        // Validate name length up front.
        if self.name.is_empty() || self.name.len() > T_SPAWN_NAME_MAX {
            return Err(Error::InvalidArgument);
        }
        // perm_flags is u32 on the wire while these constants are u64, so a bit
        // above 31 would be TRUNCATED AWAY here and the spawn would succeed
        // without it. For hardening bits (T_SPAWN_PERM_SEAL) that fails OPEN
        // in the caller's eyes -- login would believe it had sealed the proxy.
        // The kernel cannot catch it either: its `& ~SPAWN_PERM_ALL` rejection on
        // this path only ever sees the low 32 bits. Refuse instead of narrowing.
        if self.perm_flags > u32::MAX as u64 {
            return Err(Error::InvalidArgument);
        }

        // Build the argv buffer. argv_data is NUL-separated; each
        // entry is NUL-terminated; argc = NUL count. The kernel
        // delivers argv = [name, args...] to the child; the name IS
        // included in our argv buffer as argv[0].
        let mut argv_buf: Vec<u8> = Vec::new();
        let mut argc: u32 = 0;
        argv_buf.extend_from_slice(self.name.as_bytes());
        argv_buf.push(0);
        argc += 1;
        for a in &self.args {
            argv_buf.extend_from_slice(a.as_bytes());
            argv_buf.push(0);
            argc += 1;
        }
        if argc as usize > T_SYS_SPAWN_ARGV_MAX {
            return Err(Error::InvalidArgument);
        }
        if argv_buf.len() > T_SYS_SPAWN_ARGV_DATA_MAX {
            return Err(Error::InvalidArgument);
        }

        // Resolve each stdio slot. Errors propagate before we mint
        // any kernel state; on success each PreparedStdio carries the
        // fd to hand the child + the Files to hold/return.
        let stdin_p = resolve_stdio(&mut self.stdin, 0)?;
        let stdout_p = resolve_stdio(&mut self.stdout, 1)?;
        let stderr_p = resolve_stdio(&mut self.stderr, 2)?;

        // fd_list: the 3 positional stdio slots, then any inherit_fd entries at
        // child slots 3.. (#94-B-b), in call order. The total must fit
        // SYS_SPAWN_MAX_FDS (16). Built as a Vec kept alive -- like the old
        // array -- until the syscall returns (args_record.fd_list_va aliases it).
        let mut fd_list: Vec<u32> = Vec::with_capacity(3 + self.inherit_fds.len());
        fd_list.push(stdin_p.child_fd as u32);
        fd_list.push(stdout_p.child_fd as u32);
        fd_list.push(stderr_p.child_fd as u32);
        for &extra in &self.inherit_fds {
            fd_list.push(extra as u32);
        }
        if fd_list.len() > T_SPAWN_MAX_FDS {
            // Early return BEFORE the syscall: the owned PreparedStdio values
            // (stdin_p/stdout_p/stderr_p, holding any minted pipe ends) drop at
            // scope end here, releasing them -- no kernel spawn state minted yet.
            return Err(Error::InvalidArgument);
        }

        // A-5a: the identity block. supp_arr is an OWNED local -> dropped at
        // end of spawn(), so the supp_gids_va pointer stays valid through the
        // t_spawn_full_argv SVC below (owned-value drop is at scope end, NOT
        // NLL last-use). identity_flags == 0 (None) means inherit the caller's.
        let (id_flags, id_pid, id_gid, supp_arr): (u32, u32, u32, Vec<u32>) =
            match &self.identity {
                Some((pid, gid, supp)) => (T_SPAWN_IDENTITY_SET, *pid, *gid, supp.clone()),
                None => (0, 0, 0, Vec::new()),
            };
        let supp_count = supp_arr.len() as u32;
        let supp_va = if supp_count > 0 { supp_arr.as_ptr() as u64 } else { 0 };

        // Menagerie step 5: the allowance block. allow_desc is an OWNED Copy
        // local -> alive through the t_spawn_full_argv SVC below; allowance_va
        // points at it iff a narrowed allowance was set (else 0 = inherit/broad).
        let allow_desc: Option<TAllowanceDesc> = self.allowance;
        let allow_va = match &allow_desc {
            Some(d) => d as *const TAllowanceDesc as u64,
            None => 0,
        };
        let allow_flags = if allow_desc.is_some() { T_SPAWN_ALLOWANCE_SET } else { 0 };

        // The environment block, when the caller changed the environment: owned
        // here, so alive through the syscall like argv_buf.
        let env_buf: Option<Vec<u8>> = match &self.env {
            Some(plan) => Some(env_block(plan)?),
            None => None,
        };
        let mut ext_flags = 0u32;
        if self.cwd.is_some() {
            ext_flags |= T_SPAWN_EXT_CWD;
        }
        if self.thread_budget != 0 {
            ext_flags |= T_SPAWN_EXT_THREADS;
        }
        if env_buf.is_some() {
            ext_flags |= T_SPAWN_EXT_ENV;
        }
        if self.account.is_some() {
            ext_flags |= T_SPAWN_EXT_ACCOUNT;
        }
        if self.root.is_some() {
            ext_flags |= T_SPAWN_EXT_ROOT;
        }
        if self.job.is_some() {
            ext_flags |= T_SPAWN_EXT_JOB;
        }

        let args_record = TSpawnArgs {
            name_va: self.name.as_ptr() as u64,
            argv_data_va: argv_buf.as_ptr() as u64,
            fd_list_va: fd_list.as_ptr() as u64,
            name_len: self.name.len() as u32,
            argv_data_len: argv_buf.len() as u32,
            argc,
            fd_count: fd_list.len() as u32,
            perm_flags: self.perm_flags as u32,
            ext_flags,
            cap_mask: self.cap_mask,
            principal_id: id_pid,
            primary_gid: id_gid,
            supp_gids_va: supp_va,
            supp_gid_count: supp_count,
            identity_flags: id_flags,
            allowance_va: allow_va,
            allowance_flags: allow_flags,
            page_budget: self.page_budget,
            pheno_flags: 0,   // Design D (VIVARIUM 13.10): the phenotype is
                              // decided from the namespace at every image
                              // load; this bit only declares a container's
                              // Territory Linux (viv sets it, after chroot)
            debug_flags: if self.debug_held { T_SPAWN_DEBUG_HELD } else { 0 },
        };

        // SAFETY: every pointer in args_record points into a buffer
        // owned by this scope (name, argv_buf, fd_list, supp_arr, and the
        // step-5 allow_desc); each is alive until the syscall returns
        // (allow_desc is a Copy/no-Drop local whose storage lives to scope
        // end). PreparedStdio's keep_through_syscall Files hold any child-end
        // fds alive across the SVC. The kernel copies all data before returning.
        //
        // The record travels with its tails: `record` owns them, and `dir`
        // (borrowed from self.cwd) and env_buf outlive the call; the kernel
        // copies both before it returns.
        let mut record = SpawnRecord { base: args_record, tails: [0; 10], used: 0 };
        if let Some(dir) = self.cwd.as_ref() {
            record.push(TSpawnExtCwd {
                cwd_va: dir.as_ptr() as u64,
                cwd_len: dir.len() as u32,
                cwd_flags: 0,
            });
        }
        if self.thread_budget != 0 {
            record.push(TSpawnExtThreads { thread_budget: self.thread_budget, threads_flags: 0 });
        }
        if let Some(b) = env_buf.as_ref() {
            record.push(TSpawnExtEnv {
                env_va: if b.is_empty() { 0 } else { b.as_ptr() as u64 },
                env_len: b.len() as u32,
                env_flags: 0,
            });
        }
        if let Some((h, incarnation)) = self.account {
            record.push(TSpawnExtAccount { account_h: h, account_flags: 0, incarnation });
        }
        match self.root {
            Some(ChildRoot::At(fd)) => record.push(TSpawnExtRoot { root_fd: fd, root_flags: 0 }),
            Some(ChildRoot::Confined(fd)) => {
                record.push(TSpawnExtRoot { root_fd: fd, root_flags: T_SPAWN_ROOT_CONFINED })
            }
            Some(ChildRoot::Nowhere) => {
                record.push(TSpawnExtRoot { root_fd: 0, root_flags: T_SPAWN_ROOT_NONE })
            }
            None => {}
        }
        let job_at = record.used;
        let mut group = self.job.map(|(group, _)| group);
        let pid_or_err = loop {
            if let (Some(pgid), Some((_, terminal))) = (group, self.job) {
                let terminal = terminal.filter(|_| pgid == 0);
                record.used = job_at;
                record.push(TSpawnExtJob {
                    pgid,
                    job_flags: if terminal.is_some() { T_SPAWN_JOB_FOREGROUND } else { 0 },
                    tty_fd: terminal.unwrap_or(0) as u32,
                    job_reserved: 0,
                });
            }
            // The pointer is the whole record's, so it covers the tails the kernel
            // reads past the base.
            let rc = unsafe { t_spawn_full_argv(&record as *const SpawnRecord as *const TSpawnArgs) };
            let answer = Error::from_syscall_return(rc);
            // A group nobody runs in is refused so, and stays that way: nothing can join it.
            // Asked for by a second call, and not with T_SPAWN_JOB_MINT_IF_GONE, the new
            // group is known here; asking for the child's group later could find one it has
            // moved itself to. Any other reason for this answer comes back from the second.
            if matches!(answer, Err(Error::PermissionDenied)) && group.map_or(false, |g| g != 0) {
                group = Some(0);
                continue;
            }
            break answer;
        };

        // Whether spawn succeeded or failed, the parent's copies of
        // the child-end pipe fds (and File(f) handles) must drop here
        // -- the kernel either took its refcount on success, or
        // released the pipe pair on failure (no extra clean-up needed
        // beyond Drop running). A child that has ended by now has left
        // the last close of its files to this side, and with it the
        // answer to what it wrote last.
        drop(stdin_p.keep_through_syscall);
        let lost = [stdout_p.keep_through_syscall, stderr_p.keep_through_syscall]
            .into_iter()
            .flatten()
            .filter_map(|f| f.close().err())
            .next();

        let pid = pid_or_err?;

        Ok(Child {
            pid: pid as i32,
            group: group.map(|g| if g == 0 { pid as u32 } else { g }),
            stdin: stdin_p.parent_keeps,
            stdout: stdout_p.parent_keeps,
            stderr: stderr_p.parent_keeps,
            lost,
        })
    }
}

// =============================================================================
// Child + ExitStatus.
// =============================================================================

/// A spawned child process.
///
/// Drop does NOT reap the child; call `.wait()` explicitly. (This
/// matches `std::process::Child` behaviour. The kernel's child
/// becomes a zombie on exit; an un-waited Child stays as a zombie
/// in the parent's Proc table until parent itself exits.)
pub struct Child {
    pid: i32,
    group: Option<u32>,
    /// The parent end of the stdin pipe, if `Stdio::Piped` was set
    /// for stdin. Write to this to send bytes to the child's stdin.
    pub stdin: Option<File>,
    /// The parent end of the stdout pipe, if `Stdio::Piped` was set
    /// for stdout. Read from this to receive the child's stdout.
    pub stdout: Option<File>,
    /// The parent end of the stderr pipe, if `Stdio::Piped` was set
    /// for stderr. Read from this to receive the child's stderr.
    pub stderr: Option<File>,
    lost: Option<Error>,
}

impl Child {
    /// What the server of the child's stdout or stderr refused at the file's
    /// last close, where that fell to this side because the child had ended
    /// already. The child could not hear it.
    #[inline]
    pub fn lost(&self) -> Option<Error> {
        self.lost
    }

    /// The child's process id.
    #[inline]
    pub fn pid(&self) -> i32 {
        self.pid
    }

    /// The process group `Command::job` started the child in, or `None` without it.
    #[inline]
    pub fn group(&self) -> Option<u32> {
        self.group
    }

    /// Block until *this* child exits; reap it and return its exit
    /// status. Reaps by pid (`SYS_WAIT_PID` with `want_pid == self.pid`),
    /// so a coexisting background child is never reaped in its place
    /// (closes the U-2d any-reap limitation; #856).
    pub fn wait(&mut self) -> Result<ExitStatus> {
        let mut status: i32 = 0;
        let rc = unsafe { t_wait_pid_for(self.pid, 0, &mut status as *mut i32) };
        let _reaped = Error::from_syscall_return(rc)?;
        Ok(ExitStatus(status))
    }

    /// Reap *this* child if it has already exited, without blocking.
    /// Returns `Ok(Some(status))` if it was reaped, `Ok(None)` if it is
    /// still alive (`SYS_WAIT_PID` WNOHANG returned 0), or `Err` if it is
    /// not a child (already reaped / never existed). This is the non-
    /// blocking reap primitive job control needs (U-7).
    ///
    /// Do NOT hot-loop `while child.try_wait()?.is_none() {}` — that can
    /// starve the very child you are awaiting on a constrained CPU set.
    /// Compose it with a block: poll the shell's notes fd (the kernel posts
    /// a `child_exit` note on every child exit) and `try_wait` only when the
    /// poll wakes, or fall back to a blocking `wait()`.
    pub fn try_wait(&mut self) -> Result<Option<ExitStatus>> {
        let mut status: i32 = 0;
        let rc = unsafe { t_wait_pid_for(self.pid, T_WAIT_WNOHANG, &mut status as *mut i32) };
        if rc == 0 {
            return Ok(None); // alive, not yet a zombie
        }
        let _reaped = Error::from_syscall_return(rc)?;
        Ok(Some(ExitStatus(status)))
    }

    /// Forcibly terminate this child's thread-group via the cross-Proc control
    /// channel: write `killgrp` to `/proc/<pid>/ctl` (A-4b, I-26). The kernel's
    /// `proc_group_terminate` revokes the child's hardware allowance FIRST
    /// (atomic, #160) then cascades the death-wake, so a child blocked in a
    /// death-interruptible wait (`Irq::wait`, poll, ...) unwinds cleanly at its
    /// EL0-return checkpoint rather than hanging. Authorized by owner identity
    /// (same `principal_id` -- a parent terminating its own same-identity child;
    /// never when both run as none, which owns nothing but itself) OR `CAP_KILL` /
    /// `CAP_HOSTOWNER`. A refusal is `EACCES`.
    ///
    /// Does NOT reap -- call `wait()` afterwards to collect the zombie. Returns
    /// `Err` if the target is already gone (no ALIVE Proc at this pid) or the
    /// caller lacks authority.
    pub fn kill(&self) -> Result<()> {
        let path = alloc_crate::format!("/proc/{}/ctl", self.pid);
        let mut ctl = OpenOptions::new().write(true).open(&path)?;
        ctl.write_all(b"killgrp")
    }
}

/// The exit status of a reaped child.
#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub struct ExitStatus(i32);

impl ExitStatus {
    /// `true` iff the child exited with status 0.
    #[inline]
    #[must_use]
    pub const fn success(&self) -> bool {
        self.0 == 0
    }

    /// The raw status. `std::process::ExitStatus::code` returns
    /// `Option<i32>` because POSIX distinguishes exit-by-code from
    /// exit-by-signal; the kernel surfaces a single i32 here, so
    /// the option is always `Some`. Signal-decode integration lands
    /// with t::notes (U-2e).
    #[inline]
    #[must_use]
    pub const fn code(&self) -> Option<i32> {
        Some(self.0)
    }

    /// The raw status integer. Available for code that needs to
    /// distinguish kernel-specific status encodings ahead of the
    /// notes-integration story.
    #[inline]
    #[must_use]
    pub const fn raw(&self) -> i32 {
        self.0
    }
}

// =============================================================================
// Free function: pipe().
// =============================================================================

/// Create a connected pipe. Returns `(reader, writer)` Files.
///
/// Backed by SYS_PIPE. Both Files own kernel handles; closing either
/// EOFs the other. Useful for explicit inter-process byte streams
/// in addition to the `Command`'s `Stdio::Piped` automation.
pub fn pipe() -> Result<(File, File)> {
    // SAFETY: SVC wrapper; on failure rd is a negative errno.
    let (rd, wr) = unsafe { t_pipe() };
    if rd < 0 {
        return Err(Error::from_syscall_return(rd)
            .err()
            .unwrap_or(Error::Io));
    }
    let rd_file = File::from_raw_handle(Handle::from_raw(
        rd as i32,
        Rights::READ | Rights::WRITE | Rights::TRANSFER,
    ));
    let wr_file = File::from_raw_handle(Handle::from_raw(
        wr as i32,
        Rights::READ | Rights::WRITE | Rights::TRANSFER,
    ));
    Ok((rd_file, wr_file))
}
