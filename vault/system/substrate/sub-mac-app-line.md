---
id: sub-mac-app-line
type: sub
title: "The Mac app's end of the line -- the mac1 line and the 9P2000.L server over snarf, keymap and the shared folders"
parent: moc-substrate
code:
  - macrunner/app/src/interop/mod.rs
  - macrunner/app/src/interop/line.rs
  - macrunner/app/src/interop/shares.rs
  - macrunner/app/src/interop/tree.rs
  - macrunner/app/src/interop/tree_tests.rs
  - macrunner/app/src/interop/folder.rs
  - macrunner/app/src/interop/locks.rs
  - macrunner/app/src/interop/meter.rs
  - macrunner/app/src/interop/numbers.rs
  - macrunner/app/src/interop/errno.rs
  - macrunner/app/src/interop/apart.rs
  - macrunner/app/src/interop/board.rs
  - macrunner/app/src/interop/snarf.rs
  - macrunner/app/src/interop/keys.rs
  - macrunner/app/src/layout.rs
  - macrunner/app/src/interop/log.rs
audit: hard
guarded-by: []
validated-by: [prose]
locks: []
hazards: []
abis: []
design: ["docs/MAC-RUNNER.md"]
created: 2026-11-14
updated: 2026-12-31
---
## Purpose

The Mac's end of the line to the Mac (MAC-RUNNER 4.4, votes M5 and M10-M13). The guest's
virtio-serial driver relays each connection to `/srv/mac` as a channel of the port
`org.thylacine.mac` ([[sub-mac-line]]). The app connects to QEMU's socket behind that port, and on
every channel it serves one 9P2000.L session over the tree version 1:

```
/            folders, keymap, snarf
keymap       what the keys type in the Mac's keyboard layout
snarf        the Mac pasteboard's text
folders/     one directory per folder the person shares, each that host folder's tree
```

Here the guest is the untrusted party. The server decides what a guest program can reach on the
Mac. The answer is the pasteboard's text, the keyboard layout in force and the shared folders, beneath
their roots, as the Mac user, and nothing else.

## Contract

- **The line.** `serve(Config, pasteboard, log)` connects to `Config.socket`, trying again every
  200 ms until QEMU listens, and again after each disconnect, as QEMU takes a new client then.
  With `once` it returns after the first connection. For a machine of this app's it connects only
  when the other end of `Config.from` is gone, which the app lets go of as it lets the machine run: one that was
  put away ([[sub-mac-app-machine]]) believes that it is connected to the app before this one, and
  QEMU tells it of the change only if nobody is connected when its memory comes in, or somebody
  connects after that. The framing is `macline`'s, the crate the
  guest's driver builds, with `End::App`:
  - frames before the driver's HELLO are discarded;
  - the app's HELLO (maxframe 65536) goes out before anything else;
  - a malformed frame or the driver's RESET ends the connection, and the app connects again;
  - `Parser` holds a part of one frame and the last piece that came. It gives back what it has read at each
    `push`, since a guest's kernel can keep a stream from ever pausing at the end of a frame;
  - before the driver's HELLO, bytes followed by 5 s with none end it too (`line cut: N
    byte(s) before the driver's HELLO, M of an unfinished frame`): a device reset with this
    connection already made can drop the rest of its first buffer, and the driver's HELLO can
    then complete the cut frame as its last 19 bytes, so nothing is left unfinished (4.4 rules
    1 and 4). A quiet line before the HELLO, and a slow frame after it, end nothing.
- **Channels.** Each OPEN starts a session on its own thread, fed through a queue whose bytes are
  counted (`meter.rs`'s `Queue`). A piece of data counts for
  128 bytes more than it brings (`PIECE_COST`), since a frame of DATA can be empty. A channel whose bytes find
  no room is closed (the driver's rule for its own queues), so one channel never stalls another. That is the
  end of a session's mount and not an errno, so it does not hang on what others hold: 1 MiB is the
  channel's own (`QUEUE_OWN`), and up to 16 MiB more come out of 64 MiB that all queues share
  (`QUEUES_MAX`), apart from what programs keep. There are
  at most 256 sessions (`CHANNELS_MAX`; the driver has 32 channels). A session outlives its channel while the
  Mac still works on its last request, so a channel can be refused with few of them open: it gets its CLOSE at
  once, as one does for which the Mac makes no thread, and the line goes on. A session that has not ended has
  its id, and so has a channel that this end closed, until the guest closes it too: more than 512 ids taken
  (`IDS_MAX`), which no driver of ours comes to, end the connection. A peer CLOSE ends the session once it has answered what it
  holds, and the session then sends the app's CLOSE. A stream that is not 9P (a size below 7 or
  past msize) closes that channel alone. Every session's end (a peer CLOSE, the line's end, a
  queue without room, a stream that is not 9P) clunks the fids it still holds, lowest first,
  and runs each clunk's effects, as Plan 9's lib9p destroys a connection's fids (vote M55). Its
  record ends with the count of fids it clunked, said even for none (`chan N hangup: K fid(s)`):
  past that line every effect of the hangup is recorded, so a reader can judge what it did not do.
- **The session.** Tversion takes `9P2000.L` and an msize from 4096 to 1 MiB, and begins the
  session again: every fid is clunked, lowest first, and each clunk's effects run, as at the
  channel's end (version(5)'s "clunked automatically"; vote M59). Tattach takes only the empty aname (else ENOENT) and an n_uname other than
  NONUNAME. Every file then reports that n_uname as its uid and gid.
- **snarf.**
  - A read at offset 0 takes the pasteboard's plain text, and later offsets continue that
    snapshot.
  - Two processes of the app's own use the pasteboard, one for reads and one for sets (`apart.rs`), each
    started at its first use. AppKit's pasteboard is one object for a process and has no lock: two
    threads in it at once ended the app, and AppKit uses it on the main thread by itself, for a Copy in
    an alert. One byte under `public.utf16-external-plain-text` ends whoever asks for the text. In a
    process apart such an end is EIO for the guest, and the next question starts another process.
  - Such a process gets its socket and no other descriptor of the app's, and no signal that the app holds
    back or ignores (`spawn`). It says that it is ready before anything is asked of it.
  - A text may be long in coming: macOS (15.4 and later) may ask the person before it gives one, and
    a Mac program can promise a text and not bring it, which macOS gives up after 120 s (measured
    2026-12-26). One thread waits for it (`board.rs`). The read's reply comes with the answer
    (`Session::told`), and the session answers other requests meanwhile.
  - One question is for all who have asked by then; who asks while it stands waits for the next one.
    So a read never gets a text from before it, but for a read of a fid whose question stands: a fid has
    one question at a time, and its reads until the answer get that text. A session has at most 16
    questions and 256 reads that wait: past either, ENOMEM.
  - A question that no read waits for any more is not put. One that stands is given up: it has 300 ms to be
    answered, which most are, and then its process ends, since nothing calls it back from the pasteboard.
    The next question then waits before it asks for the text: 1 s, and twice as long each time up to 10 s,
    until one is answered or the app itself sets a text, also one that was set while the last question
    stood. When none was given up for 10 s it begins at 1 s again. What another Mac program copies meanwhile
    ends the wait too: from the first second on the next process is there and is asked, twenty times a
    second, for the change count alone. That macOS asks nobody for that is derived and not measured:
    AppKit's header names the access to what the general pasteboard holds, and has nothing like it at
    `changeCount`. Each wait that a copy ends makes the next look at the count later, 2 s and up to 10 s,
    until a question is answered, so a program that copies all the time does not have the person asked
    each time. A count needs no person: one that has not come after 10 s ends its process, and the next look
    is later too. So a guest that asks and takes it back in a loop neither starts a program each time nor
    has macOS ask the person each time. That is so after a Tflush, a Tversion and a session's end. A clunk
    alone leaves it, and its reads get EBADF with the answer.
  - An EACCES that took as long as a person needs for an answer (100 ms) is taken for one: the text is not
    asked for again while the change count stays and macOS still says that it asks or denies, EACCES at
    once. So a guest that reads in a loop does not ask them in a loop. A promise that came to nothing
    after that long counts as a refusal too where macOS asks, since it does not say which it was.
  - A copy is several steps, one after the other: the pasteboard is cleared, which raises its change
    count, and then gets each kind of data. A read between them finds no text, or a text without its
    data. It looks again until 200 ms after it first saw that count before it says so (`Patience`);
    the next question knows how old the copy is. It does not look again where macOS says that it asks and
    the answer took as long as a person's, since they would be asked again, nor after a promise that was
    waited for a minute or longer. A shorter wait says only that the other program was busy, and its text
    may be there by then.
  - A pasteboard that others change all the time is looked at for two seconds, and eight copies of it at
    least, whether they come during a look or between two.
    When each look found it between a clearing and its text, that is EIO: it is never without a text for
    long, so an empty one would be wrong.
  - What one process sets another sees up to some milliseconds later, the change count and the text
    together (2026-12-27: 175 of 40,000 reads right after a set had the old text, all with the old
    count, for 1.8 ms at most). So a read waits until its process has reached the count of the last
    set. And while the app sets a text, or when it has set one since the question was put, an answer without
    a text is asked for again, for two seconds from the first one on: the pasteboard may have been cleared
    for that text. An empty text that is offered is an answer, and the process says which it was.
  - A text counts in its session's bytes from the moment it is handed over until it is dropped. The
    one that the board's thread has in its hand counts nowhere: one on the line, of up to 16 MiB,
    however little the guest reads. A longer one does not leave the process that read it.
  - A pasteboard that offers a text and does not give it is EACCES where macOS says that it asks the
    person or denies the app (`accessBehavior`), and EIO otherwise: a promise not kept. Bytes that are
    no UTF-8 are EIO always. Once macOS has asked, a promise not kept is EACCES too: macOS does not say
    which it was. A "no" itself was not seen; an empty text says that there is none.
  - A fid opened O_WRONLY (with or without O_TRUNC) collects what is written. Its clunk sets the
    pasteboard: invalid UTF-8 becomes U+FFFD, and nothing written empties it.
  - O_RDWR is EACCES.
  - Past 16 MiB, a write answers EFBIG, and so does a read of a larger text.
  - A write that is refused, past that bound or for want of memory (ENOMEM), ends its text
    (`Open::SnarfWrite` holds the reason from then on): what had arrived is let go at once, each later write of
    the fid gets the same answer, and its clunk, its Tversion and the session's end set nothing, recorded
    `snarf not set: a write to it was refused`. Until 2026-12-31 they set the part that had arrived. The clunk
    itself succeeds, since the writer has heard of it. A writer that goes away in the middle without a refusal
    cannot be told from one that is done, and what it wrote is set.
  - Its stat is mode 0100600, size 0.
  - Its qid version is the pasteboard's change count, the low 32 bits (`Session::text_qid`), in Rwalk,
    Rlopen and Rgetattr; a Treaddir's entry has 0, like every other. The process that sets says it (`c`),
    so a text that stands does not hold it up, and it costs a round trip to that process, which the first
    one starts. `keymap`'s version is always 0.
  - One thread asks for the count (`Counts`, board.rs), for all who want one at that time. A session waits
    1 s for it, and not at all while a question has stood for so long: then the version is 0, not known. The
    process has 10 s, ends, and the next one starts 1 s later at the earliest. So one that stands costs a
    session's folders a second in eleven and not all of the time. An open for writing and a set wait for the
    process itself, as before.
  - The version is 0 also while the pasteboard is at the count of the last answer without a text
    (`SystemPasteboard::bare`: no bytes, EACCES, EIO; not EFBIG, whose text is there). A copy that takes longer
    than the 200 ms that `Patience` gives it, or a person who allows the app afterwards, brings a text by the
    same count, and whoever had kept that version would never look again. A text that is read at that count
    does not change this: another reader may have kept the version with none, and until 2026-12-30 it was told
    that version again. An EIO without a look at the pasteboard is about the count that was told last. A
    question that was given up is no answer and changes nothing here. Where the process that looked was behind
    for longer than it is waited for, or the counts have begun again, nobody can say which: then two counts are
    marked, the look's and the one that was told before the question.
  - The process that reads may see a copy some milliseconds after the one that counts. A question carries
    the higher one of the last count that was told and of the last set, and waits up to 2 s for the
    pasteboard to reach it. Without that a guest that had seen a new version could get the text from before,
    and would never look again. Counts that have begun again take both back, also where each question is
    given up before it has looked.
  - A Tversion or the session's end sets the pasteboard from an unclunked write, as its clunk
    would, recorded `chan N version: snarf set ...` or `chan N hangup: snarf set ...`.
  - A set waits for the sets before it and for no question. Its clunk is answered when the text is set.
    One that has no answer after 10 s is given up with its process. After that, and after a start that
    failed, no process is started for a second, and who asks for one is refused at once. So neither those
    behind such a set nor the texts of a session that ends wait 10 s each.
  - The Tlopen for writing starts the process that sets, or is EIO. A set that fails later is an Rlerror
    EIO to its Tclunk, and the fid is gone all the same. The guest's kernel does not wait for that reply
    (`kernel/9p_client.c`), so a program there hears of trouble only at the open.
- **What is shared changes under the sessions.** `Config.shares` is one `Shares` that the window's
  menu changes ([[sub-macrunner-app]]) and every session asks: `add`, `stop`, `set_read_only`, at
  most 126 at a time, no name twice.
  - Once `stop` has returned, every request that names a fid in that folder answers ESTALE, a read or
    a write of a file that was open too. A clunk is answered as ever, and lets go of the fid's locks.
  - `set_read_only` to what it is already changes nothing. Otherwise it is a stop, and the same
    folder shared again under the same name: a fid from before stays ESTALE.
  - The modification time of `folders/` is that of the last change.
- **folders/** lists what is shared at that moment, sorted by name. Each is that host folder's tree:
  - Walks, opens, creates and every name operation resolve beneath the share's root, one name
    per openat, with O_NOFOLLOW_ANY. No host link is followed, and no `..` or `/` is ever sent
    to the host.
  - A link is served as a link. Its qid type is QTSYMLINK, readlink reads it, a walk stops at it,
    and an open of it is ELOOP. The guest's kernel resolves it beneath the session's mount, since
    the driver posts `/srv/mac` remote (DISTRO 4.6, [[sub-mac-line]]).
  - Only a regular file or a directory opens. A fifo, socket or device answers EPERM: opening one
    would hand the guest the host's.
  - Tlcreate is exclusive: EEXIST proves the name exists, which the kernel relies on.
  - Tmkdir and Tsymlink are as Linux's.
  - Trename and Trenameat stay within one share (EXDEV across), and a share's root cannot move
    (EBUSY).
  - Tunlinkat of a directory without AT_REMOVEDIR is EISDIR. Tmknod and Tlink are EPERM.
  - A read-only share answers EROFS to every change: an open for writing or with O_TRUNC, a
    create, mkdir, symlink, rename, unlink, a setattr of mode, size or times, mknod and link.
    The guest's kernel checks the modes first (dev9p enforces rwx), and they carry no write, so
    an ordinary user's change is refused in the guest. Only the owner's change of a mode or of
    explicit times, and a CAP_HOSTOWNER holder's change, reach this rule (vote M14, 4.4).
- **Ownership** (4.4): uid and gid are the attacher's. The mode's owner bits are the host file's,
  without write in a read-only share, and group and other have none. A setattr that changes uid
  or gid is EPERM, and one that names the attacher is a no-op. Mode, size and times go to the
  host file.
- **Locks.** POSIX record locks are arbitrated among the guest's owners, across every session
  that locks the file. An owner is the session with the kernel's client_id and proc_id.
  - A conflict answers P9_LOCK_BLOCKED, and the kernel tries again for a waiting lock.
  - A fid's clunk lets go of the locks taken through it, and a session's end lets go of all its
    own.
  - There are at most 8192, half of them one session's. Past that a lock is ENOLCK, and so is an unlock
    that would leave two parts of one lock; an unlock that leaves no more than before is always done.
    A stopped share's locks go when their file is next asked about, and all of them when there would
    otherwise be no room.
  - An owner's client_id has at most 256 bytes (EINVAL): it is kept with each lock.
  - The kernel takes a process's own locks through a clone of the descriptor's fid, so a walk of no names
    from an open fid is admitted, to another number. The new fid keeps which file that was (`Fid::of`): its
    name may be another file's by then.
- **keymap** (vote M154). The layout in force on the Mac in the form that the guest's owners of the keys parse
  (`docs/TAPESTRY.md` 18.4, [[sub-lictor]]); what it says and leaves out is MAC-RUNNER 4.4's.
  - A read at offset 0 has the text in force; the next one of the same fid waits for another text. It is
    never empty: with no layout read yet the first read waits as well.
  - Mode 0400, and any open but for reading is EACCES.
  - The 16 questions that a session may have open are counted for each of the two texts, so that a guest that
    waits for layouts is not kept from the pasteboard.
- **Errors** are Linux errno values (errno.rs):
  - EPERM to ERANGE pass through, except that EDEADLK's 11 becomes 35. Other values are
    translated: ENOTEMPTY's 66 becomes 39, and so on.
  - A macOS value with no Linux counterpart reads EIO.
  - An operation this server does not have answers EOPNOTSUPP. That covers Txattrwalk, and the
    kernel's fused walk Twalkgetattr, on which the kernel falls back to a plain walk
    (kernel/dev9p.c).
- **The record** (`--line-log`): one line per event, the first with the names of the folders that are
  shared (`start pid=P socket=S folders=a,b`), the rest in tools/mac-app-fake.py's words
  (`hello maxframe=N`, `chan N attach n_uname=U uname='' aname=''`,
  `chan N snarf set N bytes '...'`, `chan N keymap read N bytes`, the session end's `chan N hangup: snarf set N bytes '...'`
  and its last line `chan N hangup: K fid(s)`, `close chan N` and so on). `ls-mac-line` reads the app's
  record as it reads the fake's. Each walk is one line naming the node it began at, its names
  and its outcome: `chan N walk 'folders/work/d' ['secret.txt'] -> errno 40`, `-> 1 of 1`, or
  `walk no fid [] -> errno 9`. `ls-mac-folders` reads it to show a walk from a held directory
  began there.
- **Running it.**
  `thylacine-mac --mac-line <socket> [--share <name>=<path>[:ro]]... [--line-log <path>] [--snarf-memory <text> | --snarf-board <name>] [--keymap <input source>] [--line-once]`.
  - With `--attach`, the line runs beside the window, on its own thread. Without it, the line
    runs alone.
  - `--snarf-memory` gives a test a pasteboard in memory, `--snarf-board` the Mac's pasteboard of that
    name in the place of the general one.
  - `--keymap com.apple.keylayout.Czech` says that layout of macOS's in the place of the one in force, which is
    neither asked for nor changed. A name that macOS has not ends the program with 2.
  - `thylacine-mac --pasteboard <digest> [<name>]` is one of the pasteboard's processes. Its standard
    input is a socket to the app. The digest is over the two source files that both ends are made of. The
    process ends with 2 where that is not its own: the app was replaced while it ran by one that speaks
    otherwise. The version's number would not say so. No person starts it.

## Mechanism

`line.rs` reads the socket and parses frames (`macline::Parser`). It checks each frame against
the line's rules (`macline::Line`, behind the `wire` lock) and hands DATA to its channel's queue.
- Writers take the stream's own lock (`out`) first, and the `wire` lock briefly inside it, to
  check that the connection stands and that the channel may still carry DATA. A session's
  replies go out as whole DATA frames, never interleaved with another channel's.
- The reader takes only the `wire` lock.
- At a connection's end, `live` is cleared and the queues are dropped. A session still in a host
  call finds its writes refused, and its descriptors and locks go when it ends.

`tree.rs`'s `Session` holds the fid table and answers requests in order, but for a read of `snarf` or
`keymap` that waits for its text. The session's thread is told three things over its queue: bytes of the
channel, an answer to a question of its own, and the channel's end. The end is a word of its own
(`Channel`'s drop), because the session holds a sender too, for the answers.
- A fid names a node: `Root`, `Text(Snarf | Keymap)`, `Folders`, or `Host { share, rel }`. `rel` is the path
  below the share's root, each element checked by `folder::name_ok`.
- An opened fid holds a descriptor (a file or a directory), a text's snapshot, or snarf's write buffer.
- A directory's listing is taken at the read from offset 0, and its cookies are indices into that
  listing. They stay true however the directory changes meanwhile.
- A rename in the session rewrites the paths of the session's fids below the old name.
- An open fid's getattr goes through its descriptor, so a rename since does not lose it.

`keys.rs` (`Keymap`) keeps the layout's text and who waits for the next one. `ask` takes what the asker has
and answers at once where the text in force is another, compared by its bytes; otherwise the asker stays until
`put` brings one that is. No thread waits for it: `put` runs on the app's main thread and hands each answer to
a session's queue. A fid keeps its snapshot while its question stands, because the snapshot is what the next
text is compared with, also after a Tflush. A clunk answers a read that waits with EBADF (`close`), as the
next layout may be days away; a Tversion and the session's end forget it.

`layout.rs` makes the text, on the main thread, where macOS's input sources belong (0.3 to 2 ms a layout; the
first call of a process took 40 to 140 ms, measured 2026-12-30). It asks `UCKeyTranslate` for each key that may
have a line in each of the four levels, and behind each accent for each letter.
- The state that UCKeyTranslate leaves is macOS's own affair: after an accent was used it is not 0 again, but
  a value whose low half is. So whether an accent waits is asked with the space bar (`rests`), which gives a
  blank when none does.
- Of a layout with input methods (Japanese, Chinese) it is the keyboard layout beneath that counts
  (`TISCopyCurrentKeyboardLayoutInputSource`): the methods compose on the Mac and do not reach the guest.
- `main.rs` looks again at `com.apple.Carbon.TISNotifySelectedKeyboardInputSourceChanged`, told at once also
  while the app is behind another, and when the window gets the keys; `view.rs` at a key from another kind of
  keyboard (`typed`), since the exchange of two keys on an ISO one is the kind's.
- An app without a window (`--mac-line` alone) has no run loop for the notice, so it says the layout of its
  start for good.

`shares.rs` has the list. A share is known by its place in it, a list only grows, and one that is
stopped keeps its place: so a fid can never come to name a folder shared later. `Session::fid` is the
gate. Every request but the clunk gets its fid there, and a fid in a folder that does not stand any
more is ESTALE before anything else is asked of it.

An entry holds the share's root and every descriptor the sessions have open in it, so stopping a share
closes them; that is done on a thread of its own, since a close can wait for a server that does not
answer. The root is opened with no lock held, for the same reason. `Session::walk` from `Folders` calls
`Entry::look`, which opens what is at the path now; everything else uses the root the last look found.

`meter.rs` bounds what a guest has the app hold. The line has one meter for open files (4096, or half of
the app's own limit) and one for bytes; a session's own are half of each and draw on the line's. Bytes are
taken for what is written to a text, for listings, for a fid and the path it names: `FID_COST`, and `cost`,
48 and the name's own length for each name, which the fid keeps (`Fid::room`) until it is clunked. A walk or
a create that finds no room is ENOMEM before anything is made. A Tversion takes three
buffers of the msize it agrees to (the request, its reply, the replies on their way), and agrees to 8 KiB, which every session has, if they are not to be had.
The buffer for requests is cut back to that size after each piece that was answered.
What a channel sends counts in its `Queue` until its session has answered it. `Session::feed` gives
replies away at 64 KiB: 64 KiB of small reads ask for gigabytes. A rename asks first what every fid at or below the old
name would cost more (`Session::longer`), and is refused before the file moves: a file that has moved is
not moved back.

`folder.rs` does every host call.
- `Root::dir` opens each path element in turn from the share's root, with
  `O_DIRECTORY | O_NOFOLLOW_ANY`. macOS refuses O_NOFOLLOW_ANY beside O_NOFOLLOW (EINVAL). The
  first build's walks below one level failed on it, and the tests caught it.
- Each name operation then acts at the parent's descriptor, with AT_SYMLINK_NOFOLLOW where the
  call takes it.
- The share's own path has no link in it: `folder::chosen` resolved it when the person chose the
  folder, with the volume's UUID (`fgetattrlist`, which answers for any file of the volume). It is
  opened with `O_NOFOLLOW_ANY`, and another volume there is ENOENT.
- `folder::Own` is the app's own directory by device and inode, and the way to it: every directory above
  it and every link that the path goes through, the path as the app was given it and not as macOS
  resolves it. No walk, open or name operation enters the directory, from whatever share
  (`Root::dir`, `may_change`). Nothing on the way may be moved, removed or replaced (`may_move`, asked for
  both names of a rename and for an unlink): whoever moves one can put a directory of their own where the
  app looks for its system at the next start. A mode or a time on the way may be changed: that moves
  nothing. The way is looked up once, when the shares are made, and an app that cannot do that shares
  nothing (`Shares::new`).
- Tfsync asks the drive to flush, `fcntl(F_FULLFSYNC)`: macOS's fsync(2) leaves the data in the
  drive's own cache, so a guest's mv could remove a source whose copy a power loss would still
  lose. A file system that has no such request falls back to fsync(2), which is said once in the
  app's log, and EINTR is retried (`flush.rs`, for the app's own files too).
  A fid with no descriptor (walked, never opened) answers EBADF. Each Tfsync is recorded beside
  the walks, "fsync <node> -> ok|errno N", which is how ls-mac-folders checks that mv syncs its
  copy and the destination's directory before it removes the source (vote M20).
- Each rename is recorded too, in order with the walks and syncs, Trename and Trenameat
  alike, refused or not: "rename '<old>' -> '<new>' -> ok|errno N". So ls-mac-folders sees
  mv rename its synced copy into place between the copy's sync and the directory's (M15
  round 3, F7).
- Each unlink is recorded too, refused or not: "unlink '<dir>/<name>' -> ok|errno N". So
  ls-mac-folders sees mv remove its source only after the destination's directory is synced,
  a removal told apart from a mere walk to the file (M15 round 4, F7).

Qids:
- A host file's qid path is its device's index + 1 among the devices seen (`devs`, at most 126) in
  bits 56-62, over the inode, when the inode fits below bit 56 and the device has a slot.
  Otherwise it is a number that `numbers.rs` gives to (device, inode): each new one is one more than
  the last, and a file keeps its own while it is among the last 32768 that were asked for (the table
  holds twice that at most). One asked for later gets a new number, and the guest takes it for
  another file. Its top byte is
  0x7F. Never the share: two shares can reach one file (one folder inside another), and the
  guest knows a file by its qid, so mv and cp refuse a file moved or copied onto itself through
  two shares (M15 round 2, F1). Until 2026-11-14 the share's index was the prefix, and one file
  had two identities. At most 126 folders can be shared (`MAX_SHARES`).
- A qid's version folds the host file's change time and modification time, each to the
  nanosecond, with its size (splitmix64's finalizer, word by word): any change to content,
  size, mode or owner moves the change time, which no call sets back. A guest's mv removes a
  source only at the version it copied, so a rewrite the version missed would let it remove
  bytes it never copied. Before M15 round 3 the version was the modification time's seconds
  xor the size, which a same-size rewrite within one second, or a time set back, kept.
- The synthetic nodes' paths have bit 63 set.

## Data structures

- `Shared` holds:
  - the `Shares`, in the order they were shared. Each is the share and what is held of it: nothing
    yet, its root (opened at the first walk that finds the folder, then kept), or the word that it
    is stopped;
  - the pasteboard, the record, the lock table, the remap table and the devices table;
  - the start time, which is the synthetic nodes' times.
- `Fid { node, path, uid, open }`; `path` is what its names cost. `Open` is `No`, `Dir { fd, list }`, `SnarfRead { snap, asked }`,
  `SnarfWrite { buf }` or `File { fd, read, write, append }`.
- `Locks` maps (dev, ino), or (u64::MAX, a synthetic qid path), to a list of locks. Each lock
  records its owner, range and kind, and the fid it came through.

## Concurrency

- One thread reads the connection, and one thread per channel runs its session.
- The `out` lock is always taken before the `wire` lock, and the reader never holds `wire` while
  it writes.
- The list of shares has a reader-writer lock, and what is held of each share a mutex, taken inside
  it or alone. The main thread changes the list.
- The lock table, the remap table and the devices table have their own mutexes.
- Each of these is held for a lookup and never across a host call. A share's folder is opened with no
  lock held, so one on a volume that does not answer holds up the session that asked for it, and
  neither the menu nor another session. Of two sessions that open it at once the first one's is kept.
- A session answers its requests in order, so a Tflush comes after the request it names has been
  answered, or it names a read that waits for the pasteboard: that one gets no reply any more. A
  Tversion forgets them all. A clunk leaves them, and the answer to the clunked fid's question brings
  them EBADF, also when another file has the fid's number by then.
- The board's thread starts with the first question and ends with the board. A session's end does not
  wait for its question.
- A set is made on its session's own thread, before the reply to the clunk. The process that sets has a
  mutex, held until it has answered, so of two sets at once the second waits; the one that reads has
  another, and only the board's thread takes that. A set waits for no question.
- `Board::forget` calls `give_up` with the board's lock held, and `give_up` takes only the mutex of the
  question that stands, which nobody holds over a wait. Questions have numbers, so that one which is given up
  before it was put is not put.
- In each of the two processes the main thread makes every call on the pasteboard. The other thread reads
  the socket, and ends the process when the app's end of it is gone, whatever the main thread is at.
  So neither outlives the app behind a promise or macOS's question.

## Invariants enforced

No ARCHITECTURE 28 invariant applies: this code runs on the Mac. Its rules are MAC-RUNNER 4.4's:
- the guest reaches nothing on the Mac outside the shares' roots and the pasteboard's text;
- a read-only share is never changed;
- the app's own directory is not entered, and nothing that leads to it is moved, removed or replaced;
- what the guest has the app hold is bounded, for a session and for all of them;
- every file is the attacher's, and ownership never changes.

## Error paths

- Every handler returns an errno or a reply length. An errno becomes Rlerror with the request's
  tag.
- A parse failure is EPROTO.
- A pasteboard that refuses a set is recorded, and the clunk is EIO.
- A process of the pasteboard's that ended while nobody asked is started again, once for each
  question or set. One that ended over a text is EIO, and that text is not asked for again while the
  change count stays: a guest that reads in a loop ends one process, not one after another. When the
  counts begin again, as with a new server of macOS's pasteboard, that is forgotten. That they have is
  seen by a question that stands for 2 s, or by the count that a wait looks at for as long. Such a
  process catches the signal and leaves with a code of its own, so macOS writes no crash report.
- Without a process (the program is gone, or speaks otherwise) a read and an open for writing are EIO.
  The program is looked for where it is now, since the app may have been moved.
- A failed write to the socket ends the connection, and the reader then sees the end.

## Performance

- A session answers its requests one at a time, so one slow host call (a stalled network volume)
  holds up the rest of that session's requests. Other sessions are not held up.
- Every path element is its own openat. Each step of a walk at depth d costs about d + 1 opens.

## Prosecution

Host tests (`cargo test interop` in macrunner/app), 128 of them (2026-12-27):
- the line's cut rule, over a socket pair with a short wait: a first frame cut short ends the
  connection with its count, and so does a cut frame the HELLO completes as its last 19 bytes;
  a quiet line before the HELLO does not, nor a whole old frame followed by the HELLO, nor a
  slow frame after it (red without the wait, with a wait that ends a quiet line, with the wait
  kept past the HELLO, and, for the frame the HELLO completes, with the wait judging only an
  unfinished frame: round R14's F1);
- errno translation, the share argument, the record's quoting, and the lock table;
- the folder calls against real directories: a link inside or outside the share is a link and is
  never passed through, a link that takes a share root's place is not followed, entries come without `.`
  and `..`, create is exclusive, and append writes at the end;
- the session, request by request, in the kernel's layouts:
  - the root and ownership;
  - snarf: the snapshot, O_RDWR, the set at the clunk, U+FFFD, EFBIG; a text refused in its middle, whose
    fid ends by a clunk, a Tversion or the session's end, beside a whole one that is set;
  - a slow pasteboard: other requests are answered while it is asked, one question for the reads of a
    fid, each of several fids its own text, a read flushed, clunked or forgotten by a Tversion, a question
    that nobody waits for given up, a refusal, every bound, an answer over the line, and the CLOSE of a
    channel whose read waits;
  - the pasteboard's processes: content that ends one, a promise that never comes beside a set, one killed
    while nobody asks, the app's end while one stands, a question that is told of the last set, a copy caught
    between its steps, many sessions at once, what such a process has of the app's, each signal that ends
    one, a set that stands with 30 behind it, a process that never says that it is ready, a refusal that
    is remembered and one that was too fast to be a person's, 200 questions taken back at once, questions
    taken back in a loop, what ends the wait after them (a text of the app's, another program's copy, and what is
    asked meanwhile), an answer without a text beside a set, a pasteboard
    that never rests, and the memory of both after 200 texts of 1 MiB;
  - snarf's version in a walk, an open and a stat: after a copy, before and after the clunk of a set, of a
    count that is not known or is longer than 32 bits; the count of the pasteboard itself beside 100 sets,
    another program's copy, a text that stands, a process that ended and one that does not answer; what a
    question carries after a count, after a set, after a count that failed, and when the counts begin again;
    a text that comes after its count was told, and which answers make a count unknown; the thread that asks:
    one question for all who wait, one that stands, one that panics, its end; a folder beside a process that
    never answers;
  - a session's end: every fid clunked, lowest first, an unclunked write set and recorded as the
    hangup's, the count recorded last, nothing left for a second end but its count of none (red
    with `hangup` emptied, and with the count line gone, 2026-12-01);
  - a Tversion then the session's end: the Tversion sets the unclunked write, once, recorded
    as its own, and leaves the end nothing to clunk; the control one step away (no Tversion)
    has the end set it (red with a Tversion that drops the fids, the rule before vote M59, and
    with one that keeps them);
  - a folder read and written, with ENOTEMPTY in Linux's numbering and EISDIR;
  - a rename, and the fids that follow it;
  - a read-only share's EROFS;
  - a folder added, stopped and made read-only under a session that has the listing, a file and a
    directory of it open: the listing follows; the read, the write, the getattr and the mkdir after
    a stop are ESTALE and the Mac's folder is untouched; another folder's open file reads on; a fid
    from before the change stays ESTALE when the folder is shared again;
  - the 127th folder and a name twice refused, and room and name given back by a stop;
  - the app's own directory reached by no share, under its own name or another, and each directory and
    link on the way to it neither moved nor replaced, with a control beside it that is;
  - open files, bytes, fids, the paths they name and locks bounded for a session and for all of them,
    refused before anything is made or moved, and given back whole; buffers, waiting requests and sessions
    bounded; the replies to many requests sent as they are made;
  - a process's locks through a clone of an open fid, about the file that was open after another took its
    name, and gone with the clone;
  - a link served and not walked;
  - a walk from a directory the Mac replaced with a link: ELOOP, and the record of where each
    walk began;
  - chown and mknod refused;
  - EOPNOTSUPP for Txattrwalk and Twalkgetattr;
  - readdir cookies;
  - locks across owners.

- the layout: a text that is put is had at once, a second read waits, is answered by another text and not by the
  same one, ends with its file, is kept over a flush, is forgotten at a Tversion and at the end, and leaves the
  pasteboard's questions room; the open, the mode and the listing (`tree_tests.rs`, `keys.rs`). `layout.rs` has
  five tests over a made-up keyboard.

`macrunner/app/test/keymap.py` serves eight of macOS's layouts by name from the app's program and types with each
through the guest's own parser (`keymap.rs` beside it, which compiles Lictor's sources); boot.sh runs it as its leg
`keymap`. `headless.sh layout` goes to another layout while the app runs, and only on a Mac that is nobody's
([[gate-macrunner-headless]]). Once, by hand (2026-12-30, macOS 27.2): all 262 layouts of macOS were taken by the
guest's parser, and 260 said the same, key by key and pair by pair, as a second translation made apart from this
one; the others are Unicode Hex Input, which is no layout, and Tibetan - Wylie, where four accents give by
themselves what the space bar gives and are read as no accents.

Mutants (aux-gate resid/ic-mut.py, `IC-MUT DONE bad=0`): 17 of the server's rules each turn a
test red. They cover the read-only checks, ownership, snarf's three rules, partial walks, the
rename's fid rewrite, unlink's EISDIR, the clunk's lock release, the errno map, the no-follow
flag, `.` and `..` in listings, and the lock table's owner and carve.
For the pasteboard there are 170 more (aux-gate resid/m86/r80/turn2/snarfmut8.py, 2026-12-27): 154 turn a
test red, 15 leave one that does not end, and one does not build. `test/snarf.py` catches each of 8 in the whole app
(appmut2.py beside it).

The pasteboard's tests use the Mac's own pasteboards of names of their own, never the person's, and the
real processes: the test program starts itself as one. `macrunner/app/test/snarf.py` plays QEMU and a guest
to the app's own program: the text comes back, a set raises the file's version by one, the two processes are replaced when they are killed, are no
apps to macOS, and end with the app, also when that is killed. With the program deleted a set, an open for
writing and a read are EIO. boot.sh runs it as its leg `snarf`.

`ls-mac-line` with `THYLACINE_MAC_APP` set runs the app in the fake's place. Against the scripted
guest (aux-gate `scendry-mac`), the app gave the fake's verdicts: 2 runs green, and 11 faults
red, each at its own check. In a guest under HVF (run 8, 2026-11-14, fce70866d) it was green,
all five legs, with the app in the fake's place: the app's first guest run.

`ls-mac-folders` drives the shared folders through the guest's kernel against the app and
checks each change in the Mac's folder. The app's O_NOFOLLOW_ANY is reached by a walk from a
fid the kernel holds below a directory the Mac replaced with a link, which `mac-line-probe
beneath` makes with an O_PATH handle; a cwd is a name, re-walked from the root, and the kernel
meets the link itself; the app's record names where each walk began. Against a scripted guest
that runs each command as the kernel does (9P against the real app, one name per walk, open
before create, a served link resolved beneath the mount, the cwd a name, a console child's
stdin a closed pipe, the probe released by the `go` the Mac writes, the modes checked as dev9p
checks them; aux-gate
`scendry-folders`): the clean app is green, all seven legs, and fifteen faults are red, each at its own leg and with its own words: ten of the guest (no `docs` listed, no write, no rename, no copy, links resolved from the guest's root, a cwd walked from a held fid, a held handle re-walked by name -- the app saw no walk of `secret.txt` -- a probe that walks before the swap, one that never reads the Mac's `go`, and no mode checks, so the create reaches the app's EROFS) and five of the app's rules, built into its binary (resid/mutbin.py: the owner's chmod landing in the read-only share, write kept in its modes, no O_NOFOLLOW_ANY -- the outside file's words reached the guest through the held handle -- the host uid reported, refused at the share's root at leg 1, and group bits kept). Two of the app's rules, broken, stay green, because the guest refuses first: a read-only create and a read-only open for writing. Against the cebf236be scenario it gives run 12's words exactly, and green without the mode checks; resid/scendry-folders-9.out and -9-old.out, SCENDRY-FOLDERS DONE bad=0. In a guest under HVF (runs 9 to 12, 2026-11-14) legs 1 to 4
were green with the app, and in run 12 leg 5 too: ELOOP through the held handle, and the walk
record. In run 13 (cef0afa25) every leg was green, twice; each of the five app mutants and the
`noremote` control turned it red at its own leg, and ro-create stayed green, as the guest
refuses first.

## Seams

- [[sub-mac-line]]: the guest's end, the framing (`macline`, built by both ends), and
  `ls-mac-line`.
- [[sub-libthyla-rs]]: `ninep`, the codec the server speaks. The creating and naming half of
  9P2000.L landed in it for this server.
- [[sub-macrunner-app]]: the window. `main.rs` parses the line's arguments and starts the line.
- The shares are the window's to choose: its Folders menu, what it keeps for the next run, and
  `--share` ([[sub-macrunner-app]]).

## Caveats

- Guest and host locks do not meet. The table arbitrates the guest's owners, and it does not see
  a host process locking the same file through fcntl.
- A stop does not wait for a request that has passed the gate. One that is with the Mac at that moment
  is carried out.
- A link the guest creates is stored as written. The app never follows one, but a program on the
  Mac that follows it reaches wherever it points.
- After a rename, other sessions' fids keep the old path, as they do after a rename on the Mac.
  They read ENOENT until walked again.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)
