# Compositor supervision: restarting tapestryd without ending the session

Status: RATIFIED by the operator, 2026-12-15
(`dec-2026-12-15-compositor-supervision`). Vote M86 (the second half of vote
M74) chose the direction: warden supervises tapestryd under
the driver restart policy, the kernel's seat designation binds the new
incarnation, Lictor re-attaches, halcyond reconnects and re-creates its tiles
instead of exiting, and applications lose their surfaces and reconnect. This
document turns that direction into a contract. Votes M92 and M93 settled the
two points M86 left open (section 9), and vote M94 ratified the whole. Votes
M98 to M106 settled the client's "compositor gone" signal, the session's
layout, its seat lane, its terminals' bindings, what the kernel's reaper leaves
in a Vulkan client's mappings, the SDL backend, and the `/dev/tapestry` mount,
during implementation (section 10). Nothing here changes the kernel ABI.

## 1. What happens today

Facts read at aux-3-mac-trust bc5676ffd.

- **Warden starts the compositor once.** `start_compositor`
  (usr/warden/src/main.rs:696-720) spawns `/bin/tapestryd` with a DMA-only
  allowance, `T_CAP_HW_CREATE | T_CAP_CSPRNG_READ` and
  `T_SPAWN_PERM_MAY_POST_SERVICE | T_SPAWN_PERM_SEAT_CLIENT`, waits for `READY`,
  and returns. Its `Child` is dropped un-waited (:851-870). `supervise`
  (:645-691) restarts only a driver that exits during bring-up: `next_step`
  settles a served driver as `Up` and never restarts it
  (usr/lib/libdriver/src/supervise.rs:111-113).
- **Warden exits after the bind phase**, and joey waits for that exit
  (usr/joey/joey.c:8620-8628). So nothing that could restart the compositor is
  alive once the boot has finished binding.
- **The kernel already frees the client slot.** At the zombie chokepoint a dead
  compositor clears `g_seat.client`, failing the seat first if it died during
  an episode (kernel/proc.c:4669-4672). `proc_set_seat_client`
  (kernel/proc.c:3263-3274) designates a new incarnation only while a service
  holds the seat, no client is designated and the seat is NORMAL. Only a
  console-attached process or the seat manager may confer the role
  (kernel/syscall.c:10358-10359), and joey makes warden the seat manager
  (usr/joey/joey.c:8606). A refused designation leaves the child roleless
  (kernel/syscall.c:10418-10426).
- **Lictor refuses every second incarnation.** It admits a compositor peer only
  if the kernel names it as the designated client and `bind_owner` accepts its
  stripes (usr/lictor/src/main.rs:196-206). `bind_owner`
  (usr/lictor/src/backend/device.rs:208-211) refuses any owner other than the
  first one, and nothing resets it. The dead owner's GPU resources, contexts,
  host-ring mappings and imported backings stay in Lictor's tables. Each
  backing is held by a `Pin`, a kernel DMA handle that keeps the pages alive
  after the compositor exits (usr/lictor/src/backend/import.rs:1-29), so
  nothing is freed under the device, but nothing is ever released.
- **Every client exits.** halcyond's session ends on "compositor gone"
  (usr/halcyond/src/session.rs:2433-2437, :3090-3094, and after repeated present
  failures, :2305-2312). Its teardown hangs up and kills every tile's program
  (:3238-3257). The console renderer exits the same way (aurora,
  usr/aurora/src/main.rs:688, :696, :927; halcyond's renderer mode,
  usr/halcyond/src/main.rs:1402-1464, :1855), and joey does not respawn it
  (usr/joey/joey.c:126-133 lists it among the daemons it records but never
  waits for). The demo and gallery clients exit too.

The result: a compositor crash leaves the screen dark until the next boot, logs
the user out and kills every program in their session. The serial console and
the secure attention key still work, because Lictor is alive.

## 2. Prior art

- **Plan 9.** rio is the file server for its windows' `/dev/cons`, `/dev/mouse`
  and `wctl`. When rio dies those files vanish, each window's programs read
  end-of-file and exit, and the user starts rio again. Nothing re-attaches. The
  Plan 9 answer to a lost server is reconnection by the client, as `aan(8)` does
  for a network connection.
- **Windows.** Desktop Window Manager restarts after a crash, and the session
  ends if it keeps crashing ("Your session was logged off because DWM crashed").
- **KDE Plasma 6.** `kwin_wayland_wrapper` holds the Wayland socket and restarts
  `kwin_wayland`. Qt 6.6 clients reconnect and re-create their windows; clients
  without that support (Electron, toolkits other than Qt) still die.
- **Arcan.** Every client must be able to renegotiate its allocations on a RESET
  or MIGRATE event. A client can be given a fallback connection point to
  resume on if the server crashes.
- **macOS and GNOME.** A WindowServer or gnome-shell crash under Wayland ends
  the session.

The contract below is the KDE and Arcan shape: the server is restarted by a
supervisor that outlives it, and clients reconnect. It differs from KDE in one
respect that matters here: the session manager, halcyond, holds the user's
programs and terminal contents itself, so a compositor crash costs pixels, not
work.

## 3. The supervisor: warden stays resident

Warden is the only process that can confer `SEAT_CLIENT` (it is the seat
manager) and the only holder of the grant the compositor's allowance is cut
from. The no-child rule for narrowed drivers (GRAPHICAL-SAK-OWNERSHIP,
"Ownership and interfaces") rules out Lictor as the parent. So warden supervises
the compositor itself, and stays alive to do so.

- **Readiness instead of exit.** Warden prints `READY` on its stdout once the
  bind phase is complete, or exits 1 for a structural failure as it does today.
  joey reads that line from a pipe, the handshake warden itself uses with its
  drivers (`await_readiness`; joey has none today), and records warden among
  the daemons it never waits for. A boot whose manifests start no compositor
  lets warden exit 0 after binding, unless it keeps a driver (next item); then
  the line is `STAYING`, so that joey does not wait for a display. Behind the word stand the
  names of the services that come back under their own (`READY netd`;
  NET-SUPERVISION-DESIGN.md section 3).
- **Drivers it keeps too.** A standing driver that serves no name
  (`serves = "none"`: power-key) is started again under the same budget. Nobody
  holds a connection to it, so a new process mends everything its death broke.
  A service with a name is kept only where its manifest says that whoever
  mounted the name opens it again (`clients = reopen`: netd,
  NET-SUPERVISION-DESIGN.md); what the clients of any other hold died with it.
  Warden exits when it keeps nothing any longer.
- **One loop for all that is kept.** Each has a back-off and a readiness wait of
  its own, and an exit is reaped whatever another waits for, so the keeper's
  horizon (section 10) holds for each alone. While all of them run, warden sleeps
  in its wait for a child.
- **The keeper loop.** After the bind phase warden waits for the compositor's
  exit and restarts it as it was started, under the driver policy
  (`RESTART_LIMIT`, `BACKOFF_BASE_MS`, `BACKOFF_MAX_MS` in libdriver), except
  that an incarnation which has served 60 s clears the count (vote M92): a
  crash loop still gives up within seconds, and crashes far apart never use up
  the boot's budget. Each restart recomputes the descriptor and allowance from
  the grant, as a driver restart already does. A compositor that exits 0 is
  not restarted.
- **A start the seat could not designate.** The kernel designates the new
  incarnation only when the seat is NORMAL with no client. A compositor that
  died during a trusted episode leaves the seat FAILED until Lictor has shown
  its failure notice and restored it. A tapestryd that Lictor refuses exits with
  a distinguished status. The keeper retries it on the same backoff without
  counting it as a crash, for at most 30 s, and counts it once if that passes.
- **A restart of the pair, and Vulkan (vote M118, 2026-12-22).** Before the first
  readiness warden restarts Lictor too: when Lictor crashes in its bring-up, or
  when the compositor started beside it ends before it is ready. A device reset
  does not take mapped host memory out of QEMU's window (READ in 10.0.11:
  `virtio_gpu_gl_reset` drops the resources and leaves their regions), so the
  next Lictor's first mapping of the same resource id ends the VM (MEASURED).
  Warden therefore tells a restarted Lictor so (`RESTARTED_ARG`), and it leaves
  the window alone and offers no Venus capset until the machine restarts. (Warden's
  count of restarts carries this, and QEMU's regions outlive a reset of the guest, so a
  `reboot` that keeps QEMU running must carry it over.) OpenGL
  and the desktop go on. Lictor cannot ask the device what was left, and warden
  does not know, so every such restart counts, also one that left nothing. A
  compositor restarted by the keeper is not concerned: its Lictor lives, and
  unmaps what the dead one had (section 4).
- **Giving up.** When the budget is spent, warden logs the give-up and stops.
  The display stays Lictor's (section 4), the secure attention key and the
  serial console keep working, and a reboot is the recovery.
- **Warden's own death** leaves a running compositor unsupervised, as today.
  Nothing restarts warden.

## 4. Lictor: retire the dead incarnation, then admit the next

- **Detect the death from the kernel, not from a socket.** When the owner's
  last connection hangs up, Lictor asks the kernel for the designated client.
  If the kernel no longer names the owner's pid and stripes, the incarnation is
  dead. A connection that closes while its compositor lives is only a closed
  connection.
- **Retire everything the old owner held**, in device order: take scanout 0
  off the old presentation, wait for the old owner's outstanding fences, then
  detach and unreference its resources, destroy its contexts, release its
  host-ring mappings and drop its `Pin`s. A `Pin` is dropped only after the
  device can no longer touch the pages, as it is today for a single retire.
  Then reset `owner` to 0.
- **What will not end is set aside (vote M108, 2026-12-21).** A program may still
  map a host ring, the device may refuse a free, and a chain that hangs keeps what
  it can reach. None of that keeps the display from the next compositor. When only
  mapped rings are left, or nothing has changed for a second, Lictor says `set
  aside M of the gone compositor's N objects` and resets the owner. What is set
  aside keeps its ids and its pins under the dead compositor's name: no later one
  can name it, and none takes its ids. It goes on ending by itself. Once a second
  the serve loop looks at what is set aside: a ring is released once no program
  maps it, a context is destroyed once the chain that held it has ended, and an owed
  free is paid once no chain can reach its resource. What the device itself refused
  is not asked again, and keeps its id until the machine restarts.
- **What still keeps the next compositor out.** Two things may keep it out for good:
  a dead engine, and a display that may still show the dead one's frame. Two only
  delay it. A chain on the device ends or is abandoned within 30 s; what was parked
  behind it the device never saw, and is let go when the gap begins. A device that
  answers late is waited for, but its late answer counts, so nothing the gap needs is
  asked again and again; and after 30 s the retire sets aside whatever it has not got
  to yet. Only a free is sent again after a late answer: it becomes a debt, paid beside
  the retire and not by it.
- **The next compositor is told where to start its ids.** It would otherwise count
  from the same numbers as the last one and ask for one that is set aside. It is
  told at its first request, for resources, for device contexts and for the public
  context ids its clients know. The last matter most: Lictor knows a chain by that
  id, so a new context with the id of a hung chain would take the chain's late end
  for its own, and its readbacks would wait for a chain that is not its.
- **What the glass shows in the gap.** Lictor paints the same neutral field
  its trusted screen uses until the next incarnation presents. It does not keep
  showing the dead compositor's last frame, which would look like a hang. The
  pointer goes too: its plane lies over the field, and only a compositor moves
  it.
- **Admission while a retire is in progress.** A peer the kernel names as the
  designated client is held in the first 2 s of the gap and admitted when the retire
  completes. A retire that takes longer refuses it, and warden tries again without
  counting it (section 3). A held compositor could not answer the secure attention
  key, and the kernel would name it all that while. A peer the kernel does not name
  is refused as today.
- **Episodes.** A compositor that dies during an episode fails the seat in the
  kernel. Lictor's existing failure path (notice, keys up, restore) runs before
  the retire, and the new incarnation can be designated only after RESTORED.
- **An episode with no compositor (vote M109, 2026-12-21).** An episode begins only
  once the compositor acknowledges that the clipboard's work is cancelled
  (HALCYON-INTERACTION-SEAT-REVIEW option A). While none lives, Lictor counts the
  cancellation as done when the kernel names no living compositor and Lictor holds
  no connection of one. The kernel designates another only once the seat is normal
  again, so none can come before the episode is over. This gives up one thing. The
  clipboard's work is done by each session's broker, in halcyond, which lives on, and
  with the compositor dead no one collects its acknowledgement. A copy the broker
  had taken from its ring at that moment is still published; no key and no secret
  passes there. While a compositor lives the strict rule stands: one that does not
  answer fails the episode at the kernel's five seconds. So does a chord that meets a
  new compositor before Lictor has admitted it, or one whose start Lictor refuses
  just then, and the key works again once that start has ended. The episode returns
  to a blank output, or to the dead compositor's last frame if the gap had not yet
  taken it off; the next passes show the neutral field.
- These changes are Lictor code. They carry a docs/handoffs note for Astra.

## 5. tapestryd

tapestryd needs no new mechanism. The new incarnation posts `/srv/tapestry` and
`/srv/warp` again; a name whose poster has exited can be posted again
(kernel/devsrv.c:387). It gains the distinguished exit status of section 3 for
a refused admission.

It starts its ids where Lictor says (section 4). With nothing set aside they are
the usual ones. Otherwise its resource and public context ids start past what is
set aside, and its device contexts, which have fixed ids, all move up by the same
multiple of 0x1000; it says so in one line.

## 6. Clients: "compositor gone", then reconnect

TAPESTRY.md F4 already states the client contract: the event, weave and present
paths answer "compositor gone", and the client re-attaches and re-creates its
surfaces. Its mechanism paragraph predates Lictor (the GPU resource no longer
dies with tapestryd; Lictor retires it, section 4), and is superseded by this
document. The client contract is kept.

- **libtapestry gains re-attach.** On `TapError::Gone` (vote M98) a client
  drops every surface and mapping of the old connection, then reconnects to
  `/srv/tapestry` with a bounded retry and re-creates its surfaces. `Gone` is
  the kernel's device-gone completion on the ring's reads (the session's
  server end vanished; MENAGERIE.md section 10); `Closed` keeps meaning that
  the compositor retired one surface. The retry waits out the keeper's
  horizon (section 10). The old weave mappings must
  be gone before the kernel's orphan reaper reclaims them, 2 s after the
  compositor's death (`WEFT_REAP_GRACE_NS`, kernel/include/thylacine/weft.h);
  a client that touches one after that takes `snare:segv`, as the R2-F3 contract
  says.
- **halcyond's session** keeps running. Its tiles' programs, transcripts,
  scrollback and theme are its own state and are kept, and so is its copy of
  the layout (vote M99, section 10). While
  disconnected it keeps draining every tile's output into the transcript, so no
  program blocks on a full pipe. On reconnect it declares the session again,
  says its theme, scale and motion, rebuilds the layout with one surface per
  tile, and repaints everything from its state. No restart ends a program. Its seat lane and inline-media
  service survive the gap (vote M100, section 10), and its terminals bind
  afresh to the new compositor (vote M101, section 10). It logs out only if
  the compositor does not come back within the supervisor's give-up bound.
- **The console renderer** (aurora, or halcyond in renderer mode) re-attaches
  the same way, so the login screen comes back. Its first connect waits as long,
  because joey may start it while the keeper brings a compositor back.
- **joey's boot check** of the compositor's tree is made again for up to 10 s
  while warden is resident. If no compositor has answered by then, joey says so
  and starts the renderer all the same. Without a resident warden an absent
  service still means a machine with no display, and the renderer is skipped.
- **Other applications** (gallery, the demos, the media viewers) re-attach
  through the same libtapestry path. A Vulkan client on `/srv/warp` loses its
  device (`VK_ERROR_DEVICE_LOST`) and must create a new one; its mapped device
  memory stays mapped, as Vulkan requires (vote M102, section 10). SDL
  applications re-attach inside the SDL backend (vote M103, section 10).
- **`/dev/tapestry`** belongs to each login (votes M104 to M106, section 10). A
  mount names one compositor and dies with it, so shells already running keep a
  dead one. halcyond mounts the new compositor in its own namespace once it has
  re-attached, for the terminals opened after that, and a new login mounts its
  own. Tools that must work in any shell open `/srv/tapestry` themselves.
- **Placement and input.** Window placement, focus and keyboard state are the
  new compositor's; halcyond re-applies its layout. Keys held across the gap are
  treated as released.

## 7. What does not change

- Lictor's death still ends the seat for the boot
  (dec-2026-10-29-seat-service-death). This design restarts only the
  compositor.
- The designated compositor stays untrusted and confers nothing
  (kernel/syscall.c:10350-10354). I-27, I-34 and I-5 are unchanged: the keeper
  confers the same narrowed allowance from the same grant, and each incarnation
  is designated afresh by the kernel.
- No kernel ABI changes. The kernel's designation rules already allow a new
  incarnation once the old one is reaped. The one kernel change, zero pages
  where the orphan reaper takes a Vulkan client's mapping (vote M102), changes
  no syscall or format.

## 8. Verification

Each witness runs both ways (with its fix removed it must fail).

- A test lever kills tapestryd. The keeper restarts it, Lictor admits the new
  incarnation, a halcyond session survives, and a tile's program and its
  transcript are intact after the repaint. Without the keeper the screen stays
  dark; without the owner reset Lictor refuses the new peer.
- An object the device will not free is set aside, and the next compositor is
  admitted with ids past it (`ls-gpu-set-aside`: one free taken as refused, a login
  and a window under the second compositor, and nothing of the second one's set
  aside at its own death). A compositor that is not told its first ids asks for the
  one in use, and never shows a screen.
- A chain that ends after its compositor died is nobody's
  (`tools/warp/warp-set-aside-late.exp`, on a GL host): the next compositor's first
  client counts only the fences it issued. Without a seam context to start from it
  counts one more, and each of its waits returns a fence early.
- A ring a program still maps is set aside at once and given back later
  (`tools/warp/warp-ring-late.exp`, on a Venus host): Lictor's own look at what is set
  aside says so, with no new Vulkan client asking for a ring.
- A device that answers every command of the gap late (`ls-gpu-gap-late`, and
  `tools/warp/warp-gap-late.exp` on a GL host, where the retire has contexts and links):
  no command's late answer is taken twice, the gap ends, and the next compositor
  comes up. With no late answer kept, the field is uploaded again and again.
- After the retire, Lictor's object tables hold nothing of the old owner: it
  says `retired the gone compositor's N objects` on the console once they are
  empty. Without the retire the line never comes and no compositor is admitted.
- A peer that is not the designated client is still refused during and after a
  restart (`ls-gpu-sever`: an ordinary program knocks at `/srv/lictor` before,
  between and after, and Lictor says each refusal with the compositor the kernel
  names at that moment).
- A compositor killed during a trusted episode: the seat fails, Lictor restores
  it, and the next incarnation is designated only after RESTORED
  (`ls-graphical-sak-client-death`: the starts tried while the seat is failed are
  refused and not counted, the waiting request is granted nothing, and a second
  episode then opens and closes with the new compositor).
- A compositor that crashes in a loop: the keeper gives up within the budget,
  and the secure attention key still works (`ls-graphical-sak-no-compositor`: four
  deaths, the neutral field, then a request granted on the trusted screen).
- A compositor that dies under joey's boot check: the check passes on its
  successor and the console renderer comes up. A check made once skips the
  renderer, or gives the boot up. With no check made and no compositor there, the
  renderer says that it waits, and comes up on the next one (`ls-gpu-sever-away`).
- A layout comes back whole after a restart (`ls-halcyon-session-rebuild`), and a
  terminal no copy names is placed on the workspace shown without taking the focus from
  the one that had it.
- A client that keeps its old surface mapping past the grace takes
  `snare:segv`; halcyond and the console renderer never do. A Vulkan client's
  mapped device memory reads zeroes after the grace instead, and a client at
  its page budget takes `snare:segv` when it touches it (vote M102).
- After a restart, `/dev/tapestry/ctl` still fails in a shell that was already
  running, and answers in a terminal opened since and in a new login.
  `halcyon layout save` works in all three. Without halcyond's mount the new
  terminal's `ctl` fails; without newns's the new login's does.
- A login that has only read its mount does not hold off the clean-up of its
  empty panes: when a restore tool on a text login exits, the panes it left
  empty close at once, as they did before logins had mounts.
- Delivered in sub-chunks: (a) warden keeper and joey readiness; (b) Lictor
  retire, owner reset and held admission; (c) libtapestry re-attach; (d)
  halcyond session and renderer re-attach; (e) the other clients. Warden and
  Lictor are audit-trigger surfaces (I-34, I-27); each sub-chunk that touches
  them gets its audit round.

## 9. The two points M86 left open

1. **The restart budget's window (vote M92, 2026-12-15).** The driver policy
   counts restarts for the life of the boot, which suits drivers because they
   only crash during bring-up. A compositor can crash twice an hour apart. The
   keeper uses the same constants, with the count reset once an incarnation
   has served 60 s (the shape of systemd's `StartLimitIntervalSec`). Not
   chosen: three restarts for the life of the boot.
2. **Warden stays resident (vote M93, 2026-12-15).** Warden changes from a
   bind-and-exit program into a resident process, and joey's wait changes
   from warden's exit to its readiness line. It follows from M86 (only warden
   can confer the role), but it changes the boot's shape. Not chosen: a
   separate keeper program, which could not confer `SEAT_CLIENT` without a
   kernel change (warden cannot make another seat manager).

## 10. Settled during implementation

1. **"Compositor gone" is `TapError::Gone` (vote M98, 2026-12-15).** `Closed`
   already meant that the compositor retired one surface (a dismissed menu
   ends its event stream with end-of-file), so a client following section 6's
   first text would have ended its whole session on every closed menu. The
   kernel tells the two apart: when a session's server end vanishes it ends
   every read in flight with the device-gone completion (`-ENODEV`,
   kernel/9p_client.c `client_mark_dead_locked`), which tapestryd never
   answers itself. libtapestry reads that as `Gone` on every surface of the
   ring once its backlog drains, and answers `Gone` for a present, a ctl verb,
   a reweave or a surface creation that fails on such a ring. This is
   TAPESTRY.md F4's "distinguished 'compositor gone' error". Not chosen:
   keeping `Closed` and adding an `EventRing::gone()` query, which a client
   that forgot to ask would read as a closed menu.

   The re-attach waits for the keeper's horizon (libdriver
   `KEEPER_HORIZON_MS`, 159 s): the keeper gives up at its third counted crash
   at most, and between two counted crashes come one start, the starts
   refused within the 30 s window, and the start whose refusal lands past it,
   each start at most the 500 ms back-off cap, the 10 s readiness wait and a
   1 s allowance. Within it every incarnation the keeper will start is ready,
   or the keeper has given up.

   The reason does not depend on who meets the death first. A compositor's end
   closes both ways at once, so a client can meet it as the reader's
   end-of-file or as a send the connection refuses, and the kernel calls both
   device-gone (ARCHITECTURE.md section 28, I-29); a read submitted afterwards
   is answered the same way. A ring with no read in flight has been told
   nothing, so when a call on it fails libtapestry asks, with one read of the
   session's own `ctl`; a client about to act on the failure of a call of its
   own asks through `EventRing::alive`. Only a stream that broke while the
   compositor lived (`-EIO`, a malformed frame) reads as `Closed`.

2. **The layout comes back as last seen (vote M99, 2026-12-15).** The pane
   tree is the compositor's, not halcyond's: halcyond reads tapestryd's
   `layout` file, which shows only the workspace on screen, so a restarted
   compositor starts with no tree and nobody else holds one. halcyond keeps a
   copy of each workspace's tree as it last saw it on screen, the fold that
   `halcyon layout save` makes, refreshed at every relayout. On reconnect it
   rebuilds each workspace on its own connection with the libhalcyon skeleton
   plan, returns every tile to its pane, and restores the active workspace and
   the focus. A workspace that changed while off screen comes back as last
   seen, less the tiles that are gone. A rebuild is kept only on a living
   compositor's answer: if that one dies too, the copies stay as they were for
   the next. The rebuild starts from the pane of the session's first surface on
   the new compositor, which becomes the surface of the tile planned there, and
   a tree that another client's returning window disturbed is grown once more.
   A stack's tiles join it one by one (`split <id> stacked`, vote M111), so a
   stack that fits by hand fits a rebuild: grown as a row first, five tiles
   already failed the minimum width at 1280x800 and came back as panes.

   Every surface is created one pixel in size, and each tile takes its size
   when the compositor shows it. A full-screen tile at 1920x1080 takes 24 MiB,
   out of the memory that all programs share, so a rebuild that created every
   tile at its full size would take that for each tile nobody sees (and, with
   the bound of 128 MiB a program had when this was written, run out at the
   sixth); at rest the tiles off screen hold no pixels (TAPESTRY-STORAGE.md). For the same
   reason a tile whose new size cannot be mapped keeps its program and shows
   nothing until its next size or its next showing.

   A rebuild ends no program. A tile with no pane in the copies (one moved to a
   workspace not shown since) is placed like a new window on the workspace on
   screen. So is one whose pane could not be made, and if that workspace has no
   room it goes to an unused one, then to any other. If none has room it runs on
   without a pane, the status bar says so, and it is offered to the compositor
   again every second. Not chosen: a tapestryd file listing every workspace's tree (exact, but an
   addition to the tapestry protocol), and rebuilding only the workspace on
   screen.

3. **The seat lane re-joins (vote M100, 2026-12-15).** halcyond's seat
   control lane (its reservation and join, through which it owes the
   clipboard cancellation before trusted input) and the admission channel
   that carries its clipboard and terminal-binding requests are opened on its
   compositor connection, and the inline-media service `/srv/halcyon-<user>`
   is posted beside them. Before this vote any failure on that lane ended the
   session. On `Gone` the lane's owner closes the old reservation and
   admission channel, and every clipboard or interaction request in flight
   completes as failed; the old channels are never reused, so no completion
   from the old compositor can answer a request made on the new one. The
   service stays posted and every pane keeps its token. What had been copied is
   still on the clipboard: the owner hands the value and its generation to the
   next lane (S29-799). While disconnected
   the lane admits no new request. Once reconnected, before its first present
   on the new connection, the session reserves the new compositor's seat and
   hands the lane to the owner, which joins it and binds its terminals again
   once their hosts have bound afresh (item 4); until it has joined, the lane
   admits nothing. Each pane's route moves to
   the pane that now hosts its tile. Not chosen: retiring the lane and
   continuing without inline media or clipboard, and posting a fresh service
   (running programs would keep dead tokens).

   A lane can also fail while its coordinator lives. The coordinator then keeps
   the member's debt until the member's process dies, which is why a failed
   lane has always ended the process. The kernel tells the two apart, one
   connection at a time: device-gone says that this connection's server end
   closed. A compositor that dies closes the lane's two connections, the control
   lane and the session's own, and one that lives may still drop either. So a
   lane that ends, whether it failed or the session's ring said `Gone`, keeps
   its channels and listens on both, and owes nothing once both connections
   have said device-gone (the session's ring may speak for its own). Without
   that within 2 s the process exits, as before. The lane does not wait for the
   session's thread, which may be busy for longer. A lane that cannot be set up
   on the compositor that came back is a lane that ended, and waits for the same
   answer.

4. **Terminals bind afresh (vote M101, 2026-12-16).** A terminal's
   interaction binding names its observer, the compositor that had posted
   `/srv/tapestry` when the binding was made, and the kernel retires every
   binding whose observer dies (HALCYON-INTERACTION-PTY-ABI.md,
   kernel/pts.c). So after a restart no surviving terminal has a live
   binding. Announcing the old ones to the new compositor only gets them
   refused, and those terminals would run as plain terminals, without modal
   state or native clipboard actions, until restarted. Once reconnected, after
   its panes' routes have moved, halcyond drops every host binding it held and
   sends each terminal host a `Rebind` record on its down channel
   (KAUA-TERM.md). The host revokes its retired binding, binds its pts afresh
   against the new compositor, and announces the new binding as it did at
   spawn. Each host opens a connection of its own to the compositor to do so,
   and the compositor refuses a ninth, so the hosts are asked one at a time: the
   next when the last has announced, or after a second. One that has not
   answered is asked again after the rest, three times in all. halcyond accepts one announcement for each `Rebind` it sent, besides
   the one at spawn, and the newest stands, since a second death can come
   before the answer to the first `Rebind`; any other announcement still ends
   the terminal. A host that cannot bind again stays an ordinary terminal and
   says so. Not chosen: the host watching its own binding and binding again by
   itself (a poll and a retry loop in every host, which cannot tell an
   observer's death from the kernel's other reasons to retire a binding), and
   accepting the loss.

5. **A Vulkan client's mappings outlive its device (vote M102,
   2026-12-16).** tapestryd also serves `/srv/warp`, so its death orphans a
   Vulkan client's Warp GPU buffers and host-visible BAR ranges along with its
   surfaces, and the kernel's orphan reaper (TAPESTRY.md R2-F3) unmapped them
   all 2 s later. Vulkan says otherwise: after a device is lost, memory mapped
   with `vkMapMemory` stays valid for host access, and only its contents are
   undefined. So for those two kinds the reaper puts fresh zero pages at the
   same addresses, charged to the client's own page budget as it touches
   them. Nothing stays pinned to the dead compositor, and the client's
   pointers stay good. A client already at its budget takes `snare:segv` when
   it touches one. Surface (weave) mappings keep the old contract: a client
   that ignored "compositor gone" past the grace takes `snare:segv`. Not
   chosen: zero pages for surfaces too, and keeping the reap with the
   divergence documented.

6. **SDL applications re-attach (vote M103, 2026-12-16).** The SDL2 backend
   (`usr/ports/sdl2/thylacine`) is a compositor client of its own, written in
   C, not libtapestry. When its event reader sees the compositor gone, the
   backend drops the window's surface and its mapping the next time the
   application pumps events or updates its window, re-creates them on the
   compositor that comes back within the keeper's horizon, invalidates SDL's
   window surface and sends the application a resize and an expose, so it
   repaints. Software and OSMesa applications (DOSBox-X, TyrQuake) carry on. A
   context on `/srv/warp` loses its device as item 5 says, and vkQuake then
   exits. An application that draws into its old window surface after the
   grace without having pumped events since the death takes `snare:segv`, as
   any surface client does. Not chosen: a later chunk, and quitting the
   application cleanly.

7. **Each login has its own `/dev/tapestry` (votes M104 to M106,
   2026-12-21).** joey mounted `/srv/tapestry` there once at boot and every
   login inherited the mount. A mount is one connection to one server, so after
   a restart it named the dead compositor in every namespace, new logins
   included, until a reboot. Plan 9 leaves a dead mount dead, and whoever needs
   it mounts again. So:
   - **newns mounts it for each login** (M104), beside `/mnt/mac`
     (MAC-RUNNER.md 4.4). With no compositor it says nothing. Any other failure
     is one line, and the login goes on with an empty `/dev/tapestry`. The
     kernel bounds a service attach at 5 s (`SRVCONN_HANDSHAKE_DEADLINE_NS`),
     so a compositor that hangs delays a login by no more than that.
   - **joey unmounts its own after its boot check** (M105). tapestryd accepts
     eight connections in all, and a mount holds one until the last process in
     its namespace ends. One login therefore costs what joey's mount did, and
     each further simultaneous login costs one more.
   - **halcyond mounts it again after it re-attaches** (M106), in its own
     namespace. A failure is one line and ends nothing.
   - **`halcyon layout save` opens `/srv/tapestry` itself** (M104), as
     `restore` does, so it needs no mount at all.
   - **A shell from before the restart has its mount back by itself** (vote 226,
     NET-SUPERVISION-DESIGN.md 4): the first path that crosses it opens
     `/srv/tapestry` again. What was open on the dead compositor stays dead.

   The login's mount carries the login's identity. A write through it is judged
   as the session's (HALCYON.md 13.6), where joey's was judged as joey's; the
   login's programs could already get the same by opening `/srv/tapestry`. A
   process that gives up the user's identity but keeps the namespace keeps the
   mount, as it keeps `/mnt/mac`; one that must lose it needs a namespace of its
   own.

   tapestryd closes a departed session's empty panes when the user's last
   connection goes (HALCYON.md 13.6). A login's mount would put that off until
   logout, so only connections that have created a surface or changed the layout
   count.

   Not chosen: the login mount alone, which leaves `layout save` broken in the
   session that survived; the tools alone, which leaves every login with the
   dead mount; a kernel mount that finds its service again by name, a new
   mechanism and ABI; keeping joey's mount as a fallback; raising the
   connection limit; and leaving new terminals in a surviving session with the
   dead mount.
