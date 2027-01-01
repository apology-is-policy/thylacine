---
id: sub-utopia-eval
type: sub
title: "The ut evaluator — one recursion counter for shapes that compose, and a pure function that spawns processes"
parent: moc-userspace-shell-tui
code:
  - usr/utopia/libutopia/src/eval/mod.rs
  - usr/utopia/libutopia/src/eval/stmt.rs
  - usr/utopia/libutopia/src/eval/builtin.rs
  - usr/utopia/libutopia/src/eval/expr.rs
  - usr/utopia/libutopia/src/eval/env.rs
  - usr/utopia/libutopia/src/eval/glob.rs
  - usr/utopia/libutopia/src/eval/pathname.rs
  - usr/utopia/libutopia/src/eval/jobs.rs
  - usr/utopia/libutopia/src/eval/console.rs
  - usr/utopia/libutopia/src/eval/discipline.rs
  - usr/utopia/libutopia/src/eval/value.rs
  - usr/utopia/libutopia/src/eval/error.rs
  - usr/utopia/libutopia/src/eval/mountargs.rs
  - usr/utopia/libutopia/src/eval/umaskargs.rs
  - usr/u-glob-test/src/main.rs
audit: light
guarded-by: [inv-i19, inv-i20, inv-i27, inv-i28]
validated-by: [prose, gate-interactive]
locks: []
hazards: []
abis: []
design:
  - "docs/UTOPIA-SHELL-DESIGN.md sections 5-10"
created: 2026-08-03
updated: 2026-12-31
---
## October 1 spawn and foreground recheck

Both old operator findings remain in the stable Main/Aux source. The external
spawn error arm records status 127 and errstr but returns Normal; the REPL's
error printer runs only for evaluator Err, so it gives no spawn diagnostic.
The second finding, a child that could run before it had its group and the
terminal, ended on 2026-12-22: see "Two foreground wait paths" below.
These are source confirmations, not new runtime scheduling measurements.


## Purpose

AST to effects. Where [[sub-utopia-parser]] touches nothing outside its own
arguments, this layer is the shell's whole consequence surface: it spawns
processes, opens files, wires pipes, forwards notes, forms process groups, hands
the terminal to a foreground job and takes it back, and flips the console's line
discipline around a full-screen child.

None of that is a privilege boundary — the kernel gates every syscall the
evaluator issues, so a bug here costs the user their session and nothing else.
But *within* that session the blast radius is the whole thing, and the layer's
own account of itself is the least reliable part of it: see Caveats, where the
main entry point's doc comment and a field comment one file away describe the
same function in opposite terms.

## Contract

**`mount` now names the CAUSE (U, 2026-09-23).** `bi_mount` discarded the
errno on both of its failure legs, reporting only "mount: cannot connect
<service>" / "cannot attach <service>" whatever went wrong. Since (U) a connect
can be refused on AUTHORITY -- a TCB byte service needs a capability the shell
does not hold -- and the kernel reports that as EACCES specifically so an
operator can tell "denied" from "no such service" and from a broken transport.
Discarding it left that channel leading nowhere at the one place the operator
reads it. Both legs now append the rendered cause via
`libthyla_rs::err::Error::from_syscall_return`. `$errstr` keeps its existing
PREFIX, so assertions matching on "mount: cannot connect" still hold. The third
leg, the mount itself, names a cause only when the kernel gives one: since the
2026-09-25 Emount refusal a file mount point reads "mount: cannot mount at
PATH: not a directory" (an attach root is a directory), and the kernel's flat
-1 still reads "mount: cannot mount at PATH".


**`mount` of a 9P-mode service (2026-12-21).** The kernel attaches such a service at
the open (`/srv/tapestry`, `/srv/mac`), so the open answers with the tree's root and a
second attach was refused: the shell said "cannot attach" for a service `newns` mounts
with one call. `bi_mount` now asks what the open gave. A directory is a root, mounted as
it is, and an aname is refused for it; a socket is a byte-mode connection, attached as
before. A name that is itself a directory is refused before the open, so an ordinary
directory is never taken for a root.

**`bind` (B-3e, 2026-10-18).** `bind [-b|-a] [-c] new old` grafts `new`, a name
that already resolves in the shell's namespace, over `old`: one `t_open` of `new`
with `T_OPATH`, then `t_mount` with Plan 9's flags. It was pulled forward because
IDENTITY-DESIGN 9.7 M7 admits a create through a 9P session only to the session's
ends, so a user who runs tests in a tree on the system pool layers a directory of
their own over it (`bind -bc`) and the creates land in that layer. The grammar of
`mount` and `bind` lives in `mountargs`, outside the `backend` gate, so its tests
run on the host (`tools/test-rust.sh libutopia`); `builtin` asserts that its four
flag values equal libthyla-rs's. A repeated ordering flag (`-bb`) is accepted;
only `-b` with `-a` is refused. All three namespace builtins pass their names
through `ns_name`: a relative name is joined onto `$cwd` with the same lexical
`normalize_abs` that `cd` uses, because the kernel resolves a mount point from
the root only (`sys_resolve_mountpoint`), and before 2026-10-18 a relative mount
point named the root's entry, not one below `$cwd`. An absolute name passes
unchanged, and a trailing `/` survives the join: `normalize_abs` drops it, and
the trailing slash is how a name asks to follow a final symlink.

**`umask` (B-3e, 2026-10-19).** `umask [mode]` prints the shell Proc's creation
mask as four octal digits, or sets it from one to four octal digits of value at
most 0777 (UTOPIA-SHELL-DESIGN 9.1; IDENTITY-DESIGN 9.7 M8, operator vote
2026-10-19). It is a builtin for `cd`'s reason: the mask is the calling Proc's
own state, which every Proc it starts inherits, so a command would change only
itself. The kernel offers only an exchange (`SYS_UMASK`), so a bare `umask` reads
by exchanging twice, and its first exchange asks for 0777: anything this Proc
creates in the window comes out narrower than asked, never wider. Its grammar is
the pure `umaskargs` module (host-tested: `bad mask X`, the usage line for two
operands, four-digit output, every mask read back); the parse runs before any
syscall, so a refused mode changes nothing. u-builtin-test probe 14 witnesses the
default arriving, a set, a bare read leaving the mask unchanged and a refusal
changing nothing; viv-run.exp the printed form and the created modes.

**`unset NAME...` (operator vote 2026-10-28).** It removes each name from the
shell's variables and from the shell's own `/env`. Only the shell can do the
second: a removal acts on the remover's environment, so an `rm /env/NAME` the
shell spawns removes the name from `rm`'s copy alone. An empty name, one with
`/`, `.` and `..` are refused (`$status` 1, `$errstr` says which); a name `/env`
lacks, or one no environment could hold (a NUL, longer than a path component),
is not an error. ls-3b leg (o) witnesses both removals and both successes.

**Haul and Imperium (2026-09-17).** `mount /srv/NAME PATH [ANAME]` connects
a byte service, attaches it through SYS_ATTACH_9P_SRV, and mounts the returned
root in the calling shell's Territory. `unmount PATH` removes that entry.
Failures set `$status` and `$errstr`; like any built-in's they are not printed.
`abdicate` exits the elevated shell, allowing the imperium root to revoke the
whole scope. Foreground external execution passes console bytes through while
the child owns input, so the imperium key reaches the trusted episode.

Argument expansion now preserves the previous command's `$status` (including
`exit $status`). `Env.status_revision` detects whether expansion ran a
status-producing substitution: an empty expansion with no such write succeeds,
whereas an empty substitution retains its result. Boot probes cover prior
failure, empty plain expansion, and empty successful/failed substitutions.


Six public entry points, all over `&mut Env`:

- `eval_script(env, &Script)` / `eval_block(env, &[Statement])` — walk a parsed
  program or a statement sequence, returning a `StatementFlow`
  (`Normal` / `Return` / `Failed` / `Break` / `Continue`).
- `eval_statement(env, &Statement)` — one statement.
- `eval_expr(env, &Expr)` — the expression walker, over `&Env`.
- `eval_source(env, &str)` — parse and evaluate in one call.
- `deliver_pending_notes(env)` / `wait_pids_interruptible(env, pids)` /
  `aggregate_pipefail(...)` — the pieces the REPL drives directly.

`Env` is the runtime state: a scope stack, a function table, an alias table, a
note-handler registry, the job table, `$status` / `$errstr` / `$cwd`, and the
mode flags (`interactive`, `stdio_inherit`, `consctl_fd`, `job_control`).
`$cwd` starts at `/` in `Env` itself, which stays syscall-free for the host
tests. The live shell replaces it with the kernel's cwd at startup
(`Repl::adopt_kernel_cwd`, in [[sub-utopia-interactive]]), since `cd`'s
`normalize_abs` and `pathname::expand` both join relative input onto it.

## Mechanism

### Command resolution is three-way, in order

`eval_command` expands argv[0] through the alias table, then resolves
**function → builtin → external**. A function runs in a pushed scope; a builtin
runs in-process because it mutates shell state; anything else is spawned, with
`$path` handled shell-side (a bare name is searched over `/bin`,
`/goroot/bin`, `/clade/bin`, `/webkit/bin`, `/viv/bin`, `/viv/abin` in order
(`PROG_DIRS`) — first existing hit wins, a miss falls back to `/bin/<name>` for a clean spawn error; the
toolchain and phenotype dirs come last so `/bin` stays authoritative, and the
two `/viv` dirs are `MPHENO_LINUX` mounts so a Linux binary there runs
seamlessly; a `/`-bearing name is used as-is) and the actual resolution done by
the kernel against the caller's namespace. `/` left the list at B-1d: it was
there for the flat initrd root, where the pre-pivot shell found its programs;
the initrd now keeps them in `bin/`, which is `/bin` on both sides of the pivot
([[dec-2026-09-25-initrd-bin-directory]]), and a `/` entry would only have
searched the disk root ahead of the toolchain dirs. There are nineteen builtins under
twenty-one names (`source` / `.` and `type` / `whence` are pairs; `cd --` ends
option processing — the one way to enter a directory whose name begins with
`-`), and `BUILTIN_NAMES` — the list
`is_builtin` tests and `type` answers from — agrees exactly with `try_builtin`'s
dispatch arms. What `type` says is a sentence for a person, so a name or an alias
in it goes through `ansi::shown`. `mount`, `bind` and `unmount` are builtins for a structural reason their
module states: Thylacine clones the namespace at every fork, so a mount made by
a spawned command would land in the child's namespace and vanish with it. They
landed at `5c22f90d`, whose title says they compile but do not yet work in the
guest.

### The external spawn is one chokepoint, and `#!` is shell-side

Every external spawn — foreground, the raw-mode TUI path, a redirected command,
a pipeline element, and a background pipeline (five sites) — routes through
`build_command(argv)`, so a script runs identically in every position
(`./s.ut`, `./s.ut | grep x`, `./s.ut > out`, `./s.ut &`). Centralizing it is
what lets the one interesting thing it does happen everywhere at once.

That thing is `#!`. The kernel loads ELF only (ARCH §9.6.8); the shebang is a
**shell-side** convention, kept out of the kernel exactly as Plan 9 keeps it out
of its exec. `prepare_argv` resolves `argv[0]` through `$path`, then
`peek_shebang` reads the first 128 bytes and `parse_shebang_line` (pure,
host-tested) recognizes `#!interp [arg]`: a match rewrites the argv to
`[resolve($path, interp), arg?, prog, args…]` — the interpreter itself
`$path`-resolved, so `#!ut` works as well as `#!/bin/ut` — with at most **one**
argument after the interpreter (the Linux/BSD convention, the trimmed remainder
of the first line, no further word-splitting). A non-match (an `\x7fELF` head, an
unreadable file, any non-`#!` head) passes through unchanged; the shell never
re-peeks the interpreter, so there is no recursion (a non-ELF interpreter just
fails the kernel's ELF load with status 127).

The permission shape is Unix's, and it falls out of the mechanism rather than
being re-checked: reading the script to peek needs the caller's **R**, and the
kernel still gates the actual exec on the `OEXEC` **X**-bit — so a script needs
both, and the shell adds no gate of its own. A spawn failure (bad `$path`, a
kernel rejection) sets `$status = 127`, the bash convention.

### What a redirect's file refuses last

A server may refuse a file's last writes only at the file's last close, and only that close hears it. The command's own
is the last as a rule, and a coreutil says so and fails. When the command has ended before `spawn` lets go of the shell's
copy, the answer comes to the shell (`Child::lost`): `say_lost` prints `ut: write error: <cause>`, and a `$status` of 0
becomes 1. A background job's loss is printed only. A script's commands write to the stdout that the script's `ut` holds
until its end, so `ut` closes it itself then, with the same line and status (`shell/src/main.rs`).

### A here-document is a file, not a pipe

`heredoc_file` puts the rendered text in a waterhole
([[sub-kernel-waterhole]]) and gives the command a read-only handle to it as fd
0, before the command starts. The rule behind it: **the shell must never wait
for a command to read.** A foreground command has the terminal from its birth,
so a `^Z` can stop it while the shell is still writing; a stopped command reads
nothing, and a shell in a write does not notice the stop. With a pipe that hung
both for good once the text was longer than the pipe holds (4096 bytes).
`pty-4.exp` stops a command that never reads its 8193 bytes. The text is bounded
by what the shell's process may hold in memory, and an empty one is an empty
file.

### Implicit-fail is a mode, not a flag on the command

In script mode, and in the body of a `try` in either mode, a non-zero `$status`
after a statement converts the block's flow to `Failed`, so the failure ends the
enclosing `try`, function or script. Interactive mode suppresses it elsewhere;
the `?` postfix forces it regardless of mode. This is `set -e`'s intent with the
modes made explicit rather than global.

### A `try` ends at its first failure

`Env.in_try` holds while the body runs, whatever it calls included, so a
function called in there ends at its own first failure even at the prompt
([[dec-2026-12-29-try-stops-at-the-first-failure]], scripture 7.7). `Failed` is a
flow apart from `Return`: `eval_try` runs the `catch` for `Failed` and for an eval
error alone, and lets a `return`, a `break`, a `continue` and an `exit` through
with whatever `$status` they carry. A function's call turns `Failed` into `Normal`
as it does with `Return`, and the block it stands in asks again whether that ends
it; so `f || g` runs `g`. An error met while an interrupt is pending is not caught.
Behind the body `in_try` is what it was before, so a failure in the `catch` belongs
to the outer `try`, if there is one.

A note's handler that `mask note` lets run in the middle of a `try` is evaluated
with `in_try` off, and `$status` is put back behind it, there and at the prompt.

Until 2026-12-29 the body ran on behind a failure and the `$status` it ended with
decided, so `try { cmp a b; echo same } catch { echo differs }` said "same" of any
two files, a `return 3` in a `try` ran the `catch`, and so did an `exit 3`. The host
tests are `a_try_ends_at_its_first_failure` and the four behind it.

### `$status` is read before it is settled

A statement's words are expanded against the status the *previous* command
left: `echo $status`, `let saved = $status`, `exit $status`, and a bare `exit`
(which exits with the current status) all read it. So nothing may reset the
register before expanding, and what a statement reports is settled afterwards:

- **A command name reports its own exit.** A function body, and the text an
  `eval` or `source` runs, starts from the caller's status, as in rc and bash,
  so `fn f { return }` after a failure returns that failure.
- **A statement with no command of its own** (a `let`, a bare assignment, a
  line whose words expand to nothing) succeeds, unless a command substitution
  ran while expanding it. In that case the substitution's exit stands
  (scripture 8.7: `let output = $(cmd)`). `succeed_unless_substituted` decides
  this from `Env.substitutions`, a monotonic count bumped once per substitution
  at `run_command_substitution_script` and read before and after the expansion.
  Comparing `$status` before and after cannot decide it, because a substitution
  may exit with the value already in the register.
- **A body that runs nothing** succeeds: an empty function, an `eval` or
  `source` whose text holds no statement (`eval_source_as_command`), and an
  empty `try` body, which therefore never runs its `catch`, and an empty
  `catch`, which lets the failure pass. `if`, `while`,
  `for` and `case` already reported 0 when they ran nothing. The REPL calls the
  plain `eval_source`, so an empty line leaves `$status` alone.
- **A `catch` starts from the failure's `$status`**, so `catch { echo $status }`
  says it. In `while (1) { try { ask; break } catch { pause } }` a failed `ask`
  never reaches the `break`, and the first success leaves the loop
  (`a_wait_loop_goes_round_until_its_question_succeeds`).

From 2026-06-08 (`e9e0aa92`, command substitution) to 2026-09-16 the order was
the other way round in `eval_command`, `eval_let` and `eval_assign`: each reset
`$status` to 0 before expanding, so every read listed above saw 0 while the
status after each command stayed correct. The multi-element pipeline, redirect
and substitution-body expansions never had the reset, so `echo $status | tr ...`
read the true value throughout. Every boot probe read the register from Rust
(`Env::status`, `Env::get`) rather than through a statement, which is why none
of them failed. `u-builtin-test` 8b and `u-subst-test` 6b now read it the way a
script does, one leg per site, and print every failing leg with the value it
saw.

### `&&` / `||` short-circuit lists

`eval_and_or` runs the first pipeline, then each later pipeline only if its
connector is satisfied by the running `$status` (`&&` → 0, `||` → non-zero). A
link's non-zero exit is consumed by its connector rather than propagated, so
only the list's *final* `$status` reaches the block loop's implicit-fail check —
which is why `a || b` tolerates `a`'s failure when `b` succeeds (scripture 8.6).
A control-flow escape (`return` / `break` / `continue`) from any operand wins
immediately, and a visible `?` on the leading command still forces propagation
even interactively (the `should_propagate_failure` AND-OR arm). The parser
builds the `AndOr` node only when a connector is present, so a lone pipeline
never reaches this path.

### Two foreground wait paths, chosen by whether the session dance succeeded

On the console the kernel routes a Ctrl-C to the console *owner* — the shell —
so `wait_pids_interruptible` turns the blocking reap into a poll on the shell's
own note queue and **forwards** an arriving `interrupt` to the still-live
foreground pids. Reap truth stays a per-pid `WAIT_WNOHANG` sweep; the
`child_exit` note is only the wake, and a bounded backstop timeout covers a
coalesced or mask-deferred one so the wait can never hang. With no note queue
open the whole path degrades to a plain blocking by-pid wait.

On a pts the routing inverts — the kernel fans a terminal signal to the
foreground *process group* — so each job is born in its own group, a foreground
one with the terminal (`Command::job`, [[sub-libthyla-rs]]), and
`run_foreground_jc` waits stop-aware (`WAIT_UNTRACED`) and
takes the terminal back and rewrites the line discipline on **every** outcome
including a stop. What it rewrites is `mode_after_child`: cooked while a line or a note
handler is running (`Env.line_running`, set by the REPL), the prompt's mode otherwise.
On entry it writes `CHILD_MODE` only when neither is, since the job is already running
and may have set modes of its own. It gives a new job no terminal, since the job may have
passed its own on by then, as a nested shell does; only `fg` hands one over, before the
continue. No note forwarding happens on this path.

A pipeline's first element leads the group and the others join it. When everyone in it has
exited before the next one starts, that one leads a new group, which takes the terminal and
is the job's from then on; the elements before it are only waited for, by pid. Until
2026-12-22 the shell moved each element after its spawn, and a Ctrl-C between the two calls
reached the shell and not the job.
 Every job-control arm
is inert while `job_control` is `None`, so the console path is unchanged by the
existence of the other one.

`run_program(env, argv)` is the way in for words that nobody typed (`ut --run`,
[[sub-utopia-interactive]]): straight to `exec_external`, so that a program gets the
raw mode, the group of its own and the messages of a typed command, and a function
or a built-in of the same name is not looked at.

The stop-aware wait returns the kernel's packed `wait(2)` word, and
`jobs::status_of_packed` turns a reaped one into `$status`: the exit code for
an exit, **128 + the signal** for a death by note or fault (gcpark-b,
2026-10-12) — the bash convention, so a job ended by Ctrl-C reads 130 and one
that called `abort()` 134. The kernel had no signalled shape before gcpark-b,
and this path read every death as exit 1; with the shape in the word, the old
decode would have read a death as `$status` 0, which is why the decoder and
the kernel change landed together. Since 2026-10-13 every other wait packs too
([[dec-2026-10-13-ut-status-packed]]; gcpark-b audit F3): the console and
passthrough paths (`exec_external_raw`, `exec_external_passthrough`), command
substitution, `wait_pids_interruptible` (its blocking degrade and its WNOHANG
sweep), the background reaper and the `wait` builtin pass `T_WAIT_PACKED`
(with `T_WAIT_WNOHANG` where they poll) and decode a reaped word once with
`status_of_packed`, so a death by note sets `$status` to 128 plus the signal in
a script and a substitution as at the prompt, and the job table holds decoded
statuses on every path. A raw 1 read through the decoder would be SIGHUP (129)
and a packed exit read raw would be N << 8, so the flag and the decode change
together at each site. `status_of_packed_reads_exits_and_deaths` is the host
test; `pty-4.exp` requires 130 after `fg` + Ctrl-C, and 139 for
`pouch-hello-fault` in a `let x = $(...)` and as a script's exit code (a
failed command ends a script, which exits with that `$status`).

**Who reads the shell's input** (2026-12-25, UTOPIA-SHELL-DESIGN 10.5, PTY-DESIGN 4.2).
`passes_input` is the one rule, for a command that names no input of its own and stands
in front, behind (`&`) or in a substitution. Under job control one in front has the
terminal, and so has one behind: it is stopped by `tty:ttin` when it reads, so it takes
nothing typed at the prompt. In a script (`Env.script_input`, set by `ut` when it runs a file
and its fd 0 is open) one in front and a substitution's first get the script's input, and one
behind gets none, as in rc and sh. Everywhere else the input is a pipe that has ended, because
the line editor reads fd 0. Until 2026-12-25 a script's commands got that too, and no
script could be a filter. The table is `who_gets_the_shells_input` on the host; on the device
`u-redir-test` runs four scripts behind a pipe and one without an input, which must fail, and
`jc-probe`'s leg nested has a `head` and a `ut` in a script read the terminal.

A stop is kept per element (`JobPid.stop`, the signal) and announced per job, once:
`mark_stopped` notes the step from running to stopped, `take_notifications` says it,
and a continue before that takes it back. `set_stopped` is for the caller that prints
the stop itself, `fg`'s wait: the group wait takes one element's report, the others'
stay latched in the kernel, and the next sweep reads them as the same stop.
`job_pid_news` is the one by-pid wait of the reaper and of `wait`
(`T_WAIT_UNTRACED | T_WAIT_CONTINUED | T_WAIT_PACKED`); the kernel keeps only the
latest of a child's stops and continues, so one call per sweep has the news. `wait`
ends at a stop, with 128 plus the signal, since only this shell would continue the
job. A stop posts no `child_exit`, so what finds one is the note poll's own 100 ms
timeout, and an idle prompt prints it only after the next command. A stopped job is stopped for each of its
elements (`JobTable::job_stop_of_pid`), so that `wait` on a pipeline does not go on for the one that reads its own notes
and runs. Each pass of `wait` asks about every live pid of the jobs it was given, also when it was given one pid
(`live_pids_of_jobs_with`). `bg` and `kill %N` sweep first, for the stop may be news; `kill %N` continues a stopped job after `term`, which
it could not take otherwise. On the device:
`jc-probe`'s legs catstop, ahead and ttin.

For fd-0 input readiness the shell polls a side fd, `/dev/pts/<n>ready`
(`JobControlState.poll_in_fd`), while still reading fd 0 itself; a failed
ready-open degrades to polling fd 0, which ptyfs answers as well. That is what
lets a native `ut` service Ctrl-C at an otherwise-idle pts prompt.

### `fg` gives a full-screen program the terminal raw

A job of one command that is in the raw-mode set is marked so when it is started with
`&` (`JobTable::set_raw`). `fg` then writes `RAW_MODE` before the handoff and puts the
screen back after the job, as `exec_external_raw` does for the same program in front.
Until 2026-12-25 it got the line mode of an ordinary child, and its keys waited for
Enter (S29-485). A pipeline is never marked: in front it is not run raw either.

### The raw-mode set is a closed allowlist, and joining it is a deliberate act

Programs that need the console as an unprocessed byte pipe — the editor, the
pseudoterminal host, the process monitor, the graphics bench launcher, and now
the deck presenter — are named in a **fixed list** matched on the command's
basename, with the path form covered too.

**The default is cooked, and joining requires an edit plus a test.** Nothing
infers raw mode from what a program does, so a new full-screen program gets the
line discipline until someone says otherwise — the same absence-as-safe-default
shape as the substrate's watchpoint exemption, and it holds for the same reason:
the exemption is keyed to the programs that need it rather than to a list of the
ones that do not, so a new arrival inherits nothing by accident.

The per-entry justifications are worth keeping in the list rather than
compressed away, because they are not the same reason. The pseudoterminal host
wants the outer console as a raw pipe **because the terminal it hosts is the one
line discipline** — two disciplines in series would double-cook. The others are
full-screen renderers. A future entry owes its own sentence; "it looks like a
TUI" is not the criterion.

The deck presenter (2026-09-22) is the first entry that is **not** a full-screen
renderer, and it pays the sentence the paragraph above asks for. It joins for the
**input half only**: it needs byte-at-a-time reads with no echo so a keystroke
turns a slide, and it needs signal cooking off so its own quit handling runs
rather than a note terminating a talk. It deliberately never enters the alternate
screen — that is the mode in which a tile paints its raw character grid instead
of the rich document, which would discard the very rendering it exists to show —
so the restore backstop's leave-alt-screen escape is inert for it, harmlessly.

That splits the entry's cost in two, and only the second half is obvious. Signal
cooking off means **the habitual interrupt key becomes a byte the program must
answer itself**, so a member that does not answer it cannot be left by the key
every user reaches for first. Output translation off means a member emitting a
**document** rather than positioned cells must supply its own line-ending
translation, because the argument for turning it off — that a full-screen program
owns every byte it writes — is an argument about renderers, and a document's
lines end in a bare feed. Both are properties of *membership*, not of being a
TUI, which is why a non-renderer can hold the entry at all.

### A note read while looking for something else is held, not dropped

`try_read` consumes the queue front, so any path that scans for a particular
note must retain what it reads past. Both scanners do: the foreground drain
forwards `interrupt`, swallows `child_exit` (so the fd stops advertising
`POLLIN` and the next poll genuinely blocks), and defers everything else; the
strided loop poll defers every non-`interrupt` note it passes. `Env` holds them
FIFO and `deliver_pending_notes` fires them **before** draining the live queue,
preserving arrival order across the boundary.

### The note mask mirrors the kernel's, and `mask note` swaps it whole

The shell keeps a model of the kernel note mask (`Env.note_mask`) seeded to
`just(Pipe)` — the process default is pipe-masked (a pipe write to a dead reader
is EPIPE, not death), and `mask note` SWAPS the whole kernel mask, so the model
must carry `pipe` or the first `mask note` block would clobber it and a later
shell pipe-write would terminate instead (#237). Registering a handler with `on
note <name>` *unmasks* that note's class, so an `on note 'pipe'` handler can
actually receive the note it was written for — the mirror of pouch's
`sigaction(SIGPIPE, handler)` clearing the mask bit. Names map to kernel classes
through `note_class_for_name`, where any `tty:`-prefixed name (`tty:susp`,
`tty:winch`, …) resolves to the single `NoteClass::Tty` bit, so `mask note
'tty:susp'` masks the whole tty family — matched by prefix rather than by
enumerating the five, because before this arm existed that exact `mask note
'tty:susp'` parsed, ran its body, and masked nothing. `term` maps to its own
`NoteClass::Term` (2026-10-13), and `usr1` and `usr2` to theirs (2026-11-02).

### `kill` sends `term` by default (2026-10-13)

`kill {%N | pid} [note]` posts `term` when no note is named (operator vote of
2026-10-13; UTOPIA-SHELL-DESIGN 9.1's terminate request, POSIX `kill`'s
SIGTERM), so a job it ends reads `$status` 143. From U-7b until S-2 the default
was `interrupt`: the `snare:term` the design named is kernel-synthetic and no
userspace-postable terminate request existed. `interrupt` stays Ctrl-C's note
and `kill` the non-catchable force; a `snare:` name is refused. A `term` the
shell itself receives with no `on note 'term'` handler falls through
`dispatch_note`: an interactive shell reads its own notes and ignores it, as
bash ignores SIGTERM, while a script never opens its notes, so a `term` ends
it by the kernel's default. `u-job-test` item 12 reads 143 for `kill %1`;
`u-7-test` flow 5 ends a blocked sleeper once per latch (`kill <pid>
interrupt` 130, the default 143).

`kill` sends to every pid it names and sets `$errstr` to the first refusal,
worded from the kernel's reason (2026-10-14,
[[dec-2026-10-14-postnote-errnos]]): `kill: N: no such process`, `kill: N:
not a child of this shell`, `kill: N: its note queue is full`, or `kill:
NAME: not a note a program can send`; until then one message covered all of
them. A job that has died but not yet been reaped accepts the note.

### A backslash counts only where a word is a pattern

A word reaches the evaluator as written, escapes and all
([[sub-utopia-parser]]), and what a `\` means depends on which of three readers
takes it:

- **As a value** -- `eval_value_token` for an argv word or a redirect target,
  `eval_expr` for an expression atom -- the word is `unescape`d: `a\ b` is
  `a b`, `\*` is `*`.
- **As an argv glob.** `glob_candidate` asks `glob::has_unescaped_meta`, so a
  word globs only when it carries a meta its own `\` does not escape, and
  `rm \*` removes a file named `*`. `pathname::expand` hands the word to
  `glob::path_pattern`, which splits it on every `/` (an escaped one too: no
  component can hold a slash), takes the leading meta-free segments as the
  literal start directory -- a value, so `my\ dir/*.txt` starts in `my dir` --
  and returns the rest as written for the matcher, where `\x` is a literal `x`
  (POSIX fnmatch), inside a bracket expression too.
- **As a `case` arm or a `matches` pattern** -- `expr::eval_pattern`. A bare
  word contributes its text as written, so `a\*` matches only `a*`; every
  evaluated part -- a quoted string, a variable, a substitution -- contributes
  its value through `glob::escape_backslashes`, so its backslashes match
  themselves, as a quoted pattern's always did. A `^` concatenation combines
  the two through `concat_with`, the function the value path uses, so the two
  readings cannot drift apart.

Before 2026-09-23 the lexer resolved each escape and `glob_candidate` gated on
`has_meta` of the resolved text, so by reading `evaluate_argv`, `rm \*` removed
every file in the directory. Quoted parts of a pattern are unchanged, including
their glob metas: a quoted `'*'` in a `case` arm is still a wildcard (Caveats).

### The recursion bound is ONE counter with two entry points

`EVAL_MAX_DEPTH` (64) bounds the eval stack the way the parser's counters
bound the parse stack — but here a single counter is the deliberate choice, and
the reason is written at both charge sites: *"Shares Env's eval-depth counter
with eval_block so the bound holds across mixed function/source/subst nesting."*
A shell mixes its recursion shapes in one expression (`fn f { echo $(f) }`
recurses through a function call, a substitution and a block on each turn), so
per-shape counters would each stay under their own bound while the stack
overflowed anyway. See Prosecution for what that buys and what it costs.

What the counter cannot see is the expression between two levels. The parser allows one
60 groups of 250 operators deep, and evaluating it takes 6575 KiB in the measured host
build, against 8 MiB. So `eval_expr`, `eval_statement` and the counter's own entry also
ask `crate::stack` ([[sub-utopia-parser]] has the check) and answer `RecursionLimit`.
`eval_statement` needs its own because a case arm's statement reaches it again with no
block in between. A glob's walk is a worklist since the same day: a long pattern over a
deep tree costs heap, and no open directory waits on a descent.
A function's body and a note handler are `Rc`s shared with the tree, since copying one
recurses with no check at all. A positional reads only the innermost frame a call bound `*`
in, so a body given fewer arguments than its caller reads empty, not the caller's. A `^`
stops at 64 MiB of product with `ListTooLong`: running out of memory ends whoever touches the
next page.

## Data structures

- **`Value(Vec<String>)`** — the unified list model: a scalar is a one-element
  list, so argv expansion is the identity on the representation rather than a
  conversion. `as_int` treats an empty value as 0 and a multi-element value as
  its space-joined form.
- **`Env`** — the scope stack is a `Vec<BTreeMap<String, Value>>` (BTreeMap
  because `alloc` has it and `HashMap` would pull in a dependency). `$status`,
  `substitutions` (a `u64` count of substitutions run, compared only across two
  readings) and `eval_depth` are `Cell`s so the `&Env` expression path can
  write them; every other field is plain.
- **`JobTable` / `Job`** — a job is a `&`-launched *pipeline*, so it tracks N
  pids and is Done only when all of them are reaped, and stopped as soon as one is.
  Specs climb while jobs
  coexist and reset to 1 when the table drains.
- **`StatementFlow`** — the five-way control-flow result the block walker
  interprets.
- **`EvalErrorKind`** — ten variants, each carrying the span of the offending
  expression.

## Concurrency

None inside the evaluator: `ut` is single-threaded and the whole layer runs on
one stack. The interesting concurrency is *external* — the shell is racing its
own children — and it is handled by making the reap the ground truth rather than
the notification. A `child_exit` note is treated purely as a wake; every
decision about whether a child has finished comes from a `wait_pid_for` call.
That ordering is what makes a lost, coalesced or mask-deferred note a latency
event instead of a hang.

Three interior-mutability points exist for one reason each: `$status` so a
command substitution reached through `&Env` can record the inner command's exit,
`substitutions` so the same path can count itself, and `eval_depth` so it can
charge the shared recursion counter.

## Invariants enforced

**None from the enumerated set** — this is client code over a validating kernel.
It *depends* on four:

- **[[inv-i19]]** — note delivery order and exactly-once consumption. The
  deferred-note queue exists because `try_read` consumes; the shell preserves
  arrival order across its own scan-and-hold.
- **[[inv-i20]]** — the pts stop leg. `WAIT_UNTRACED` stop reports and
  `SYS_TTY_CONT` resumes are the shell's half of job control.
- **[[inv-i27]]** — console *owner* is distinct from console *attach*. The shell
  sets line discipline through a forwarded ctl fd and is never console-attached;
  the child it hands the console to touches neither.
- **[[inv-i28]]** — path resolution. The shell does `$path` selection only; the
  kernel resolves and X-searches.

The layer does hold one property of its own, on no list: **no script, however
recursive, overflows the EL0 stack** — the liveness twin of the parser's, one
level up.

## Error paths

Two dispositions, deliberately separated. A *command's* failure — a bad
argument, a missing file, a failed spawn — is not an error: it sets `$status`
(127 for a spawn failure, the bash convention) plus `$errstr` and returns
`Ok(Normal)`, so the implicit-fail discipline decides what happens next. A
command that was not started also gets one line on the shell's stderr
(`say_not_started`, vote M119), since it can say nothing itself: in front, behind
(`&`), in a pipeline, in a command substitution, and when a redirect's target
does not open (`not_run_line`, which shows a control character as `?`). The
line gives the system's words for the reason (`> f: open failed: permission
denied`), as a here-document without room, `source` and a refused `pipe()` do.
`$errstr` after a refused start is the exception: it keeps the error's name
(`spawn failed: NotFound`), which the manual gives to scripts. An
*evaluator* error — non-numeric arithmetic, division by zero, an unimplemented
form, recursion exhaustion — is an `Err` carrying a span.

`Env::emit_err` is the shell's stderr, as `emit_line` is its stdout: fd 2 where the
shell holds one, the log otherwise. A script's own error and the trace go there too.
Both went to the log until 2026-12-22, so on a pts they came out on the machine's
console and not on the user's terminal. **What a terminal that is gone does not take
is dropped, and not logged** (`say_or_log`): a job that outlives its closed tile goes
on writing, the log is the machine's, and until 2026-12-25 the lines of such a job
went there once the ring of its dead terminal was full.

Depth exhaustion goes through the ordinary error channel, so a runaway
recursion is a message and a prompt rather than a dead shell.

## Performance

Not a measured surface. One deliberate cost control: the loop interrupt poll is
strided (every 128 iterations) so a hot pure-eval loop does not pay a `try_read`
syscall per turn, bounding Ctrl-C latency to a handful of iterations instead of
one. A function call polls on the same stride, because a body recursing through `try` takes exponential time with no loop in it.

`Env` marks the count of writes to `$errstr` as each statement begins. The REPL prints `$errstr` only if it was written since that mark, so an error that wrote nothing prints its own kind and not an earlier statement's text.

## Prosecution

- **The recursion counter must stay shared.** Splitting it per shape — one for
  functions, one for substitutions — would let each stay under its own bound
  while the composed stack overflowed. That is the property the single counter
  buys, and it is the opposite of the parser's answer to a superficially
  identical problem.
- **Every charge site must pair with a leave on every path.** Both do it the
  same way: an outer `enter` / `leave` wrapper around an inner body function, so
  the leave is unconditional across every `?` in the body. A new charge site
  written inline, with `?` between enter and leave, leaks depth until the shell
  wedges at 64.
- **`eval_block`'s empty-slice early return is load-bearing, not an
  optimization.** It returns before charging depth because the error it would
  otherwise raise needs `stmts[0].span`, which an empty slice does not have.
- **A new note scanner must defer what it reads past.** `try_read` consumes;
  both existing scanners hold non-matching notes for the post-command drain. A
  third that dropped them would silently lose `on note` handlers.
- **A new foreground wait path must restore the terminal and the line
  discipline on every outcome, stop included.** `run_foreground_jc` does the
  restore before it branches on the result, which is what makes the stop case
  correct by construction rather than by remembering.
- **Reap truth stays the wait, never the note.** A path that concluded a child
  had exited from a `child_exit` note would break the moment one was coalesced.
- **A statement settles `$status` after expanding its own words, never before.**
  A reset placed before the expansion passes every test that reads the register
  from Rust and silently zeroes every `$status` a script reads. That is exactly
  how the `e9e0aa92` ordering went unnoticed for three months. A new statement
  kind, or a new path through an existing one, earns a leg in `u-builtin-test`
  8b that reads `$status` through a statement.
- **"A substitution ran" is counted, never inferred.** Any test of the form
  "`$status` changed during the expansion" misreports a substitution that exits
  with the value already in the register. `u-subst-test` 6b pins that case
  (`false` then a bare `$(seq)` line reports 1).

- **A new reader of a word's text must say which reading it wants.** The value
  (`unescape`), the pattern (the text as written, through `has_unescaped_meta`,
  `path_pattern` and the matcher), or the spelling (keywords, identifiers).
  Reading the raw text as a value leaks a backslash into argv; unescaping a
  pattern turns `\*` back into a wildcard, which is the defect this closed.
- **A new pattern part enters through `pattern_value`.** An evaluated part that
  skipped `escape_backslashes` would read a quoted `C:\dir` as `C:dir`;
  `u-glob-test` C pins the quoted case, and each of its escaped cases has a twin
  that must fire, so a 0 cannot come from a pattern that never matches.

## Seams

- **Subshells and in-process pipeline elements are unimplemented**, and the
  reason is structural: both need a fork that re-runs a parsed body in the
  child, which the spawn-then-exec process model does not offer.
- **Command substitution accepts only a single pipeline of redirect-free
  external simple commands** — no builtin, no function, no background, no
  redirect, no control flow. Seven explicit refusals, each its own message.
- **Process substitution** needs a `/proc/self/fd/N` surface the kernel does not
  expose; the comment saying so is current and correct, which is worth noting
  given its neighbours.
- **Aliases expand one pass**, so alias-of-alias does not fully resolve. The
  `alias` / `unalias` builtins that would let a user create the loop hazard are
  the deferred half; the table and the expansion already exist.
- **`**` in a glob is not special-cased** — it behaves as `*`, matching one path
  component, so recursive descent is future work.
- **Positional parameters are bound but cannot be referenced.**
  UTOPIA-SHELL-DESIGN 5.5 says *"`$1`, `$2`, ... refer to positional args; `$*`
  is the list"*, and `invoke_function` and `Repl::run_script` do bind `1`..`N`
  and `*`. But the lexer starts a variable name only at `[a-zA-Z_]`, so `$1` is
  a parse error (`EmptyVarName`) and `$*` never lexes. Functions use named
  parameters (`fn f a b { ... }`). Tracked as #138, a v1.x item in
  `docs/UT-NORA-ERGONOMICS.md`.

## Caveats

- **The `backend` half's tests run (2026-11-04).** `expr`, `stmt`, `env` and `repl` hold
  69 tests that no machine had compiled. They run in `tools/test-rust.sh`'s `host-test`
  pass, against libthyla-rs's ENOSYS stubs, so a pass there means the test took no real
  syscall. Three failed on their first run, and each stood for documented syntax that did
  not parse ([[sub-utopia-parser]]). The evaluator gained rc's `~`, any element against any
  pattern, and an index in a command word.

- **OPEN, the operator's vote (2026-09-23): a QUOTED glob meta in a `case` arm
  or a `matches` is still a wildcard.** `case $x { '*' => ... }` matches every
  `$x`, and so do `"*"` and a variable holding `*`: a pattern's evaluated parts
  keep their metas live. rc and POSIX both make a quoted pattern character
  literal (rc's `~ $x '*'` matches only a star). Scripture 7.1 and 7.3 say
  nothing either way, and nothing in the tree depends on the current reading --
  measured: three `.ut` scripts, 81 `.exp` gates and 29,838 Rust string
  literals in 394 files, where the only quoted `case` patterns hold no meta.
  The machinery for either answer is in place: `pattern_value`'s value arm
  would escape a quoted part's metas as well as its backslashes. Held for the
  operator, because it changes what an existing script means.
- **One escape path has no device witness, by construction.** The literal
  start directory's unescape is witnessed only by `path_pattern`'s host test,
  since no directory on the ramfs has a name that needs an escape. A break at
  that call site passes the boot. The dot rule's call site in `pathname::walk`
  (`leading_dot`, host-tested) passes the boot too, since the ramfs root holds
  no dotfile; `ergo-1` leg g asks it in a home directory: `*` leaves a hidden
  file out, and `.*` names it and neither `.` nor `..`, which
  `libthyla_rs::fs::ReadDir` never yields.
- **The main expression entry point is documented as a pure function and it
  spawns processes.** `eval_expr`'s doc comment says *"Pure function with
  respect to the AST; side effects are limited to errors raised through
  `EvalResult`"*. Since command substitution landed, an expression containing
  `$(cmd)` spawns children, captures their stdout, and writes `$status`. The
  crate knows: `Env`'s `status` field comment calls command substitution *"the
  first side-effecting expression atom -- it spawns a child + captures its
  stdout"*, and explains that the field is a `Cell` precisely so a `&Env`
  evaluation can have that effect. Two files describe the same function's purity
  in opposite terms, and the wrong one is the doc comment on the function.

- **`export` is declined for want of a mechanism that exists, and the shell
  already links the module that says so.** The builtin module's deferred list
  reads *"set / export -- envp passing to children does not exist (SYS_SPAWN
  carries argv only); export is meaningless until it does."* The premise is
  still true and the conclusion is not: the environment is a per-Proc `/env`
  device, mounted by init (which extincts if the mount fails) and inherited by
  children through the kernel clone at fork. The runtime library's own module
  header calls the gap *closed by the /env device* and exposes a reader — and
  the shell imports that module, calling it from the `cd` builtin about a
  hundred and fifty lines below the deferred list. What makes this the sharpest
  instance of a shape the arc keeps finding is that **the stated reason never
  became false, only irrelevant**, so anyone who re-checks it confirms it and
  moves on. Task #106.

- **A console-detection comment names a defense the kernel removed; a second
  one silently carries the case.** The pts-detection helper documents its
  console answer as *"devcons has no `stat_native` -> fstat fails"*. The console
  Dev gained `stat_native`, so the call now succeeds and reports a character
  device — which means the mode gate this function checks *first* also passes.
  The correct answer rests entirely on the qid check, and only because the
  kernel side deliberately made the console's flag bit disjoint from the pts
  one and documented that choice. The code is right; the comment tells a
  maintainer that the surviving gate is redundant. Task #107.

- **Eight of the ten files open with a header describing the sub-chunk that
  created them, and the stale halves are the "deferred" lists.** The expression
  module is the sharpest: it lists command substitution and backtick as
  deferred, five lines above the `use` that imports the substitution runner, and
  both arms are live. The statement module's deferred list is three-fifths
  stale — redirects, background and filesystem glob expansion have all shipped.
  The asymmetry is what matters: a stale *implemented* entry is harmless, since
  a reader looking for the feature finds it; a stale *deferred* entry tells a
  reader that a working feature does not exist. The counter-example sits in the
  same directory — the builtin module's deferred list was updated in place when
  the alias table landed, which is the proof that maintaining these is possible.
  Task #108.

- **The note dispatcher carries two stacked doc comments that contradict each
  other.** The superseded one was left above its replacement, so the rendered
  documentation states that an unhandled `interrupt` at a sync point is benign
  and then that it is the return value the idle poll loop reads to cancel an
  in-progress line edit. Both paragraphs describe the same function; only the
  second is true.

- **The job table was made pure specifically to be host-testable, and for its
  whole life that property did not exist. It does now (2026-09-22).** The module
  header gives the design rationale: the table performs no syscalls, so the REPL
  must drive the reaping and feed results back, *"keeping the table pure makes
  it host-testable against injected `(pid, status)` pairs."* The crate's tests
  did not compile at all (task #105) — a real design constraint accepted to buy
  a property that had never existed. The `backend` feature split fixed that:
  `eval::jobs` is on the pure side of the line and its tests run.

  **`eval::expr` and the syscall-bearing modules are still behind the gate, and
  for `expr` the reason is worth stating.** It makes no syscall of its own, but
  expansion genuinely reaches into `stmt` (command substitution) and `env` —
  `$(...)` runs a pipeline. That is coupling in the shell's design, not an
  accident of imports, so its 29 tests stay stranded until someone restructures
  the evaluator. (Its use of `glob` is the pure matcher only -- the `matches`
  operator and case-as-expression -- which stopped being a coupling on
  2026-09-23.) `builtin`, `console`, `env`, `pathname` and `stmt` are gated
  because they do call syscalls, which is exactly the layering rule the crate
  already states: only the built-ins whose purpose is to mutate THIS Proc reach
  for one. At 2026-09-23 the crate still strands 71 of its 409 tests: `eval::expr`
  29, `eval::stmt` 14, `eval::env` 5, and `repl` 23 ([[sub-utopia-interactive]]).
  `tools/test-rust.sh` prints the figure per crate ([[sub-substrate-gates]]).

  **Globbing was split the same way (2026-09-23).** `eval::glob` had grown the
  argv-time filesystem walk beside the pattern matcher, so the matcher's eleven
  tests -- every one of them about matching, none about the filesystem -- were
  stranded with the one function that calls `fs::read_dir`. `glob` is the pure
  matcher again, as its own header always said it was, and its tests run on the
  host; `eval::pathname` (POSIX's "pathname expansion") holds `expand` and its
  walk, moved byte-for-byte and gated, and `u-glob-test` witnesses it at boot.
  The escape fix moved the walk's preparation back out (`glob::path_pattern`),
  so the gated file now holds only what needs `read_dir`.

  **`console`'s vocabulary was lifted out** into `eval::discipline`
  (2026-09-22), and it is the clearest case for why the `backend` split was
  worth making. The mode strings, the screen-restore sequence and the two name
  predicates are pure; `is_raw_command` in particular is the hardcoded basename
  set deciding whether a child gets the raw-mode dance — extended for `lantern`
  in that same arc — and it sat in a module gated for three unrelated
  `t_write`/`t_fstat` calls, so its tests ran nowhere. The module had already
  met the problem and worked around it locally rather than escalating: four
  compile-time asserts mirroring four `#[cfg(test)]` assertions, under a
  comment saying the crate *"has no host test harness ... so the `#[cfg(test)]`
  literal asserts below never run. These do."*

  A pure sibling replaces the mirrors with execution. The `const _: ()` guards
  are KEPT anyway, deliberately: they fire on the device build, where a host
  test cannot, so the two now cover different machines rather than the same one
  twice. Measured — dropping `lantern` from the allowlist fails
  `is_raw_command_matches_nora_by_basename` on the host in milliseconds, where
  before it could only have been caught by a boot.

## Provenance

[[chg-2026-08-03-utopia-eval-sweep]].

[[chg-2026-08-16-seven-small-surfaces]] records this interval.

[[chg-2026-09-06-utopia-eval-shell-arc-notes]] folds the `&&`/`||` eval half,
the six-entry `$path`, `cd --`, and the settled notes-mask changes.

gcpark-b (2026-10-12) adds `jobs::status_of_packed`: a job-control death sets
`$status` to 128 + the signal. sig S-1 (2026-10-13) makes every wait pack.
