---
id: dec-2026-12-16-gpu-mappings-and-sdl-reattach
type: dec
title: "After a compositor restart a Vulkan client's mappings hold zero pages, and SDL applications re-attach"
date: 2026-12-16
status: standing
decided-by: user-vote
affects: [sub-tapestryd, sub-libtapestry]
created: 2026-12-16
---
## Fork

Two questions COMPOSITOR-SUPERVISION section 6 did not settle for clients other than halcyond:

- tapestryd also serves `/srv/warp`. When it dies, the kernel's orphan reaper (TAPESTRY.md R2-F3)
  unmaps every mapping the dead session served 2 s later (kernel/include/thylacine/weft.h,
  `weft_kind_maponly`: weave, GPU buffer, host-visible BAR range). Vulkan's "Lost Device" section
  says: "The host address space corresponding to device memory mapped using vkMapMemory is still
  valid ... host memory accesses to these mapped regions are still valid, but the contents are
  poison." A conforming Vulkan application that touches its mapped memory after a restart took
  `snare:segv`. The Venus winsys already reports the dead connection as `VK_ERROR_DEVICE_LOST`.
- The SDL2 backend (DOSBox-X, TyrQuake, vkQuake) is its own C client of the compositor, not
  libtapestry; section 6 names only gallery, the demos and the media viewers. Its event reader
  simply stopped when the compositor died.

## Research

- The reaper exists so that dead DMA pages charged to no live process cannot pile up (R2-F3).
  Fresh zero pages charged to the client keep that property.
- SDL's window surface is already invalidated on a resize, after which the application must get
  it again; a resize and an expose are the events SDL applications repaint on.

## Options

Reaper: zero pages for GPU buffers and BAR ranges only; zero pages for surfaces too; keep the reap
and document the divergence. SDL: re-attach in the backend now; a later chunk; send `SDL_QUIT`.

## The call

The operator (asked just after 2026-12-16T20:53:47Z with no lease held or queued; answered
by 20:56:44Z), as recommended on both: M102, "Zero pages, GPU kinds"; M103, "Re-attach in M86(e)".
COMPOSITOR-SUPERVISION section 10 items 5 and 6 say so.

## Rationale

Zero pages keep the Vulkan rule without keeping anything of the dead compositor alive, and a
client at its budget fails as any client over its budget does. Surfaces keep the warned-client
contract. Re-attaching in the SDL backend keeps DOSBox-X and the software Quake running across a
restart, the same promise section 6 makes for every other application.
