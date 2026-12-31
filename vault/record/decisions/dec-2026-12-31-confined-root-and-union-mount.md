---
id: dec-2026-12-31-confined-root-and-union-mount
type: dec
title: "A child can be started with a root and confined; a union is mounted whole"
date: 2026-12-31
status: standing
decided-by: user-vote
affects:
  - sub-kernel-territory
  - sub-kernel-stalk
created: 2026-12-31
---
## Fork

The browser starts a process for a page with no root. That process took the fonts' directory, which it was handed, as its root. Since
the system's files have a disk of their own, `/lib/font` is a union: the pool's own directory in front, which was empty, and the
system disk's behind it. A handle on a union names its first member and the point where the union is mounted, and the members are
looked up in the table of whoever walks. A child that was started with no root has an empty table. So it found the first member alone,
and the page had no text. The process for the network had the same trouble with `/etc/ssl/certs`: it mounted the directory it was
handed, and `SYS_MOUNT` took the first member of a union alone, for every program.

## Research

- **A child that is started with a union as its root** has the whole union: its table is a copy of the spawner's, and the shed keeps
  what the union's point leads to (ARCH 9.6.10). It was not confined, for only "no root" confined.
- **Plan 9's `cmount`** (`port/chan.c`, "copy a union when binding it onto a directory") copies every member. With `MREPL` the first
  takes the place of what was there and the rest follow it; `MCREATE` is the call's, for the first. Plan 9 has no `chroot`.
- **A covered member needs a mark.** leda found that a plain copy of it would lead a walk back to the union it was copied from.

## Options

For the child: a flag that confines a child with a root; or a handle that carries its members, so that a child without a table can
use them, which every `O_PATH` handle on a union would have to pay for. For the mount: copy the union as Plan 9 does; or leave it,
and copy the fonts and certificates to places that are no unions, which loses the files that the machine's owner added.

## The call

The operator, 2026-12-31 (vote 247), as recommended by Main, with leda and Nova of the same opinion: both kernel changes.

1. `SPAWN_ROOT_CONFINED`, bit 1 of `root_flags` in the `SPAWN_EXT_ROOT` tail: a root, and all six rules of
   `docs/BROWSER-IPC-DESIGN.md` 10.2. Together with `SPAWN_ROOT_NONE` it is `EINVAL`.
2. `SYS_MOUNT` takes every member of a union that it is given as the source (ARCH 9.5).

## Rationale

The first is the birth the browser wanted from the start, and the kernel had both halves of it. The parent can rely on it, because the
mark is there before anything can reach the child. The second makes a sentence of ARCH 9.6.1 true, that the union flags mirror Plan 9.

## Consequences

- An older kernel refuses the new flag, and a program that needs it must not go on without it.
- A confined child with a root is given no other directory (`docs/BROWSER-IPC-DESIGN.md` 10, "What comes with a root").
- `MNOEXEC` on the mount of a union now covers the devices of all its members for the caller, where it covered the first one's.
- Who mounts a union to get one member alone has to open that member where it is not covered. No program in the tree does that.
