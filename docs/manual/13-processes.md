# Processes and memory

Thylacine reports its processes and their memory through three text files and
two commands. `/ctl/procs` lists the processes in one snapshot, one line each,
as many as fit in 4 KiB.
`/proc/<pid>/status` describes one process, including its memory footprint.
`/ctl/memory` reports the machine's pages and the user pool. `ps` prints the
process list as a table, and `prowl` shows the processes, the CPUs and the pool
live and lets the operator act on a process. `/proc` can also be listed like any
directory: it holds one directory per process, and each process's directory
holds a `thread` directory with one directory per thread, where a single thread
of a program that runs many can be examined.

Memory is counted in pages of 4 KiB. A process's charge is the sum of the
anonymous pages it holds, the file pages it maps, the index pages of its
page map, and its page tables. The user pool bounds the charge of every user
process together. A process whose charge would take the pool past its size
receives an allocation failure, and the kernel's own memory is never at risk.

Shared memory is charged to the process that created it. A Linux program's
`MAP_SHARED` anonymous memory is shared with the children it forks, and every
page of it that any of them touches is charged to the creator. Each other
process sharing it is charged one page for each of those pages it maps. The
pages stay, and stay charged, while any process maps any part of that memory:
unmapping part of it frees nothing. A process that touches a new page when the
creator's charge is at its limit is stopped with an allocation failure. When
the creator exits or runs `exec`, the next process to touch a new page of that
memory takes over the whole charge.

Memory that other processes lend to a process, such as the pixels of its windows,
is counted apart from its charge and may be as large as its budget. A process
started with a small budget can therefore be refused a window.

## In Practice

### Start a program

Type its name at the `ut` prompt, with a space and `&` after it to run it in the
background. When the program cannot start, `ut` prints one line with the name and
the reason:

```text
ut: nosuch: no such file or namespace entry
```

`$status` is then 127 and `$errstr` holds the reason in the form a script can
test. Check the spelling of the name: `ut` looks for a name without a `/` in
`/bin`, `/goroot/bin`, `/clade/bin`, `/webkit/bin`, `/viv/bin` and `/viv/abin`,
in that order, and for a name with a `/` only where it points. When the program
was to read or write a file with `<` or `>` and that file cannot be opened, the
line names the file and the reason, the program does not run, and `$status` is 1:

```text
ut: > /lib/notes: open failed: permission denied
```

### Know that the output was written

A tool that cannot write its output, for example to a disk that is full, prints
`write error` after its own name and fails:

```text
date: write error
```

`$status` is then 1, or 2 after `cmp` and `grep` and 125 after `env`. What
follows an `&&` does not run. `cp`, `mv`, `rm` and `mkdir` with `-v` finish their
work first. `ut` prints the line itself, `ut: write error: no space left`, for
the output of a script and for a command that ended before `ut` closed the file.

When the reader of a pipe ends early, as `head` does in `yes | head`, the tool
before it ends without a message and has not failed. `nc` and `con` also send
what they read. If the reader leaves before they have sent all of it, they print
`the reader left before all input was sent` and `$status` is 1. They print
`the connection broke off`, with the same status, when the other side resets the
connection. What it had sent before is still printed.

### End the input of a command

A command that reads the terminal, such as `cat` without a file, goes on reading
until its input ends. Press Ctrl-D on an empty line to end it. After text on the
line, Ctrl-D gives the command that text without a newline, and a second Ctrl-D
ends the input.

At the prompt of `ut`, Ctrl-D on an empty line ends the shell. A Ctrl-D typed while
a command runs that does not read it is dropped and does not reach the prompt.

Full-screen programs receive Ctrl-D as a key.

### Stop a job and continue it

Press Ctrl-Z to stop the program in the foreground. `ut` prints the job's number
and returns to the prompt:

```text
[1]+  Stopped  cat
```

Run `fg` to continue the job in the foreground, or `bg` to continue it in the
background. Both take a job number, as in `fg %1`, and choose the newest job
without one. `jobs` lists the jobs with their state.

A program started with `&` that reads the terminal is stopped at the read, so
that it takes none of the text typed at the prompt. Its line is printed before
the next prompt that follows a command:

```text
[1]+  Stopped (tty input)  cat
```

Run `fg` and type the input. A full-screen program such as `prowl` that was
started with `&` is stopped at the first key typed at the prompt, and `fg` gives
it the screen and the keys.

`wait` returns when each job it waits for has
finished or is stopped, and `$status` is then 149 for a job stopped at a read of
the terminal, and 148 for one stopped with Ctrl-Z.

`kill %1` ends a stopped job too. It asks the job to end and continues it.

A shell on the serial console has no job control. Ctrl-Z stops nothing there, and
the input of a program started with `&` is empty.

### List the processes

Run `ps`. It prints one row per process:

```text
PID  PPID  NAME  STATE  THR  PAGES  TBL  KIDS  CPU
```

`PAGES` is the process's charge and `TBL` the page tables inside that charge.
`KIDS` counts its live children. `CPU` is the time it has spent on a CPU, in
milliseconds under ten seconds and in seconds above. Another user's process
shows `-` under `CPU`, unless the operator holds `CAP_HOSTOWNER`. `STATE` is `ALIVE`,
`STOPPED`, `ZOMBIE` or `INVALID`; a process stopped by job control, as after
Ctrl-Z, is `STOPPED`. `NAME` is the last component of the path the program was
started from, and shows `?` in place of a space or of any byte outside
printable ASCII; a character stored as several bytes shows as several `?`.

`ps` lists every process its user may see, however many there are, in
increasing order of process ID; a user running as `none` sees only its own
process. For a script, `ps --color=never --beacon=never` prints the
plain table: the header and the columns of `/ctl/procs`, with `CPU_NS` in
nanoseconds. When a process's status cannot be read, `ps` prints the error and
exits with status 1 without printing a table.

### Watch the system live

Run `prowl`. The first row names the process count and the CPU count; the second
row shows one bar per CPU; the third row is the memory meter, filled to what is
taken of the pool, with that count and the pool's in pages, the pages that caches
would give back, and the free physical pages beside it. The table below lists the processes with their CPU share, their
charge under `MEM(pg)`, their page tables under `TBL`, their threads and their
state. An operator who holds neither `CAP_HOSTOWNER` nor the system's own
identity sees each CPU bar drawn in dashes and another user's CPU share as `-`;
the operator's own processes show their share as usual.

The arrow keys, Page Up, Page Down, Home and End move the cursor. `d` opens and
closes the detail pane. `t` switches between the flat list and the process tree.
`s` cycles the sort through CPU, process ID, memory and name. `r` or the space
bar refreshes. `z` stops the selected process and `c` continues it. `k` kills it
after a confirmation, and Escape cancels that confirmation. Otherwise `q` or
Escape quits, and anything typed after it goes to the shell.

The detail pane's first line is the selected process's footprint: its charge,
the page tables and file pages inside it, its peak charge and its budget. Below
it, one row per thread shows the scheduler's view of that process. The thread
rows appear for the operator's own processes, and for every process when the
operator holds `CAP_HOSTOWNER`; otherwise the pane reports that view as
unavailable. The footprint line is shown for every process.

### Read one process's footprint

Read the process's status file:

```sh
cat /proc/<pid>/status
```

It reports `name`, `pid`, `state` (the word `ps` shows under `STATE`),
`threads`, `threadcap` (the most threads the
process may run at once), `cpu_ns`, `ppid`, the owning `principal` and `gid`,
then the memory lines: `pages` (the charge), `tables`,
`file`, `children`, `peak` and `budget`. A zombie holds no memory, so its charge
reads 0; it keeps the `peak` of the memory it had last (an exec begins anew), and adds an `exit` line with its exit status, and a process that died of a fault or a
note adds a `signal` line with the number of the signal it died of. Every
process's status file is readable by everyone, but `cpu_ns` reads `-` to anyone
other than the process's owner and the holders of `CAP_HOSTOWNER`.

### Browse /proc

```sh
ls /proc
ls /proc/<pid>
```

`ls /proc` lists one directory per process, named by its process ID, in
increasing order. An operator running as `none` sees only its own process.
`ls /proc/<pid>` lists the process's files, `status`, `ctl`, `maps` and the
rest, and its `thread` directory.

### Look at one thread

To find out where a thread of a program is waiting, list the program's threads
and read that thread's kernel stack:

```sh
ls /proc/<pid>/thread
cat /proc/<pid>/thread/<tid>/kstack
```

The listing names each live thread by its thread ID, in increasing order. The
main thread's ID is the process ID. `kstack` prints where the thread is inside
the kernel, one line per frame with the innermost first: each line names a
function and the offset into it, such as `#0  sched+0x1c4`, so a thread blocked
in a system call shows the path from that call down to the wait. A thread that
is on a CPU at the moment of the read prints `#0  <running>`; read it again to
catch it waiting. The process need not be stopped, and the read does not
disturb it. A holder of `CAP_DEBUG` or `CAP_HOSTOWNER` also sees each frame's
address.

The thread listing is open to the process's owner, to holders of
`CAP_HOSTOWNER`, and to a holder of `CAP_DEBUG` for any process it could debug,
which excludes a process that has made itself untraceable. Anyone else is
refused with `permission denied`, and a thread directory they name answers
`no such file or namespace entry`, as a thread that does not exist answers
everyone. Reading `kstack` needs the authority to debug the process: its owner,
while holding every capability the process holds, or a holder of `CAP_DEBUG` or
`CAP_HOSTOWNER`. An owner's authority also ends at its memory account: the
process must be charged to the same account as the program that asks, or to one
below it. Each login has an account of its own, so a program of one login cannot
debug a program of another. No one may read the stack of a process that has made itself
untraceable, such as the login session. A thread that exits leaves the listing,
and a `kstack` opened before it exited then fails with `I/O error`.

Each thread directory also holds `regs`, `fpregs` and `kregs`, the thread's
registers. They answer only while a debugger holds the process stopped, and are
described under Technical Details.

### Read the pool

```sh
cat /ctl/memory
```

`total` is the machine's pages. `free` is the pages the physical allocator holds
now. `reserved` is the pages taken before the allocator opened, for the kernel's
image and boot structures. `reserve` is the share kept for the kernel and its
services. `pool` is the rest, the pages every user process may hold together.
`charged` is what they hold now, and with it the pages of `left` below that came out
of the pool, which nobody gets again. `spare` is the part of `charged` that a cache
holds and gives back when a program asks for memory: file pages that sessions have
read, and the pages of program images that no process maps. The headroom is `pool`
minus `charged` plus `spare`.

`ledger` is the same pages as the memory accounts count them, and it reads the same as
`charged` unless pages are being allocated or freed at that moment. `unpaired` counts the
times an account's charges and refunds failed to match, and it should stay at 0. Neither
figure changes what a process may hold. What an account may hold is limited only if the
program that made it has set a limit. `overrefund` counts
the times a process's own page, mapping or page-table count was refunded more than it
held. Such a count stops at 0 rather than going below it, and `overrefund` should read 0
too.

On some boards the devices reach only a part of the memory. The kernel keeps 64 MiB of that
part for the buffers of drivers, and `/ctl/memory` ends with three more lines. `devices` is
the pages kept. `given` is the pages handed to drivers since the machine started. `left` is
the pages whose holder is gone and that the kernel will not hand out again, because a device
may still use them.

Once a driver has learned where a buffer lies, the kernel never hands its pages to a second
driver, because it cannot stop such a device. A driver that is restarted therefore takes new pages each time. A driver that finds
no room receives `ENOMEM`, and restarting the machine makes the whole region free again.
When a driver ends, the console names it and the size it leaves behind.

On a machine without such a region the three lines appear only after a driver whose device the
kernel cannot stop has learned where a buffer lies. `devices` then reads 0, and `given` counts
the pages of all such buffers, those in use and those left behind. Once `given` reaches 16384
pages, the kernel tells such a driver no further address and answers `ENOMEM`.

### Judge the headroom

A process's `budget` defaults to the pool, so the pool's headroom is the limit
for every process at once. When a process's charge would take the pool past its size, the
kernel first reclaims the `spare` pages and
then refuses: a program that asked for memory receives `ENOMEM`, and a program
that touched a page it had reserved is terminated with a fault note. The kernel
and its services are charged but not refused, with one exception: a graphics buffer that
the display's service makes for a program is refused as the program's own memory would be.

A native program's heap asks for memory before it hands it out, so at exhaustion
the program's request is refused. Most programs then stop with a message that
names the size they asked for, and exit with status 1; a program that is written
for it goes on. A page that is not the heap's, such as the next page of a
growing stack, is charged when the program first touches it, and so is all
memory of a program ported from another system. At such a page the program is
terminated. The process terminated is the one whose touch found the pool full,
which need not be the process that filled it, because the kernel does not choose
which process to end. Its parent sees exit status 1, and the console line that
reports the fault gives its process ID.

## Technical Details

The pool is the memory that is free when the first process starts, less the
reserve. The reserve is an eighth of the machine's memory, never less than
256 MiB and never more than half of what is free. A machine with 2 GiB has a
reserve of 65536 pages and a pool of about 420000 pages. The size of the pool
depends on the size of the system's image, which stays in memory.

Every process's budget defaults to the whole pool. Processes of the kernel's own
principal are charged but never refused. Before refusing an allocation the pool
reclaims its spare pages: those of cached file images that no process maps, and
then the file pages that sessions have cached.

Each thread costs the pool 5 pages (20 KiB) for its kernel stack and its record,
charged when the thread is created and returned when it is freed. A process may
run 4096 threads at once (its `threadcap`), or as many as the pool can hold on a
machine where that is fewer, and a child inherits its parent's limit. A thread
past the limit is refused with `EAGAIN`, and one the pool cannot hold with
`ENOMEM`. Processes of the kernel's own principal have no thread limit.

A process refers to each open file, pipe, connection and shared memory object
through a handle, which a program built for POSIX sees as a file descriptor. A
process may hold 4096 handles at once, and a process of the kernel's own
principal 16384. A program written for Linux may hold 1024, the highest number
of descriptors that its `select` can describe. A call that would make a handle
past the limit is refused with `EMFILE`, and the handles already held stay
usable. The table of handles grows by 128 at a time and keeps its size until the
process exits. The first 768 are part of the cost of every process. Each further
128 take one page from the pool, and a page that the pool cannot supply is
refused with `ENOMEM`.

A new process joins the process group of the process that started it. A ported C
program can name another one with the `posix_spawn` attribute
`POSIX_SPAWN_SETPGROUP`: 0 gives the child a group of its own, and any other
number a group that a process in the same session is already in. A group with
nobody in it makes `posix_spawn` fail with `EPERM`. A child outside the
terminal's foreground group does not receive Ctrl-C or Ctrl-Z, and `kill` and
`killpg` refuse a process group with `EPERM`, so the program ends such a child by
its process ID. A read of the terminal by such a child stops its whole group with
the note `tty:ttin`, which is `SIGTTIN` to a ported program. When the program
handles the note, the read fails with `EINTR`. When it ignores or blocks the note,
or no process is left in the session to continue the group, the read fails with
`EIO` and nothing stops. `POSIX_SPAWN_SETSID` makes `posix_spawn` fail with `ENOSYS`, and
`POSIX_SPAWN_SETSIGMASK` has no effect: a new process starts with no signal
blocked.

Page tables are charged to the address space when they are installed and
reclaimed when they empty. A file page is charged to each process that maps it.
The page map's index pages are charged with the pages they index. `peak` only
rises until the program is replaced by an exec, and a zombie reports the last one.

A program's main stack is 8 MiB, reserved when the program starts and committed
a page at a time as it is touched; the `stack` row of `/proc/<pid>/maps` shows
it. A thread's stack carries a guard below it that no write can reach, so an
overflow ends the process instead of corrupting memory. Memory a program gives
back -- an allocation the C library returns to the system, a range the program
says it no longer needs -- leaves its `pages` figure at once. A native
program's heap gives memory back in two ways: a block of 256 KiB or more has a
reservation of its own and leaves when it is freed, and smaller freed blocks are
returned once the free space at the top of the heap passes 2 MiB. Freed small
blocks that lie below a block still in use stay charged, and the program's later
allocations reuse them.

`/ctl/procs` is one snapshot taken under the process-table lock. It holds
4 KiB, some fifty to sixty processes. When a process does not fit, the table
stops after the last whole row and ends with this line:

```text
(cut: more processes than the table holds; /proc lists them all)
```

A table that does not end with that line holds every process the reader may
see. The first read of each open takes the snapshot, and every later read of
that open reads on through the same snapshot, so a program that reads a few
bytes at a time reads one whole table, as `cat` does, and the read after its
last byte finds the end of the file. A process handed an open `/ctl/procs`, or
one that inherits it, reads the snapshot taken by the open's first read, with
the rows and figures that reader was allowed, whichever process made it. `ps` and
`prowl` take their rows from `/proc`: they list the directory, which has no
such limit, and read each process's status file, so they show every process on
a system of any size. Their rows are read one after another. Each row describes
its process at one instant, a process that lives through the whole listing
appears exactly once, and a process that starts or exits during the listing
may be absent. When the set cannot be read, `prowl` shows an empty table and
the error on its status line.

A process's name is recorded when the program starts, from the last component
of its path, and holds at most 31 characters. A space and every byte
outside printable ASCII are recorded as `?`, so a file name cannot add a line
to a status file, a column to the process table, or a control sequence to the
terminal that prints it.

`/ctl/procs`, `/ctl/memory` and `/proc/<pid>/status` are readable by
every process. `/proc/<pid>/sched` and `/proc/<pid>/account` are readable by the process's
owner and by holders of `CAP_HOSTOWNER`.

`/ctl/kstack` is readable by holders of `CAP_HOSTOWNER`. For each process it
shows the deepest any of its kernel stacks has ever run, in bytes, and the
thread that ran it, and it ends with `peak:`, the deepest on the system. When
a process does not fit the table, the rows end with
`(cut: more processes than the table holds)` and the peak still covers the
processes left out. The file examines a bounded amount of the system in one
read. Past that it stops and says
`(scan budget exhausted -- rows above are partial and peak is a LOWER BOUND)`.

`/proc/<pid>/account` shows the memory account the process is charged to, in bytes: each
class's use and limit, the room left and the class that is tightest. A login session has an
account of its own, and the services started at boot share another, so it shows what that
session or those services hold, and the room left before something fills.
It is for reading: a program that needs these figures asks the kernel with `SYS_ACCOUNT`.

A listing of `/proc` is generated from the process table as it is read, in
increasing ID order, with no snapshot kept between reads: each read continues
from the last ID it returned. A process or thread created during a long listing
appears if its ID is above that point, and one that ends is not listed again.
Process and thread IDs are drawn from one sequence and never reused, so a name,
once listed, never comes to name a different process or thread. The one
exception keeps the name with its process: when a thread other than the main
thread runs a new program, it becomes the main thread, takes the process ID as
its thread ID, and its old thread ID is retired.

The process-level debugging files `regs`, `fpregs` and `kregs` describe one
thread: the thread whose breakpoint or step stopped the process, else the main
thread. The files of the same names under `/proc/<pid>/thread/<tid>/` have the
same formats and name the thread outright, so a debugger can read every thread
of a stopped program, such as each thread a Go program runs its goroutines on.
`regs` holds the thread's saved user registers, `fpregs` its floating-point and
vector registers, and `kregs` its kernel-side registers. They answer only while
every thread of the process is stopped by its debugger, `regs` and `fpregs`
accept writes then, and each needs the authority to debug the process. `kstack`
needs no stop because it reads only a thread that is off the CPUs, waiting, so
its stack is not being changed under the read.

A debugger steps one thread by writing `step <tid>` to the process's `ctl`;
`step` alone steps the thread that stopped the process, else the main thread.
The stepped thread runs one instruction, the process stops again, and the
process-level files then describe that thread. The process's other threads run
as well until it stops; only the named thread is held to one instruction. A
breakpoint at the stepped thread's position is lifted for that thread alone, so
no other thread can run past it unseen. There is no per-thread `ctl`. The open `ctl` file of the
debugger that attached is what owns the debugging session, and a second control
file could not show that it belongs to the same debugger, so stopping and
starting apply to the whole process and a single thread is chosen only by the
`step` operand.

The thread listing and the walk to a thread directory share a gate because the
set of thread IDs is what the gate protects: a walk that answered for any ID
would disclose the set one guess at a time. The gate is the one on
`/proc/<pid>/sched`, which already lists every thread, widened to debuggers, so
a holder of `CAP_DEBUG` can reach the files it is entitled to read. Passing the
gate grants only the names; each file keeps its own check.

A process's CPU time is shown only to its owner and to holders of
`CAP_HOSTOWNER`; other readers see `-` in `/ctl/procs` and in the status file.
The counters in `/ctl/cpu` and `/ctl/sched` that move whenever any process runs
(each CPU's idle time, context switches and interrupts, the runnable count and
the park counts) are shown only to the system's own processes and to holders of
`CAP_HOSTOWNER`. The CPU count, the capacity, cache-line and processor-ID
columns and the count of processes created are shown to everyone. The counters
are withheld because each one moves with every key typed at a password prompt:
a reader that watched them could learn a password's length and the rhythm of
its keys. A Linux program in a vivarium that reads `/proc/stat` finds every
CPU time as zero and no interrupt or context-switch totals.

Halcyon seals each terminal host when starting a tile. The host parses terminal
output and owns the terminal's master connection. Its seal prevents debugger
attachment and memory extraction, including by a process with administrative
capabilities. Programs started inside the terminal do not inherit that seal;
their usual debugging permissions still apply. Process listings remain available.

A program built with the C library can load a shared library while it runs.
The library loader is `/lib/libc.so`, and a library named without a directory
is looked for in the directories the program names and then in `/lib`. The
loader does not read `LD_LIBRARY_PATH` or `LD_PRELOAD`, so neither variable
changes which library a program loads. On Linux the loader ignores these two
variables only when a program gains privilege as it starts. A Thylacine
process gains authority after it starts, when it asks for elevation, and by
then a library chosen through the environment would already be running inside
it. A program linked statically has no loader, and it does read the locale,
message-catalogue and time-zone variables (`MUSL_LOCPATH`, `NLSPATH`, a file
named by `TZ`). A dynamically loaded program ignores those as well, because
the C library applies one setting to all of them.
