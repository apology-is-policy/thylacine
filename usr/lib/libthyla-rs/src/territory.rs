// libthyla-rs::territory — Plan 9 namespace composition for the calling
// Proc.
//
// Surfaces the kernel's SYS_MOUNT / SYS_UNMOUNT / SYS_CHROOT /
// SYS_PIVOT_ROOT primitives as typed Rust functions. The shell's
// bind / mount / unmount / chroot / pivot_root builtins consume this
// module directly; programs that need to construct per-Proc namespaces
// (containers, sandboxes, capability-restricted children) consume it
// indirectly through Command::namespace (a v1.x extension).
//
// Foundation chunk: U-2f per docs/UTOPIA-SHELL-DESIGN.md section 15.6.8.
//
// PATH-KEYED MOUNTS (stalk-2):
//   The kernel mount table is keyed by the mount point's Spoor identity
//   (dc, devno, qid.path). mount/unmount take an absolute mount-point PATH;
//   the kernel `stalk`s it from the Territory root and keys the entry on the
//   resolved point's identity. The mount point MUST EXIST and be of the
//   source's type (Plan 9's Emount; see `mount`). This replaces the pre-stalk-2
//   abstract path_id_t.
//
// SOURCE TYPE — AsFd:
//   Mount / chroot / pivot_root take `&impl AsFd` from `t::poll`. The
//   kernel validates that the fd is a KOBJ_SPOOR with the right
//   rights; a Notes fd (also AsFd) would be rejected at the syscall
//   boundary. Using AsFd avoids defining a parallel AsSpoor trait
//   when one will do; if a future SrvConn type wraps a Spoor handle,
//   it just impls AsFd and composes for free.
//
// RIGHTS GATE:
//   SYS_MOUNT / SYS_CHROOT / SYS_PIVOT_ROOT require RIGHT_READ on the
//   source. Files opened via File::open or File::create both hold
//   RIGHT_READ (the kernel grants READ|WRITE|TRANSFER on a successful
//   SYS_WALK_OPEN). A pipe-read fd has RIGHT_READ too -- legal but
//   degenerate (a pipe-as-mount mostly produces -1 on walks). The
//   kernel takes care of validation; libthyla-rs does not duplicate.

use crate::err::{Error, Result};
use crate::poll::AsFd;
use crate::{
    t_chroot, t_mount, t_pivot_root, t_unmount, T_MAFTER, T_MBEFORE, T_MCREATE, T_MNOEXEC,
    T_MREPL,
};

// =============================================================================
// MountFlags — bitmask passed to SYS_MOUNT.
// =============================================================================

/// Plan 9 mount-flag bitmask. Compose with `|`; query with `contains`.
///
/// At most one placement (`REPL`, `BEFORE`, `AFTER`); the kernel refuses two.
/// With none the mount appends like `AFTER`, except that it never makes the
/// covered directory a member, and a source already mounted at the point keeps
/// its place, where `AFTER` would move it last. At a point that is not a
/// directory only `REPL` is accepted (see `mount`).
#[derive(Copy, Clone, PartialEq, Eq, Debug, Default)]
pub struct MountFlags(u32);

impl MountFlags {
    /// No placement: the new mount is searched after the point's members.
    /// Plan 9 has no such mode (its flag 0 is `REPL`).
    pub const NONE: MountFlags = MountFlags(0);

    /// Replace every mount at the mount point.
    pub const REPL: MountFlags = MountFlags(T_MREPL);

    /// Search the new mount before the point's members. At a directory with
    /// nothing mounted on it, the covered directory stays a member, searched
    /// after the new one.
    pub const BEFORE: MountFlags = MountFlags(T_MBEFORE);

    /// Search the new mount after the point's members. At a directory with
    /// nothing mounted on it, the covered directory stays a member, searched
    /// first.
    pub const AFTER: MountFlags = MountFlags(T_MAFTER);

    /// A create in the union lands in the first member mounted with this flag
    /// (Plan 9's `MCREATE`); at a point with one member it lands there either
    /// way. A directory mounted on itself with exactly `REPL` and `CREATE`
    /// (Plan 9's `bind -c d d`) takes the creates of the union that later
    /// mounts make there; any other mount of a point on itself is refused.
    pub const CREATE: MountFlags = MountFlags(T_MCREATE);

    /// #217: nothing reached through this mount may become executable --
    /// neither by `exec` nor by a file-backed `PROT_EXEC` mapping. Enforced
    /// per DEVICE INSTANCE, so it covers the whole mounted tree.
    pub const NOEXEC: MountFlags = MountFlags(T_MNOEXEC);

    /// Construct from raw bits.
    #[inline]
    #[must_use]
    pub const fn from_bits(bits: u32) -> Self {
        Self(bits)
    }

    /// Raw bits.
    #[inline]
    #[must_use]
    pub const fn bits(self) -> u32 {
        self.0
    }

    /// `true` iff every flag in `other` is set in `self`.
    #[inline]
    #[must_use]
    pub const fn contains(self, other: MountFlags) -> bool {
        self.0 & other.0 == other.0
    }

    /// `true` iff no flags are set.
    #[inline]
    #[must_use]
    pub const fn is_empty(self) -> bool {
        self.0 == 0
    }

    /// `self` minus `other`.
    #[inline]
    #[must_use]
    pub const fn without(self, other: MountFlags) -> Self {
        Self(self.0 & !other.0)
    }
}

impl core::ops::BitOr for MountFlags {
    type Output = Self;
    #[inline]
    fn bitor(self, rhs: Self) -> Self {
        Self(self.0 | rhs.0)
    }
}

impl core::ops::BitAnd for MountFlags {
    type Output = Self;
    #[inline]
    fn bitand(self, rhs: Self) -> Self {
        Self(self.0 & rhs.0)
    }
}

impl core::ops::BitOrAssign for MountFlags {
    #[inline]
    fn bitor_assign(&mut self, rhs: Self) {
        self.0 |= rhs.0;
    }
}

// =============================================================================
// mount / bind variants / unmount.
// =============================================================================

/// Mount `source`'s tree onto the mount-point directory named by the absolute
/// `mount_point` path in the calling Proc's territory (stalk-2: path-keyed).
/// `source` is any handle with a kernel-side spoor type (typically a
/// `t::fs::File`); the kernel validates the KOBJ kind + rights and resolves
/// `mount_point` to its (dc, devno, qid.path) identity at the syscall boundary.
/// The mount point must exist, and be of the source's type: a directory over a
/// directory, a file over a file (Plan 9's `Emount`; ARCH 9.6.1). At a file only
/// `REPL` is accepted. A symbolic link at the mount point is not followed, so it
/// counts as a file; end the path with `/` to mount on the link's target.
///
/// `flags` follows Plan 9 mount-semantics; see `MountFlags`.
///
/// Errors, one per refusal (ERRORS.md "Mount and unmount"):
///   - the resolver's error for a `mount_point` that does not resolve:
///     `Error::NotFound`, `Error::PermissionDenied`, `Error::NotADirectory`,
///     `Error::SymlinkLoop` (a trailing `/` on a point that is not a directory
///     is unresolvable).
///   - `Error::InvalidArgument`: an empty or over-long `mount_point`, or
///     `flags` outside the supported set or naming two placements.
///   - `Error::BadHandle`: `source` is not an open handle the kernel can mount,
///     or lacks read.
///   - `Error::NotADirectory`: `source` and `mount_point` differ in type, or
///     `flags` lacks REPL at a point that is not a directory.
///   - `Error::SymlinkLoop`: the mount would close a cycle in the mount graph
///     (I-3).
///   - `Error::NoSpace`: the mount table holds its most entries (1024).
///   - `Error::NoMemory`: the kernel could not allocate the mount's entries;
///     the namespace is unchanged.
pub fn mount<F: AsFd + ?Sized>(
    source: &F,
    mount_point: &str,
    flags: MountFlags,
) -> Result<()> {
    // SAFETY: t_mount reads the path bytes (mount_point lives in this Proc's
    // address space for the call) + the fd index; the kernel validates both.
    let rc = unsafe {
        t_mount(mount_point.as_ptr(), mount_point.len(),
                source.as_raw_fd() as i64, flags.bits())
    };
    if rc == -1 {
        return Err(Error::InvalidArgument);
    }
    Error::from_syscall_return(rc)?;
    Ok(())
}

/// Bind-replace: shorthand for `mount(source, mount_point, MountFlags::REPL)`.
/// The kernel's MREPL semantics replace the existing mount at the same
/// mount-point identity (atomically, under the territory lock).
pub fn bind_replace<F: AsFd + ?Sized>(source: &F, mount_point: &str) -> Result<()> {
    mount(source, mount_point, MountFlags::REPL)
}

/// Bind-before: shorthand for `mount(source, mount_point, MountFlags::BEFORE)`.
/// Positions the new mount BEFORE any existing at the same mount point, which
/// must be a directory.
pub fn bind_before<F: AsFd + ?Sized>(source: &F, mount_point: &str) -> Result<()> {
    mount(source, mount_point, MountFlags::BEFORE)
}

/// Bind-after: shorthand for `mount(source, mount_point, MountFlags::AFTER)`.
/// Positions the new mount AFTER any existing at the same mount point, which
/// must be a directory.
pub fn bind_after<F: AsFd + ?Sized>(source: &F, mount_point: &str) -> Result<()> {
    mount(source, mount_point, MountFlags::AFTER)
}

/// Remove the mount entry at the absolute `mount_point` path from the calling
/// Proc's territory. Drops the per-entry Spoor refcount; the Spoor's Dev
/// close runs if this was the last ref.
///
/// Errors:
///   - the resolver's error for a `mount_point` that does not resolve, such as
///     `Error::NotFound`.
///   - `Error::InvalidArgument`: nothing is mounted at `mount_point`, or the
///     path is empty or over-long.
pub fn unmount(mount_point: &str) -> Result<()> {
    // SAFETY: t_unmount reads the path bytes; no other user-VA arguments.
    let rc = unsafe { t_unmount(mount_point.as_ptr(), mount_point.len()) };
    if rc == -1 {
        return Err(Error::InvalidArgument);
    }
    Error::from_syscall_return(rc)?;
    Ok(())
}

// =============================================================================
// chroot / pivot_root.
// =============================================================================

/// Replace the calling Proc's territory root with `new_root`'s tree
/// (atomic spoor_ref / spoor_clunk-displaced under the territory
/// lock). Plan 9 chroot semantics; intended for the initial chroot.
/// Idempotent on same-spoor (calling with the same source twice is a
/// no-op).
///
/// For long-running Procs that need to swap roots after performing
/// work (e.g., joey's pivot from devramfs to disk-backed FS), prefer
/// `pivot_root` -- it's the audit-tracked primitive for that flow.
///
/// A real swap also drops every mount entry the new root cannot reach
/// (ARCH 9.6.10): names resolved from the new root are unaffected; a walk
/// relative to a directory fd opened before the swap may stop crossing them.
///
/// Errors: the syscall fails flat, so every refusal is
/// `Error::InvalidArgument` -- `new_root` is not a KOBJ_SPOOR, lacks
/// RIGHT_READ, or is not a directory.
pub fn chroot<F: AsFd + ?Sized>(new_root: &F) -> Result<()> {
    let rc = unsafe { t_chroot(new_root.as_raw_fd() as i64) };
    if rc < 0 {
        return Err(Error::InvalidArgument);
    }
    Ok(())
}

/// Atomically swap the territory root to `new_root` (the long-running-
/// Proc primitive). Distinct from `chroot` for audit-trackability and
/// semantic clarity: chroot is the initial-bringup primitive; pivot_root
/// is for a Proc that has already established its territory and now
/// needs to flip its root.
///
/// Errors are the same as `chroot`, plus: the caller has no current root to
/// exchange (the initial root is `chroot`'s to install).
pub fn pivot_root<F: AsFd + ?Sized>(new_root: &F) -> Result<()> {
    let rc = unsafe { t_pivot_root(new_root.as_raw_fd() as i64) };
    if rc < 0 {
        return Err(Error::InvalidArgument);
    }
    Ok(())
}
