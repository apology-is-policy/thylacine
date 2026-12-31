---
id: sub-coreutils-lib
type: sub
title: "coreutils' shared library -- the bins' side of the Beacon gate, after the cells language left"
parent: moc-userspace-tools
code:
  - usr/coreutils/src/lib.rs
  - usr/coreutils/src/envcmd.rs
  - usr/coreutils/src/path.rs
  - usr/coreutils/src/size.rs
  - usr/coreutils/src/stamp.rs
  - usr/coreutils/src/stream.rs
  - usr/coreutils/src/find.rs
  - usr/coreutils/src/nsmount.rs
  - usr/coreutils/src/select.rs
  - usr/coreutils/src/counting.rs
  - usr/coreutils/src/beacon_gate.rs
  - usr/coreutils/src/meta.rs
  - usr/coreutils/src/ui.rs
  - usr/coreutils/src/usage.rs
  - usr/coreutils/src/netpump.rs
  - usr/coreutils/src/copy.rs
  - usr/coreutils/src/rmtree.rs
  - usr/coreutils/Cargo.toml
audit: none
guarded-by: []
validated-by: [prose]
locks: []
hazards: []
abis: []
design: []
created: 2026-08-04
updated: 2026-12-31
---
## Purpose

The modules the 51 coreutils binaries share, as they stand after the colour
language moved out. Until 2026-09-01 this crate owned the Bonfire visual
language -- the palette, the `col(code, on)` gate, the box furniture -- and
its whole reason for existing was to carry one rule across 51 programs.
That language is now [[sub-beacon]]'s cells tier, relocated verbatim; this
crate re-exports it (`pub use beacon::{boxd, color, palette}`, so every bin's
`crate::boxd` call site is unchanged) and applies it.

What remains here is the bins' side of the Beacon system plus the utilities
that were never presentation: lexical path canonicalization, human-readable
sizes, the loops the filters stream their input through, the per-bin Beacon
emission gate, metadata presentation, the card renderer, `--help` plumbing,
and the `/net` byte pumps.

The old discipline did not leave with the code -- it moved up a layer. Colour
belongs on presentation and diagnostics, never on a payload another program
reads; that rule is now enforced structurally in [[sub-beacon]] and applied
here at one chokepoint, `beacon_gate`.

## Contract

Eight modules are pure and ungated -- `envcmd`, `path`, `size`, `stamp`,
`stream`, `find`, `select` and `nsmount` -- with no syscall and no runtime
dependency, so they compile and test on the host; a ninth, `counting`, exists
only in the host tests. Five are
backend-gated behind a Cargo feature because they touch the runtime:
`beacon_gate`, `meta`, `ui`, `usage`, `netpump`.

The cells trio (`boxd`/`color`/`palette`) is re-exported, not defined: it
lives, and is tested, in [[sub-beacon]]. A reader chasing the colour gate's
single-formatting-path shape or the box-width-on-plain-text rule finds them
there now; this crate only consumes them.

## Mechanism

**`envcmd` reads `env`'s operands** (2026-10-22), POSIX's grammar: `-i` (and
its obsolescent spelling `-`) and `--` first; then every operand holding `=`
assigns the name before its first `=`, which must be non-empty and free of `/`
because it names a file under `/env`; the first operand without `=` is the
command, and `--help` there or after it is the command's. Seven host tests;
each of six mutants of the grammar turns one of them red.

**`stamp` reads `touch`'s time operands** (2026-10-22): POSIX `-t
CCYYMMDDhhmm[.SS]`, the century or the whole year optional, and `-d
YYYY-MM-DDThh:mm:SS[.frac][Z]`, to seconds and
nanoseconds since the epoch. There is no timezone database, so POSIX's local
time is UTC, the zone `date` prints. A two-digit year pivots at 69, a missing
one is the current year (the caller passes it), a seconds field of 60 names the
second after :59, and a fraction past nanoseconds is truncated, never rounded
into the next second. A time before the epoch or past signed 64-bit seconds is
refused, since the kernel's `tv_sec` is signed and the 9P wire's is unsigned.
`days_from_civil` and `date_of` are Hinnant's algorithms, each the other's check over
eight hundred years of days; the host tests check them against dates computed independently.
`http_date` writes a time as HTTP has it (RFC 9110's fixed form), for `httpd`.

**`beacon_gate` is the crate's new centre** (BEACON.md 12.4). One call --
`resolve(flag)` -- composes the three inputs the emission gate needs: the
renderer's advertised tier (the `BEACON` environment value ut exports), the
Dev class of stdout (`SYS_FD_DEVCLASS`, so frames go only onto the interactive
console under Auto), and the tool's `--beacon=WHEN` flag. It is the
libthyla-rs-touching half that [[sub-beacon]] deliberately left to the caller,
so the pure crate stays host-testable. Two disciplines ride it: at the Rich
tier the emitting bin forces its colour gate off (the renderer's stylesheet
owns typography inside Beacon-structured output), and an `obj type=path` ref
is canonicalized through `path` -- a ref that cannot be canonicalized emits no
frame at all, plain text only.

**`path` is lexical only** (realpath's `-m -s` semantics): collapse `.`,
`..`, and repeated `/`, no symlink resolution and no existence requirement.
It is shared by `realpath` and by the Beacon emitters, because BEACON.md
12.2's obj rule requires an `obj type=path` ref to be the cleaned *absolute*
form -- a relative or dirty ref is a wrong ref.

**`size` is integer-only**, because there is no float in this environment:
one decimal below ten of a unit, none at or above, with the rounding carry
handled explicitly so 9.96 K becomes 10 K rather than 9.10 K.

**`stream` is how a filter reads an input of any length.** `lines` hands each
line to a closure and holds only that line (the start of one a read cut short
is carried in a single buffer); `runs` builds on it for `uniq`, handing over
each run of equal adjacent lines as its first line and a count once the run
ends, and `firsts` hands over each run's first line as the run begins, for a
`uniq` that needs no count; `compare` walks two inputs a buffer each, at their
own pace; `Tail` keeps a window of the last lines or bytes, drained only once
it holds twice what it keeps, and `Skip` passes on what follows the first N - 1
lines or bytes, holding nothing (`tail +N`). Each takes its reads as a closure
or its input a piece at a time, so all are pure and host-tested against reads
cut at every boundary, checked against the answer the whole-input code gave. The
module exists because slurping stopped being bounded: since B-1c the heap grows
until memory runs out, and a program that outgrows it ends at a fault, exit
status 1 (docs/ERRORS.md) -- which is `cmp`'s "differ" and `grep`'s "no
match". A streamed filter holds a line, and a line is bounded too: past
`LINE_MAX`, 64 MiB (POSIX lets a text utility refuse a line longer than its
LINE_MAX), `lines`, `runs`, `firsts` and a line-counting `Tail` stop with
`Error::TooLong` instead of
growing toward that fault, so `grep x /dev/zero` exits 2 and never reads as "no
match". The carried line grows by a fallible reservation that never passes the
bound, and a buffer that held a long line is given back once it holds more than
twice what the next line needs. A closure returns false to stop the reading,
which is how a filter stops once its reader has gone. Two behaviours changed
with streaming, both toward GNU: an empty input has no lines (the whole-buffer
split read one, so `grep -v x`, `cut` and `uniq` of nothing printed a blank
line), and `grep -l` stops reading at its first match.

**A bound on a line is not a bound on what is built from it.** `LINE_MAX` bounds
the bytes held, but a list derived from them can be many times larger: a match
or a field is two words, sixteen bytes, and a line holds as many of either as it
has bytes, so one line at the bound could ask for a gigabyte of positions
(`grep -o`, any coloured `grep` line, `cut -f`). So nothing here collects. `find::each_match` hands `grep`
each match of its literal (ignoring ASCII case, or bounded to whole words, on
request) as it is found; `select::fields` and `select::bytes` hand `cut` each
selected field or run of bytes; and `stream::CatLines` applies `cat`'s line
transforms -- numbering, squeezing blank runs, showing line ends, tabs and
nonprinting bytes -- a read at a time with no line held at all. What it carries
across reads is a line number, whether the last line was blank and whether a
line is open, and it carries them across operands too, so `cat -n a b` numbers
the concatenation. Each is host-tested against the answer the collecting code
gave, and the cost is measured, not argued: `counting` is a test-only global
allocator that counts what each thread asks for, and a mebibyte line of matches
or of delimiters is searched and cut with no allocation at all.

**`meta` classifies an entry by what failed.** A directory that `readdir`
reports but `fstat` cannot cross is a *graft* -- a live kernel namespace
mount. The failure is the signal, which turns what would be an unexplained
error row into a first-class kind with its own colour and realm column.

**Since LR-1 (2026-09-28) the mount list outranks that inference** (the
operator's `la` vote, HAUL-DESIGN 4.8). `nsmount` parses the kernel's
`/proc/<pid>/ns` text: `parse_line` gives each line's point and source,
unescaped (`unescape`: a backslash and three octal digits below `\200` is that
character -- the kernel writes `\040 \011 \012 \134` for space, tab, newline
and backslash, operator vote 97 -- and anything else stays as written; a name
with no backslash is borrowed), and its suffixes (` noexec`, ` pheno-linux`, ` covered`, ` itself` for the copy of a covered
directory, which somebody mounted, ` remote`, and any unknown
one as written), and `MountRealms::from_text` keeps each mount point's name
and whether ANY of its member lines is remote, skipping covered entries,
which nobody mounted. `entry_realm` / `source_realm` give the REALM `ns`
shows for a line (moved from `bin/ns.rs` so a test can fail on them): `remote`
for a marked line, else by the source's device character, with `#|` -- the
pipe a 9P session came over, now that the kernel names a session root by its
transport file -- reading `9p` like `#9`, and a namespace name `fs`.
`meta::mount_realms` reads the caller's own list once per run, and `meta::realm_of` asks it first, by the entry's cleaned absolute
path: `remote` or `mount`. Only for a name the table does not hold does the
kind's own realm (`fs`, `dev`, `graft`) apply. Two degradations are
deliberate:
- a list with no `binds:` line was cut by the kernel's buffer, so
  `truncated()` is true, and `meta::MOUNT_LIST_CUT` ("mount list
  incomplete") is what the tools say instead of letting a cut mount read as
  plain (`warn_mount_list_cut` prints it once per run on stderr);
- an unreadable list (no `/proc` in the namespace, or no pid) yields an empty
  table, which is not reported as cut, and every entry falls back to the
  inference, as before LR-1.

The kernel writes space, tab, newline and backslash in a name as octal escapes
(vote 97), so a name with whitespace parses whole and lends its realm. The
callers decode the listing with `from_utf8_lossy` and split it on `\n`, so a
name that is not UTF-8 spoils only its own line and a name ending in `\r` keeps
it. The host tests cover every suffix, the covered skip, the cleaned-name
compare, a broken list, the cut list, the four escapes and what is not one,
and an escaped name's realm; sabotaging the covered skip and the cut detection
each turned them red.

**`netpump` serves both directions of a connection from one thread**, so it must
never wait for one of them alone: a peer that writes before it reads would wait
for this end, and this end for the peer. It writes with `try_write` once POLLOUT
says there is room, and keeps one chunk in flight per direction. A program that
only sends just writes: a write to a full connection waits (B-3k), so
`send_all` is gone.

**`udp_pump` reads what one datagram carries** (`DATAGRAM`, 1,472 bytes): netd refuses a
longer one, and the pump of `nc -u` sent 8 KiB at a time and dropped the refusal, so nothing
left and it ended with 0. A refused datagram ends it with 1. One netd has no room for is held
until POLLOUT (`try_send`), and what comes in is printed meanwhile: a plain write would wait,
and the pump with it.

**A refused write ends its own direction alone.** A connection that sends no
more may still hold what the other side sent before it hung up, so
`stdio_pump` drops the chunk, stops reading its stdin and goes on to the end of
the answer, and `splice` does the same for the one leg (`Leg::fail`), whose
FIN is then not owed. Both say `connection write failed` and return 1 at the
end. `tools/interactive/net-reset.exp` drives `nc` and `tcpproxy` against a host
peer that answers, reads nothing and resets: every byte of its answer has to
come out.

**In a splice the failed leg goes on reading its source, and drops what it reads.**
The source is alive. A server with blocking calls that nobody reads stands in its
send and does not come back to read, so the other leg would wait for ever to hand
it the rest of a request, and `tcpproxy`, which serves one connection at a time,
would serve nobody again. The leg counts as done from the refusal on, so the
splice ends with the other one and waits for no end of what it only empties. The
scenario's third leg has it the other way round: a client that sends and never
reads, and a server that resets with its answer half delivered. The client has to
come to its end, and the proxy to the next one. `stdio_pump` has one
connection, so nobody stands behind it.

**Once one side is gone, the other has 30 seconds to take something** (`STALL`).
What the splice still holds came before the refusal, and a side that never reads
again would keep it, and every later client of the proxy, for good. Each byte
taken starts the time anew, so a slow reader gets all of it. netd gives a closed
connection as long. While both sides are there nothing is given up: a quiet
connection may stay. The scenario's fourth leg is a client that never ends.

**`copy` is the engine `cp` and `mv` share** (vote M15 moved it out of `cp`, verbatim but for the tool's name
in each diagnostic). A file copy opens the source, creates the destination truncated with the source's mode under
the umask, streams, and closes the destination checked (`File::close`): a write the server had not taken fails
the copy there. Identity is (dev, qid path) -- for `cp` from a stat that follows links, for `mv` (`no_deref`) from
one that does not: a destination that is its source is refused before the truncating open could empty it, and under
`cp -n` one that is there is left and one that cannot be looked at is an error (it may be there); a
directory met again below itself (a symlink cycle) or the destination tree met inside the source is not descended.
For `mv` and `cp -P` the source is walked by descriptor, as `rmtree` walks: the top is examined through a navigation handle
that does not follow its last name (`File::open_link`), each entry below through one opened from its listed
directory's handle (`open_at(name, T_OPATH | T_ONOFOLLOW)`), a directory is listed from a reading open of it found
again where it was examined (by name from its directory's handle, or the top by path, without following a link)
and checked to be the directory examined, and a file is opened from its directory's handle without following a
link and checked to be the entry examined. A reading open of "." through the directory's own handle would ask
search permission of the directory, where listing it asks only read: an empty 0600 directory is its owner's to
copy (`ls-3b` leg p). Each such open runs before its identity is checked, so a link swapped in above the top
operand is opened (a /srv entry connected to) and then refused, as a top-level file's is. So a link put in place of a file, or of a directory already listed, is refused, not followed: a
path walked again from the top would follow a link swapped in for any directory on it (M15 round 3, F4; round 4,
F2). `cp` without `-P` follows links, and walks by path. Kept attributes (`cp -p`, every `mv` across devices):
times, then owner and group (a refusal left without a word, as GNU leaves it for an unprivileged caller), then the
mode; a directory is created owner-only (0700) and gets its mode after its entries. A directory the copy creates
is examined through the handle its creation returned (`fs::create_dir_open`): its identity is the one compared
with the source's, the destination root the walk will not descend into, and the top `dst_top` records (round 4,
F3). `attrs_soft` (mv) says a
permission-class refusal of an attribute and goes on; any other failure -- a set_times that flushed a write the
server refused -- fails the copy. `refuse_special` (mv) asks the OPEN source what it is, because an unconnected
`/srv` entry stats as a regular file and only its connection reports a socket; a device's or a service's stream is
not content. A symlink source is refused when links are not followed: no native call creates one (vote M18 queues
it). For `mv` (votes M19, M20): `excl` creates every name new (`create_new`), so the copy can never write into a
file it did not make; `sync` syncs each copied file before closing it, and each directory after its entries;
`attrs_only_whole` applies a directory's attributes only once its whole subtree copied, so a failed copy's
directories stay the owner's 0700 and can be removed (round 2 F11). `copy_tracked` records what it copied
(`Done.copied`: each file's identity with the qid version its open saw, `ver_of`; a directory's identity alone, so
one new entry in it does not keep every file it holds), the source's identity at its open (`src_top`), and the top
it created (`dst_top`).

**`rmtree` removes a tree by descriptor** (vote M21), for `rm -r` and `mv`'s removal. Each entry is opened
relative to its directory's handle with `T_OPATH | T_ONOFOLLOW`, its kind and identity read from that handle, a
directory's names read whole before any goes, from a reading open of it by name from its parent that must still
be the directory examined, and each child unlinked relative to its handle. Not from "." through its own handle:
that asks search permission of the directory, where listing asks only read, and an empty 0600 directory is its
owner's to remove (POSIX; `ls-3b` leg p). One it may not read (0300) is removed first, as Plan 9's rm
removes, and the refusal is said only if that removal fails. A
link swapped into the tree mid-walk cannot steer the walk out of it, as a path walked again from the top could;
the unlink still names the entry (there is no unlink by identity), so an entry replaced between its check and its
unlink is the one removed, and a directory so only if empty. `Rm.only` (mv) removes only what it copied, a file
only at the version copied -- Stratum gives a removed file's inode number to the next file created, and (qid path,
qid version) is unique across time where the path alone is not (M15 round 3, F1) -- and names and leaves anything
else ("changed or appeared after the copy; left in place") with each directory above it; `expect` refuses a top that
is no longer the file it was. Each failure is said, naming the entry, and the walk goes on, for `rm` as for `mv`, as
POSIX, Plan 9's rm and GNU's do (round 3; `rm` stopped at the first before).

**`netpump::lost` is what a pump says of its stdout.** A reader that went away
ends the pump with the status it had and no word, unless the peer is still owed
input; any other refusal is a write error with its cause, and one. A read of the
connection that fails is no end of a transfer: `the connection broke off`, and
one.

**`ui` is the card renderer**, carrying both a plain and a coloured string per
row (plain sizes the box, coloured prints) per beacon's compute-on-plain /
colour-at-emit rule. It draws through the re-exported `boxd`/`color`/`palette`,
so netstat's connection table and the nslookup/ping/dial/bench cards share one
look with `ls -l`. A card goes into the caller's `OutSink`, so the tool knows at
its end whether it was taken; `pour` passes a small file on to the same sink,
and its error is the file's alone. `rate_card`, for the benches, makes a sink
of its own and does not ask it.

## Data structures

Small and mostly stateless: a card row carrying its plain and coloured forms,
an entry-kind enum, and -- in the pumps -- a fixed staging buffer with a
sent/pending cursor plus half-close bookkeeping, one per direction. The
staging buffer is deliberately fixed and stack-resident; these are short-lived
programs, and a per-transfer allocation would buy nothing. `stream` holds one
8 KiB read buffer (two for `compare`) plus the carried line, the current run's
first line or the tail window, and none of them holds a line past `LINE_MAX`;
`CatLines` holds three scalars and `Skip` two, and no bytes, and `find` and
`select` hold nothing. The palette and colour-mode types live in [[sub-beacon]].

## Concurrency

None. Every binary is single-threaded; the pumps multiplex with a poll loop
rather than threads. The pure modules have no state at all.

## Invariants enforced

None of the numbered system invariants. This is a presentation + utility
library beneath every boundary -- no capability, no syscall in the pure half,
and in the gated half only reads and writes on descriptors the caller already
holds.

The colour/payload rule it once owned is now [[sub-beacon]]'s, enforced there
by module linkage and applied here at `beacon_gate`. Its own remaining rules:
the box-width-on-plain-text discipline (in `ui`, via beacon's `boxd`), and the
Beacon obj=path canonicalization (`path` + `beacon_gate`) -- a displayed ref
must be the cleaned absolute form or no frame is emitted.

## Error paths

The help plumbing implements the GNU convention deliberately: `--help`
anywhere before a `--` terminator prints usage to stdout and exits zero, or one
with `write error` under the tool's name when stdout did not take it (the name
it was started by, so each caller needs no word of its own; `help_or` gives two
instead of one, for `cmp` and `grep`, whose one is an answer); a
usage error prints to stderr with a "try --help" hint and exits two.
Position-independence matters -- a user types `--help` at the end as often as
at the start.

**An error line that says a name or an operand is written with `complain!`**, and a line of a
tool's own on stdout that says one passes it through `ui::named`, a listing through `ui::listed`
(2026-12-31). Either can hold any byte of a file's name or of a server's answer. `complain!` makes
each control character a `?` wherever stderr goes, because a diagnostic is for a person; the other
two do so on a terminal and leave the bytes alone in a pipe or a file, and `listed` does it for a
coloured listing too, wherever that goes. They ask what stdout is, and only for a name that has a
control character: whether somebody sees a name is not whether it is coloured, and until then
`ls --color=never` sent it to the terminal as it was. `usage::die` complains like every other error.
`libthyla_rs::eprintln!` stays for lines with no word from outside. A test reads the sources of the
library, of all the tools and of httpd and nettest, and turns red at an `eprintln!` that formats an
operand, at a `write!` of a name that its function has not made so, and at a `boxd::shown` that
goes by the colour.

The dial-string resolver distinguishes an unresolvable name from a malformed
one -- the difference between "no such host" and "you typed the address
wrong". The pumps treat a read error on a socket as end-of-stream rather than
a failure, on the reasoning that a connection that has stopped producing is
finished either way -- a judgement call that reports a genuine transport error
and a clean close identically. An un-canonicalizable path ref emits no frame
rather than a dirty one.

`stream` stops for one of three reasons, each the caller's to report: the read
failed (`Error::Read`, carrying the reader's own error), a line outgrew what the
heap would give (`NoMemory`), or a line passed `LINE_MAX` (`TooLong`, displayed
as "a line longer than 64 MiB"). What came before has already been handed
over -- every line for `lines`, every run's first line for `firsts`, every
finished run for `runs`, which drops the run still open -- so a filter has
printed what it could.

## Performance

Irrelevant at this layer with two exceptions inherited from the cells tier:
the box-fitting pass walks every row to find the widest before drawing (a
listing is measured twice, free for directory listings), and the pumps size
their staging above the network daemon's send window so a read rarely
straddles a chunk boundary -- a deliberate constant, not a guess. `stream`
copies only a line a read cut short, and `Tail`'s draining moves a bounded
amount per byte fed and shrinks the window back once a long line has passed.

## Prosecution

- **A program whose exit status 1 is a verdict must not hold an unbounded
  input.** At v1.0 a fault past free memory also exits 1, so `cmp` and `grep`
  read through `stream`; a verdict-bearing tool that slurps reopens HT09.R4-F2
  as a silently wrong answer.
- **A held line must stay under `LINE_MAX`.** A streaming consumer that grows a
  line outside `hold`, or grows it with an infallible `extend`, reopens the path
  from an endless line to a fault that reads as a verdict.
- **A bound on a line must also bound what is built from it.** A list of the
  matches, fields or spans in one line costs sixteen bytes an entry, up to
  thirty-two times the line once a `Vec` has doubled; hand each to the caller
  as it is found, and show the cost with `counting` rather than argue it.
- **`firsts` must hand a run's line over as the run begins.** Handing it over
  at the run's end holds a plain `uniq` behind its input -- `yes | uniq` shows
  nothing -- and loses the open run on a read error, where GNU's has printed it.
- **A buffer's release must be tested where it is used.** The first test of the
  rule called the helper and stayed green with the call deleted; `lines_within`
  and `runs_within` take their buffers from the caller so a test reads the
  buffer the loop used.
- **The pumps must keep treating a zero-count write as back-pressure.**
  Treating it as an error is the documented naive failure, and the runtime's
  write-everything helper does exactly that -- so the two must not be confused
  at a call site.
- **`beacon_gate` must force the colour gate off at the Rich tier.** SGR
  inside Beacon-structured output collides with the renderer's stylesheet;
  the discipline is the emitter's to hold because the gate cannot reach back
  into the bin's colour decisions.
- **An un-canonicalizable `obj type=path` ref must emit no frame.** A dirty or
  relative ref is a wrong ref (BEACON.md 12.2); emitting it would point the
  menu's verbs at the wrong object.
- **Box width must keep being computed on plain text.** Sizing on a coloured
  string counts escape bytes as columns and tears the frame -- the rule lives
  in beacon's `boxd` now, but `ui` is the caller that must respect it. The count is
  `boxd::width`, of cells and not of characters.

## Seams

There is no uid-to-name service, so the owner column prints `system` for the
kernel principal and a bare number for everyone else.

The entry-kind enum has no symlink variant while the permission-string builder
has an `l`, so a symlink classifies as a plain file for colour and suffix
purposes while its mode string reports it correctly.

A degrade to 256-colour or 16-colour terminals is unbuilt; beacon's palette
emits truecolour only.

## Caveats

- **The cells tier and the bulk of the old test suite left for
  [[sub-beacon]]** (2026-09-01). This crate's host-testable surface is now the
  five pure modules and the test allocator, which carry forty-two host tests:
  five for size's rounding-carry cases and path's normalization, twenty-eight
  for `stream` (every line and run at every read size, a run's first line
  handed over as it arrives, the compare positions, the tail window, the skip
  to line or byte N, the line bound, a long line's room given back, and `cat`'s
  transforms under every flag combination and piece size), four each for
  `find` and `select`, and `counting`'s own control, which shows it counts.
  `envcmd`, `nsmount` and `stamp` came later with tests of their own, and
  `counting` holds the crate's rule on output (`no_tool_prints_past_the_sink`:
  no source file may call what drops a failed write). The colour-gate,
  palette, and box-geometry tests -- the majority of the fifteen this dossier
  once counted -- moved with their code and are beacon's now.

- **The backend-gated half remains untestable on the host.** `beacon_gate`,
  `meta`, `ui`, `usage`, and the whole of `netpump` cannot be built for
  the host at all (they die in the runtime's startup assembly), so none carry
  unit tests. That matters most for the pumps, which are the subtlest code in
  the crate and the only part with a state machine: two independent
  half-duplex legs, a half-close that must propagate once each direction
  drains, and a termination condition. The splice loop's "nothing left to
  wait on" branch is in fact unreachable -- a defensive guard no test will
  ever enter.

- **The front door describes a procedure that does not run, and a suite size
  that is a snapshot.** The crate header documents the test invocation without
  the flag that drops the runtime dependency, and that invocation fails; the
  sibling manifest describes it correctly (task #157). Separately, a
  construction snapshot in the manifest still describes "the ~50 coreutils
  bins" against 51 -- harmless, but the second stale count in the crate.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)
