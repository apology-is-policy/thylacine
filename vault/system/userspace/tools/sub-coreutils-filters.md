---
id: sub-coreutils-filters
type: sub
title: "The filters — thirty-six tools kept byte-clean by not linking the module"
parent: moc-userspace-tools
code:
  - usr/coreutil-smoke/src/late.rs
  - usr/coreutil-smoke/src/main.rs
  - usr/coreutils/src/bin/aurora-push.rs
  - usr/coreutils/src/bin/basename.rs
  - usr/coreutils/src/bin/cat.rs
  - usr/coreutils/src/bin/chmod.rs
  - usr/coreutils/src/bin/clear.rs
  - usr/coreutils/src/bin/cmp.rs
  - usr/coreutils/src/bin/cp.rs
  - usr/coreutils/src/bin/cut.rs
  - usr/coreutils/src/bin/date.rs
  - usr/coreutils/src/bin/dirname.rs
  - usr/coreutils/src/bin/echo.rs
  - usr/coreutils/src/bin/env.rs
  - usr/coreutils/src/bin/false.rs
  - usr/coreutils/src/bin/head.rs
  - usr/coreutils/src/bin/hexdump.rs
  - usr/coreutils/src/bin/id.rs
  - usr/coreutils/src/bin/mkdir.rs
  - usr/coreutils/src/bin/mv.rs
  - usr/coreutils/src/bin/pwd.rs
  - usr/coreutils/src/bin/realpath.rs
  - usr/coreutils/src/bin/rm.rs
  - usr/coreutils/src/bin/rmdir.rs
  - usr/coreutils/src/bin/seq.rs
  - usr/coreutils/src/bin/sleep.rs
  - usr/coreutils/src/bin/sort.rs
  - usr/coreutils/src/bin/tail.rs
  - usr/coreutils/src/bin/tee.rs
  - usr/coreutils/src/bin/touch.rs
  - usr/coreutils/src/bin/tr.rs
  - usr/coreutils/src/bin/true.rs
  - usr/coreutils/src/bin/uname.rs
  - usr/coreutils/src/bin/uniq.rs
  - usr/coreutils/src/bin/wc.rs
  - usr/coreutils/src/bin/which.rs
  - usr/coreutils/src/bin/whoami.rs
  - usr/coreutils/src/bin/yes.rs
audit: none
guarded-by: []
validated-by: [prose, gate-smp, gate-interactive]
locks: []
hazards: []
abis: []
design: []
created: 2026-08-04
updated: 2026-12-31
---
## Purpose

Thirty-six of the fifty-two coreutils binaries: the text filters, the file
operations, and the small identity and time queries. Everything whose
output another program is expected to read.

They are grouped here by a property that is measured rather than
asserted — **none of them links the colour modules.** That is what keeps
`tool | tool` byte-clean, and it is the strongest form the crate's colour
rule could take.

## Contract

Each is a standalone binary with its own entry point and allocator,
compiled from one file. It parses its own arguments, does one job, and
exits with a status: zero on success, one on a runtime failure, two on a
usage error. A reader that goes away is not a failure: once a write finds the
reader gone (EPIPE), a filter stops reading, writes nothing to stderr and exits
with the status it had, so `yes | cut -c1 | head -1` ends and `cat big | head
-1` stays clean under ut's pipefail. Any other failed write is reported on
stderr as a write error (`cat`, `head` and `tail` add its cause) and exits one,
and the tool stops there, since nothing more reaches stdout. A banner is
written the way the payload is, so it fails the same way, and so does a
`--help` text. **Lost output is no success, in every tool of the crate**: the
one-shot tools (`echo`, `date`, `id` and their like) and the producers (`seq`,
`yes`) say it as the filters do. The status is two for `cmp` and 125 for
`env`, whose ones mean something else. Two kinds of tool go on when their
stdout has failed, because printing is not their work. `tee` goes on copying its
input to its files, as POSIX has it, and stops early only when every file has failed too.
`cp`, `mv`, `rm` and `mkdir` under `-v` finish what they were asked to do and
then say, once, that the telling was lost.

**A close counts as a write.** The kernel gathers what is written to the
system's own mount and sends it at the file's last close, so a full disk may
refuse a short output only there (ARCH 21.11). Every tool closes its stdout at
its end and asks (`OutSink::finish`, or `usage::close_stdout` where the tool
writes for itself), and `tee` asks for each of its files too. Only the last
descriptor hears the answer. ut lets go of a redirect's file as soon as the
command has started, and says itself what a close of its own reports.
`coreutil-smoke` is its own witness: it serves two files over a mount that
gathers writes (`late.rs`), and the one refuses at the close what it took.

`echo` hands its whole line to one write, newline included, so `echo a b >
ctl` is one command to a control file and not three. The parsers behind the
system's control files take a line with its newline.

There is no shared argument parser — each tool reimplements its own flag
loop against the runtime's argument iterator, which is why the flag
*conventions* are consistent while the parsing code is not shared.

## Mechanism

**The byte-clean property is structural, not checked.** The library's
colour modules must be named to be used; a binary that never writes
`coreutils::palette` cannot emit an escape byte. Verified across the set:
zero of these thirty-six reference the colour or palette modules, and all
sixteen of the others do. The partition is exact.

That is the same "authority by absence" move the runtime libraries use for
capabilities, applied to output cleanliness — and it is stronger than a
gate, because a gate can be forgotten at one call site while a missing
import fails to compile.

**Transform flags do not break it.** `cat` copies bytes on the plain path,
and for `-n`, `-b`, `-s`, `-E`, `-T`, `-v`, `-A` passes each read through
`coreutils::stream::CatLines`, which transforms it as it arrives and holds no
line, so a line with no end (`cat -v disk.img`) goes through in bounded memory.
Both are plain text: the second is a *user-requested* transform, not
decoration, so it stays pipe-safe. The line counter and the blank-squeeze
state run continuously across every operand rather than resetting per file,
which is the behaviour that makes `cat -n a b` number the concatenation
instead of each file.

**`mv -n` asks before the move whether the name is taken**, without following a link: one that leads nowhere is
there too. Only "no such name" is a free name; what cannot be looked at is an error, and nothing moves. A taken
name is passed over without a word and with status 0, but a source that is not there is an error first.

**Move is a rename within one device, a copy across two** (votes M15, M19-M21). It
uses the runtime's rename, which maps onto the filesystem's atomic replace. When the
kernel answers EXDEV (two Devs, or two 9P sessions: the guest's /tmp and /mnt/mac),
`mv` examines both ends by descriptor (`T_OPATH | T_ONOFOLLOW` in each parent) and
refuses what a rename would refuse: the same file (identity: Dev instance and qid
path), a directory over a file or the reverse, a non-empty directory. It copies the
source's tree through the shared engine ([[sub-coreutils-lib]]), walking it by
descriptor as `rm -r` does (round 4, F2), into a name created
new beside the destination (".mv-<pid>-<n>"), times and mode kept and every file
synced; checks from the destination directory's handle that the name still holds that
copy (round 3, F3), and renames it over the destination, which within its device is
atomic: the destination is never removed first, so a copy that fails leaves it as it
was. It syncs the destination's directory through a reading open (vote M22), checks
that the source it opened is still the file it examined, and only then removes the
source by descriptor, removing only the entries it copied, each file only at the
version it copied, and naming and leaving anything that appeared or changed meanwhile
(round 3, F1). A failure removes only the temporary name, and only while it is
still the tree the copy created. A symbolic link and a special file are refused.

**`rm` examines every operand and entry without following a link**, so a link is
removed itself and needs no `-r`, and `rm -r` walks by descriptor (`rmtree`): each
directory is opened from its parent's handle, so a link swapped into the tree cannot
steer it out, and never empties the directory a link in the tree names; it says each
entry it cannot remove and goes on with the rest (M15 round 3). Until
2026-11-14 it stat-followed and walked by path: a tree holding a link to a directory
had that directory emptied, then failed on the link.

**Copy is open, create-truncate, copy.** Recursion skips the two dot
entries the directory reader yields — a real hazard handled, since a
recursive copy that followed the parent entry would walk upward.

**`mkdir -p` treats an uncreatable-but-existing ancestor as success.**
Walking the chain from `/`, `-p` tries to create every ancestor; one that
already exists inside a directory the user cannot write answers
permission-denied, not exists — the kernel checks the parent's write bit
before it discovers the child is already there. So the benign case is not
"the create returned EEXIST" but "the component is a directory afterwards",
re-checked after the failed create, which also absorbs a concurrent creator.
Without it, `-p` from `/tmp` or from a home died on its first existing
ancestor.

**Sort holds everything in memory; the rest stream.** Whole-line lexical by
default, with field and character keys, per-key modifiers, and a whole-line
last resort so the order is total. Sort cannot answer before its last line, so
it reads its whole input: whatever fits, since the heap grows until memory runs
out (B-1c); past that it ends at a fault, exit status 1, which is its error
status. `cmp`, `wc`, `cut`, `uniq` and `tail` read through `coreutils::stream`
([[sub-coreutils-lib]]) instead: `cmp` two buffers at their own pace, `cut` a
line at a time, `uniq` two (the line and its run's first), `wc` a buffer at a
time with the word state carried across reads, `tail` a window of its answer, or for
`+N` nothing: it skips to line or byte N and copies the rest as it reads, as
POSIX has it (`+0` is `+1`, as in GNU's). `uniq` prints a run's line as the run
begins, as GNU's plain `uniq` does, unless `-c`, `-d` or `-u` must see the
run's end. `cut`
hands on each selected field as `coreutils::select` finds it, never a list of
the line's fields, which could outgrow the line many times over. Until
B-1c they slurped into the fixed heap. Streaming is what keeps `cmp`'s exit 1 a
verdict, since a fault kill also exits 1; and an empty input now has no lines,
so `cut` and `uniq` of nothing print nothing. A line longer than 64 MiB
(`LINE_MAX`) is refused: `cut`, `uniq` and `tail -n N` report "a line longer
than 64 MiB" and exit one (`tail -c` and `tail +N` hold no line). An input
with no end is read for as long as it lasts, in bounded memory: `wc`, `cmp`
and `tail -c` of `/dev/zero` run until interrupted, as GNU's do, where the
slurp stopped at its 2 MiB cap with an error; `tail -n 0`
reads nothing at all, as GNU's does. `head` and `tail` read standard input for
an operand of `-`, and name it `standard input` in a banner. `--` ends their
options, so an operand after it may begin with a dash; `tail -n -N` is
`tail -n N`, POSIX's explicit sign for counting from the end; and a count too
large to hold is refused with `invalid count` and exit one, in every form
either takes.

**`touch` and `cp -p` set file times** (2026-10-22). `touch` with no time
operand sets both times to the file server's clock, the one form write
permission allows; one time alone (`-a` or `-m`) or a given time (`-r`, `-t`,
`-d`) needs the owner, as POSIX has it ([[dec-2026-10-22-wstat-times]]). It opens each FILE for writing with
create (asking 0666, POSIX touch's mode, under the umask) and no truncate
and sets the times on that handle; a FILE that will not
open so (a directory, a read-only file its owner touches) gets them through the
path, and only if that fails too does the open's error stand. `-t` and `-d` are
read by `coreutils::stamp`, in UTC. `cp -p` sets, on the destination it just
wrote, the source's times, then its owner and group (each separately, and a
refusal is silent, which POSIX allows), then its mode; a directory gets them
after its entries, which moved its mtime and which a read-only mode would have
refused. `-a` is `-R -p -P`.

**`cp` knows a file by identity, not by name** (2026-10-22). It compares the Dev
instance and qid path from a stat that follows links, as its opens do: a
destination that IS its source, anywhere in a tree, is refused before the
truncating open could empty it; a directory met again below itself is a symlink
cycle and is not descended; and the destination tree met inside the source is
not copied into itself. The lexical check it used before predated symlinks: a
link made `cp a b` with `b -> a` truncate `a` and copy nothing, exit zero. The
lexical into-itself refusal stays, so the plain case is refused before anything
is created. A created file takes the source's mode under the umask (it took
0644), and a failed entry no longer stops its siblings.

**`env` changes its own environment and execs the command in place.** The
environment is the per-Proc `/env` device: a variable is the file `/env/NAME`, a
spawned child receives a copy, and the copy survives exec. So `env -i` removes
every entry of its own `/env`, each `NAME=VALUE` writes `/env/NAME`, and the
command replaces `env`'s image through `SYS_EXECVE`, whose projection of `/env`
into the new image's envp is what a Pouch program's `getenv` reads. The command
keeps `env`'s pid and descriptors, its status is `env`'s, and the caller's
environment is untouched. A bare name is searched on `$PATH` after the
assignments, on `/bin` when there is none. With no command, `env` prints its own
`/proc/<pid>/environ`, the kernel's `NAME=VALUE` rendering of `/env`, one variable
to a line, so it lists what a command it started would receive. The operand
grammar (`-i` and `-`, `--`, assignments until the first operand without `=`)
is `coreutils::envcmd`, host-tested ([[sub-coreutils-lib]]). A redirect into
`/env/NAME` from `ut` does the opposite of what `env` does: `ut` opens the file,
and an open `/env` file acts on the environment that opened it, so the value
lands in the shell's own environment.

**Path cleaning and input streaming are the shared behaviour.** `realpath` no
longer carries its own lexical normaliser; the collapse of `.`, `..` and `//`
lives in `coreutils::path::normalize`, so a filter and the colour-linking
presenters (`ls`, `ps`, `stat`) that emit a cleaned-absolute reference clean it
the same way. The input loops in `coreutils::stream` are the other piece:
`grep`, a presenter, reads through the same `lines` as `cut` and `uniq`. They
are the only *logic* — as against the shared `--help` and usage-error plumbing
— that crosses the partition: a path is a path on both sides, and neither
module can emit a colour byte.

**The odd one out is aurora-push**, which is a filter in the linkage sense
— no colour modules — but writes terminal escapes as its *entire purpose*:
it emits the renderer's private settings sequence on stdout, which the
compositor drains out of the console byte stream. It is grouped here
because it links nothing from the palette, and because its escapes are a
protocol to a specific consumer rather than decoration of a payload. Each
push is preceded by a reset verb so the result is deterministic — system
defaults plus this user's overrides — and a stale push from a prior
session cannot survive the next login.

## Data structures

Almost none. Each tool holds a small flags struct and whatever buffer its
job needs. Sort holds the full line vector; the rest stream -- through
`coreutils::stream` where the input is unbounded, holding a line, two buffers,
or `tail`'s window (nothing, for `tail +N`).

## Concurrency

None. Every one is single-threaded and short-lived.

## Invariants enforced

None. These are the least privileged programs in the tree: they hold no
capability, own no device, mediate nothing, and act only on descriptors
and paths their namespace already grants. A defect corrupts the invoking
user's own files at the invoking user's own authority — which is the
correct blast radius for `rm`.

The filesystem permission checks that bound them are the kernel's, applied
at every walk and open. `chmod`, `touch` and `cp -p` are the ones that *change*
metadata, and their authority is the kernel's identity check, not anything in
this file.

## Error paths

Diagnostics go to stderr with the tool's name as prefix; usage errors exit
two with a "try --help" hint, per the shared plumbing. Runtime failures
exit one. A name in a diagnostic, and one that `wc`, `head`, `tail`, `cmp` or a `-v` writes
beside its data on a terminal, is said without its control characters
([[sub-coreutils-lib]]). A tool whose whole answer is a name (`pwd`, `which`, `realpath`,
`basename`, `dirname`) writes its bytes as they are, as `cat` does with a file's: what it prints
is for another program to take.

A per-operand failure does not abort the run where continuing is right — a
`cat` of three files reports the unreadable one and still emits the other
two — which matches the convention users have.

A streaming filter has printed what it read before a read error: `cut` passes
each line on as it arrives and `uniq` each run's line as the run begins (under
`-c`, `-d` or `-u`, once the next begins), so an error part-way through leaves
what came before it on stdout (a `uniq` waiting on a run's end drops the run
still open, as GNU's does), then the diagnostic and status one. `cat`,
`head` and `tail` tell a failed read from a failed write: the first names the
input and goes on to the next operand, the second is a write error with its
cause and ends the run. `cmp` opens both
files before it reads either, and a difference or a shorter file found before a
read error decides its status, where the slurp read both whole first and a read
error anywhere gave two.

## Performance

Streaming where it can be, which is most of them. Sort is the exception by
design.

## Prosecution

- **The colour partition must stay exact.** A filter that grows a coloured
  header has become a presenter and belongs with them; adding the import
  is the moment to move it, because after that nothing structural prevents
  it from colouring a payload.
- **Recursive walks must keep skipping the two dot entries.** The
  directory reader yields them, and a copy or remove that followed the
  parent entry would leave the subtree.
- **A gone reader must stay silent and status-neutral, and must stop the
  reading.** A filter that reports EPIPE fails an innocent pipeline under
  pipefail, and one that keeps reading after its stdout failed never ends on an
  endless producer. `coreutil-smoke`'s reader-leaves checks pin both halves for
  `grep`, `cut`, `cat`, `tee`, `uniq` and `tail -n +1`, and a reader gone
  before the first write pins `tail`'s banner.
- **Every write goes through the failure path, framing included.** A banner
  written through the swallowing `print!` let `tail` go on to read an endless
  next input with no reader, and let a failed banner exit zero; the smoke
  points `head` and `tail` at `/dev/full` to hold both, and a table of the
  one-shot tools and producers beside them. A host test
  (`no_tool_prints_past_the_sink`, in [[sub-coreutils-lib]]'s `counting`)
  reads the crate's sources and refuses the calls that drop a failed write.
- **Within one device a move must stay a rename.** The copy fallback is taken only
  on EXDEV, where no rename was possible; taken for any other error, it would turn a
  refusal into a silent, non-atomic move.
- **A move's removals must ask identity, never a name alone.** `mv` removes the
  source only after the handle it copied from shows it is still the file examined,
  and then only the entries it copied; its cleanup removes only the temporary name it
  created, checked by identity.

## Seams

A move across devices is not atomic, as POSIX allows: the destination changes in
one rename, but a failure between the rename and the source's removal leaves both,
and says so. Two 9P sessions to one server (a share reached through a second mount
of /srv/mac) are two devices whose files mv cannot tell apart, so a copy onto an
alias through them can still truncate it, as GNU cp does over two NFS mounts. A link
in the tree refuses the move until a native call creates links (vote M18).

There is no regular-expression engine, so the pattern tools take literal
substrings; `grep` says so in its own usage text.

The entry-kind vocabulary has no symlink case, so tools that classify
report a symlink as a plain file even where the mode string shows `l`.

## Caveats

- **`which` answers from a mirror, and its own header says drift is a bug.**
  The shell resolves a bare command against its own list (`PROG_DIRS`,
  [[sub-utopia-eval]]); `which` reads the environment variable that login seeds
  with the same directories. A host test of libhalcyon's compares the seed of
  login and of joey and the help of `which` with that list
  (`a_sessions_path_is_the_shells_search`). Before it the lists drifted twice. The `/viv/bin` instance — `git` ran while
  `which git` failed because the shell list carried `/viv/bin` and the login
  seed did not — was closed at X-2 (W1-b) by seeding both surfaces, and
  `/clade/bin` was added to both at once. The shell's list also carried the
  namespace root `/`, for the flat pre-pivot initrd root where the boot-test
  shell ran, so a binary there *ran* when typed and reported *not found* when
  asked about. B-1d closed that one: the initrd keeps its programs in `bin/`,
  which is `/bin` on both sides of the pivot, and `/` left the shell's list
  ([[dec-2026-09-25-initrd-bin-directory]]).

- **The binaries have no host tests.** They are binary crates that link
  the runtime unconditionally, so `cargo test` cannot build them — the same
  wall [[sub-aurora]] hits, for the same reason. What is pinned: the input
  loops they share (`stream`, host-tested at every read boundary in
  [[sub-coreutils-lib]], `uniq`'s grouping among them), and `coreutil-smoke`,
  which joey runs every boot to feed most filters a fixed input and assert the
  exact output and status — including a line longer than the pipe and the read
  buffer, an empty input, `tail`'s window over 5000 lines and its signed
  counts, `--` in `head` and `tail`, a count too large for `head`, a line past
  `LINE_MAX` refused, `cat`'s transforms, and a reader that leaves: `yes` or
  `seq` feeding a filter whose output is dropped after two pipes' worth, which
  must then stop within 20 seconds, silent and with status zero, and the
  producer with it. A reader gone before the first write and a stdout on
  `/dev/full` pin the banners, and `/dev/full` the tools that say one thing
  (each on a pipe first). `ut-errors` has three network tools and the four `-v`
  on `/dev/full`, `net-reset` has `nc` there and with a reader that leaves. Every check feeds its tool's input as the pipe
  takes it, reads its stdout and stderr as they come and kills a tool still
  running at the check's bound, so no tool can hold the boot; two checks hold
  the capture itself to that, with more than a pipe holds through `cat` and a
  `yes` cut off one second after its first output. What is not: most flag
  combinations, most error
  paths, and every boundary the smoke does not name.

  That is worth holding next to what these programs do. `rm`, `mv`, `cp`
  and `chmod` mutate the filesystem irrecoverably, and their argument
  parsing — which operand is the destination, whether a trailing name is
  an existing directory — is exactly the logic a test would pin. Only some of
  it is pinned: `ls-mac-folders` legs 8-10 run `mv` across devices (from the
  app's record: its syncs, the source removed only after them, and the walks
  that show its copy and `rm -r` going by descriptor), `rm -r` over links, and the
  refusals (the same file through two shares, a service, a failed copy over an
  existing file) in a real guest, and `ls-3b` runs `mv` and `cp` within one
  device.

- **`env` runs only a program the kernel loads.** The kernel execs a static
  ELF and nothing else; `ut` reads a script's `#!` line itself, but `env` does
  not, so `env NAME=VALUE script` exits 126. A variable whose value holds a NUL,
  or whose name holds `=`, stays in `/env` but is left out of the printed list,
  as the kernel leaves it out of every envp. `coreutil-smoke` runs before the
  pivot in the initrd's `bin/`, and a leg pins that a bare `env` reaches the
  utility; while the initrd was flat, the same name met the `/env` device and
  the utility could not be reached before the pivot
  ([[dec-2026-09-25-initrd-bin-directory]]).
  Two legs pin `Command::env` end to end (2026-10-28,
  [[dec-2026-10-28-spawn-env]]): `ls --beacon=always /bin/version` writes a
  rich Beacon frame only when `BEACON=rich` reaches it. Before the run's own
  `BEACON` is written, the frame is absent with no tail, present with
  `env("BEACON", "rich")`, and the smoke's own `BEACON` is still unset after.
  After it is written, the frame is present when inherited and under
  `env_remove` of another name (so a removal that emptied the environment
  fails), and absent under `env_remove("BEACON")` and under `env_clear()`.

- **`cp -P` and `-a` refuse a symlink source.** Copying a link as a link needs
  a call that creates one, and native code has only the Loom op; until an
  `fs::symlink` exists, the copy says so and exits one rather than copying the
  target behind the user's back. A directory `cp` creates without `-p` gets
  0755 under the umask, not the source's mode as POSIX has it. Both are
  enqueued (OPEN-BUGS 2026-10-22 09:47Z).

- **Times read back are whole seconds.** `t_stat` carries no nanoseconds, so
  `touch -r` and `cp -p` copy the seconds a stat shows, and a server's
  sub-second part is lost.
  Two legs pin `Command::env` end to end (2026-10-28,
  [[dec-2026-10-28-spawn-env]]): `ls --beacon=always /bin/version` writes a
  rich Beacon frame only when `BEACON=rich` reaches it. Before the run's own
  `BEACON` is written, the frame is absent with no tail, present with
  `env("BEACON", "rich")`, and the smoke's own `BEACON` is still unset after.
  After it is written, the frame is present when inherited and under
  `env_remove` of another name (so a removal that emptied the environment
  fails), and absent under `env_remove("BEACON")` and under `env_clear()`. The environment tail also
  makes `env`'s `NAME=VALUE COMMAND` form expressible, which the utility still
  refuses (the enqueued item above).

- **Thirty-six separate flag loops.** Consistency across them is
  maintained by hand. The `--help` and usage-error behaviour *is* shared,
  so the part a user notices first is uniform; everything below it is
  reimplemented per tool.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)
