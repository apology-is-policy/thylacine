#!/usr/bin/env python3
"""SYS_SPAWN_FULL_ARGV argument-block mirror check.

`struct sys_spawn_args` crosses the syscall boundary as raw bytes: the kernel
copies sizeof(struct sys_spawn_args) from the caller's pointer. So every
userspace copy of the struct must have the kernel's layout byte for byte, and
each copy's own size assert cannot say whether it does -- an assert compares
the copy with a NUMBER, not with the kernel. When the aux-2 merge grew the
kernel struct 96 -> 104, a mirror left at 96 still passed its own assert and
the kernel read 8 bytes past it (#100). The go fork's committed copy was left
at 96 by the same growth, and for a while its builds were right only because
they compiled an uncommitted working-tree fix.

This check takes the layout from the kernel header -- the struct's field list,
laid out with natural alignment, and cross-checked against the header's own
_Static_asserts so that the layout rule used here is the compiler's -- and
compares every mirror with it field by field:

  libt         usr/lib/libt/include/thyla/syscall.h    struct t_sys_spawn_args
  libthyla-rs  usr/lib/libthyla-rs/src/lib.rs          struct TSpawnArgs
  pouch        usr/lib/pouch/patches/0026-pouch-process.patch
                                                       struct pouch_spawn_args
               (its env tail, struct pouch_spawn_ext_env, is in 0064)
  go fork      $GOFORK/src/syscall/exec_thylacine.go   type spawnArgs

The in-tree mirrors must match names, offsets and sizes: two same-size fields
swapped keep every offset and still hand the kernel the wrong value. The go
fork lives outside the repo and names its fields in Go style, so it is held to
offsets and sizes only, and is skipped (said so, never silently) when absent.
It is held to one more rule: every field at an offset where the kernel's field
is a user address (a name ending in _va) must be pointer-typed (*T or
unsafe.Pointer). A Go buffer can live on the goroutine stack, and the stack
copier adjusts pointer slots only, so an address kept as an integer across a
call that moves the stack names the freed old stack when the kernel reads it.
Which kernel fields are addresses is checked too: every 8-byte field of the
kernel's struct must be named *_va or be listed in NON_ADDRESS_U64, so a new
address field cannot slip past the rule by lacking the suffix.

The record's tails (SPAWN_EXT_*: a struct after the 104 bytes, announced by
ext_flags) are held to the same rules: each kernel tail struct's offsets
asserted, its 8-byte fields named *_va, and each in-tree mirror of it (EXT_TAILS)
matching names, offsets and sizes.

A green comparison is then proved able to fail: each source is mutated in
memory -- a mirror missing its last field, a mirror with two fields swapped,
the Rust mirror marked packed, a kernel field with no offset assert, each go
fork address field turned into an integer, a kernel address field without its
_va suffix -- and any mutation that goes unreported, by the rule it targets,
fails the check. A checker that cannot verify itself stops the build.
"""
import os
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent

KERNEL = ("kernel", "kernel/include/thylacine/syscall.h", "sys_spawn_args")
MIRRORS = [
    ("libt", "usr/lib/libt/include/thyla/syscall.h", "t_sys_spawn_args", "c"),
    ("libthyla-rs", "usr/lib/libthyla-rs/src/lib.rs", "TSpawnArgs", "rust"),
    ("pouch", "usr/lib/pouch/patches/0026-pouch-process.patch",
     "pouch_spawn_args", "patch"),
]
GO_REL = "src/syscall/exec_thylacine.go"
GO_TYPE = "spawnArgs"
# The kernel struct's 8-byte fields that are not user addresses; every other one
# must be named *_va.
NON_ADDRESS_U64 = {"cap_mask"}
# The same for a tail: its 8-byte fields are addresses unless named here.
TAIL_NON_ADDRESS_U64 = {"sys_spawn_ext_account": {"incarnation"}}
# The record's tails (SPAWN_EXT_*, announced by ext_flags): each kernel tail
# struct and its in-tree mirrors, held to the same rules as the record. The go
# fork declares none until it sends one; a `type spawnExt<...> struct` it
# declares that no entry here lists is a failure, so its first tail cannot go
# unchecked.
GO_TAIL = re.compile(r"^\s*type\s+(spawnExt\w*)\s+struct\b", re.M)
EXT_TAILS = [
    ("sys_spawn_ext_cwd", [("libt", "t_sys_spawn_ext_cwd", "c"),
                           ("libthyla-rs", "TSpawnExtCwd", "rust"),
                           ("pouch-cwd", "pouch_spawn_ext_cwd", "patch")]),
    ("sys_spawn_ext_threads", [("libt", "t_sys_spawn_ext_threads", "c"),
                               ("libthyla-rs", "TSpawnExtThreads", "rust")]),
    ("sys_spawn_ext_env", [("libt", "t_sys_spawn_ext_env", "c"),
                           ("libthyla-rs", "TSpawnExtEnv", "rust"),
                           ("pouch-env", "pouch_spawn_ext_env", "patch")]),
    ("sys_spawn_ext_account", [("libt", "t_sys_spawn_ext_account", "c"),
                               ("libthyla-rs", "TSpawnExtAccount", "rust"),
                               ("pouch-account", "pouch_spawn_ext_account", "patch")]),
    ("sys_spawn_ext_root", [("libt", "t_sys_spawn_ext_root", "c"),
                            ("libthyla-rs", "TSpawnExtRoot", "rust"),
                            ("pouch-root", "pouch_spawn_ext_root", "patch")]),
    ("sys_spawn_ext_job", [("libt", "t_sys_spawn_ext_job", "c"),
                           ("libthyla-rs", "TSpawnExtJob", "rust"),
                           ("pouch-job", "pouch_spawn_ext_job", "patch")]),
]
# Tail mirrors that live outside the MIRRORS files: each of pouch's tails comes in
# a patch of its own, after the one that mirrors the record.
TAIL_SOURCES = {"pouch-env": "usr/lib/pouch/patches/0064-pouch-spawn-env.patch",
                "pouch-cwd": "usr/lib/pouch/patches/0076-pouch-spawn-cwd.patch",
                "pouch-job": "usr/lib/pouch/patches/0077-pouch-spawn-group.patch",
                "pouch-root": "usr/lib/pouch/patches/0090-pouch-spawn-root.patch",
                "pouch-account": "usr/lib/pouch/patches/0093-pouch-spawn-account.patch"}
# The files above are read as patches, not as the series' result, so a later
# patch that edits a pouch mirror would go unseen; every other patch in the
# series must leave them alone.
POUCH_SERIES = "usr/lib/pouch/patches"
POUCH_MIRROR_PATCHES = {"0026-pouch-process.patch", "0064-pouch-spawn-env.patch",
                        "0076-pouch-spawn-cwd.patch", "0077-pouch-spawn-group.patch",
                        "0090-pouch-spawn-root.patch", "0093-pouch-spawn-account.patch"}
POUCH_MIRROR_NAME = re.compile(
    r"^[+-](?![+-]{2}).*(\bstruct\s+pouch_spawn_(?:args|ext_env|ext_cwd|ext_account|ext_root|ext_job|rec|env_rec|cwd_env_rec)\b|\bPOUCH_SPAWN_EXT_\w+)", re.M)
# posix_spawn returns a refused tail's -T_E value as this libc's errno, which
# holds only while the kernel's values are the Linux ones (docs/ERRORS.md).
KERNEL_ERRNO = "kernel/include/thylacine/errno.h"
POUCH_ERRNOS = {"T_E_2BIG": 7, "T_E_NOEXEC": 8, "T_E_LIBBAD": 80, "T_E_NOMEM": 12, "T_E_FAULT": 14, "T_E_INVAL": 22,
                "T_E_BADF": 9, "T_E_NOTDIR": 20, "T_E_STALE": 116}

# aarch64 LP64: every type here is naturally aligned (alignment == size).
C_SIZES = {
    "u8": 1, "u16": 2, "u32": 4, "u64": 8,
    "uint8_t": 1, "uint16_t": 2, "uint32_t": 4, "uint64_t": 8,
    "unsigned char": 1, "unsigned short": 2, "unsigned int": 4,
    "unsigned long": 8, "unsigned long long": 8,
    "int": 4, "long": 8, "size_t": 8, "uintptr_t": 8,
}
RUST_SIZES = {"u8": 1, "u16": 2, "u32": 4, "u64": 8,
              "i8": 1, "i16": 2, "i32": 4, "i64": 8, "usize": 8, "isize": 8}
GO_SIZES = {"uint8": 1, "uint16": 2, "uint32": 4, "uint64": 8,
            "int8": 1, "int16": 2, "int32": 4, "int64": 8, "uintptr": 8}

C_FIELD = re.compile(
    r"^\s*(" + "|".join(sorted((re.escape(t).replace(r"\ ", r"\s+")
                                for t in C_SIZES), key=len, reverse=True))
    + r")\s+(\w+)\s*(?:\[\s*(\d+)\s*\])?\s*;\s*$")
RUST_FIELD = re.compile(r"^\s*pub\s+(\w+)\s*:\s*(\w+)\s*,?\s*$")
GO_FIELD = re.compile(r"^\s*(\w+)\s+(\*?\w+(?:\.\w+)?)\s*$")


def go_pointer(t):
    return t.startswith("*") or t == "unsafe.Pointer"


def go_size(t):
    """A Go field type's size; a pointer is 8 bytes on arm64."""
    return 8 if go_pointer(t) else GO_SIZES.get(t)


class CheckError(Exception):
    pass


def patch_post_image(text):
    """The file a patch creates: its added and context lines, prefix removed."""
    out = []
    for line in text.splitlines():
        if line.startswith("+++") or line.startswith("---"):
            out.append("")
        elif line[:1] in ("+", " "):
            out.append(line[1:])
        else:
            out.append("")
    return "\n".join(out)


def strip_comments(lines):
    """Drop // and /* */ comments, keeping one output line per input line."""
    out, in_block = [], False
    for line in lines:
        s, i, buf = line, 0, []
        while i < len(s):
            if in_block:
                j = s.find("*/", i)
                if j < 0:
                    i = len(s)
                else:
                    in_block, i = False, j + 2
            elif s.startswith("/*", i):
                in_block, i = True, i + 2
            elif s.startswith("//", i):
                break
            else:
                buf.append(s[i])
                i += 1
        out.append("".join(buf))
    return out


def struct_body(text, opener, closer, label):
    """(first body line index, body lines) of the one struct `opener` names."""
    lines = text.splitlines()
    starts = [i for i, l in enumerate(lines) if opener.match(l)]
    if len(starts) != 1:
        raise CheckError(f"{label}: expected exactly one struct opener, "
                         f"found {len(starts)}")
    s = starts[0]
    for j in range(s + 1, len(lines)):
        if closer.match(lines[j]):
            return s + 1, lines[s + 1:j]
    raise CheckError(f"{label}: struct opened at line {s + 1} never closes")


def parse_fields(text, struct, lang, label):
    """[(name, size, line_index)] in declaration order; unknown lines fail."""
    if lang == "patch":
        text = patch_post_image(text)
    if lang in ("c", "patch", "kernel"):
        opener = re.compile(r"^\s*struct\s+" + re.escape(struct) + r"\s*\{")
        closer = re.compile(r"^\s*\}\s*;")
    elif lang == "rust":
        opener = re.compile(r"^\s*pub\s+struct\s+" + re.escape(struct) + r"\s*\{")
        closer = re.compile(r"^\s*\}")
    else:
        opener = re.compile(r"^\s*type\s+" + re.escape(struct) + r"\s+struct\s*\{")
        closer = re.compile(r"^\s*\}")
    first, body = struct_body(text, opener, closer, label)
    if lang == "rust":
        before = text.splitlines()[:first - 1]
        # The attribute block above the struct, back to a blank line or the
        # end of the previous item. An attribute may span lines, so the block
        # is read as one text, with its comments dropped.
        block = []
        for line in reversed(before):
            t = line.strip()
            if not t:
                break
            if t.startswith("//"):
                continue
            if t.endswith("}") or t.endswith(";"):
                break
            block.append(t)
        attrs = " ".join(reversed(block))
        # Exactly one plain #[repr(C)] and no other repr, however it is
        # spelled: packed or aligned lays the fields out differently from the
        # natural C layout this check computes for them, and a repr inside
        # cfg_attr is one the attribute's leading token does not show.
        reprs = re.findall(r"\brepr\s*\(", attrs)
        plain = re.findall(r"#\[\s*repr\(\s*C\s*\)\s*\]", attrs)
        if len(reprs) > len(plain) or len(plain) > 1:
            raise CheckError(f"{label}: {struct}'s attributes ({attrs}) carry a "
                             f"repr other than one plain #[repr(C)] -- this "
                             f"check computes the natural C layout only, and "
                             f"that repr changes it or makes it conditional")
        if not plain:
            raise CheckError(f"{label}: {struct} is not #[repr(C)] -- its "
                             f"layout is the compiler's choice, not the ABI's")
    fields = []
    for k, line in enumerate(strip_comments(body)):
        if not line.strip():
            continue
        if lang == "rust":
            m = RUST_FIELD.match(line)
            size = RUST_SIZES.get(m.group(2)) if m else None
            count = 1
        elif lang == "go":
            m = GO_FIELD.match(line)
            size = go_size(m.group(2)) if m else None
            count = 1
        else:
            m = C_FIELD.match(line)
            size = C_SIZES.get(" ".join(m.group(1).split())) if m else None
            count = int(m.group(3)) if m and m.group(3) else 1
        if not m or size is None:
            raise CheckError(f"{label}: cannot size line {first + k + 1}: "
                             f"{line.strip()!r}")
        name = m.group(2) if lang not in ("rust", "go") else m.group(1)
        fields.append((name, size, count, first + k))
    if not fields:
        raise CheckError(f"{label}: {struct} has no fields")
    return fields


def layout(fields):
    """[(name, offset, bytes, line_index)], total size -- natural alignment."""
    off, maxal, out = 0, 1, []
    for name, size, count, ln in fields:
        off = (off + size - 1) // size * size
        out.append((name, off, size * count, ln))
        off += size * count
        maxal = max(maxal, size)
    return out, (off + maxal - 1) // maxal * maxal


def kernel_layout(text, struct=None):
    label = "kernel"
    if struct is None:
        _, _, struct = KERNEL
    else:
        label = f"kernel {struct}"
    lay, size = layout(parse_fields(text, struct, "kernel", label))
    m = re.search(r"_Static_assert\(\s*sizeof\(\s*struct\s+" + struct
                  + r"\s*\)\s*==\s*(\d+)", text)
    if not m:
        raise CheckError(f"{label}: no sizeof assert for struct {struct}")
    asserted = {n: int(o) for n, o in re.findall(
        r"__builtin_offsetof\(\s*struct\s+" + struct
        + r"\s*,\s*(\w+)\s*\)\s*==\s*(\d+)", text)}
    errs = []
    if int(m.group(1)) != size:
        errs.append(f"{label}: laid out at {size} B but the header asserts "
                    f"{m.group(1)} -- the header disagrees with itself (it "
                    f"would not compile) or this check's layout rule is wrong")
    for name, off, _, _ in lay:
        if name not in asserted:
            errs.append(f"{label}: field {name} has no offsetof _Static_assert "
                        f"-- add one, so the layout every mirror is held to is "
                        f"the one the kernel's compiler verified")
        elif asserted[name] != off:
            errs.append(f"{label}: {name} laid out at {off} but asserted at "
                        f"{asserted[name]} -- the header disagrees with itself "
                        f"or this check's layout rule is wrong")
    for name in asserted:
        if name not in {f[0] for f in lay}:
            errs.append(f"{label}: an offsetof assert names {name}, which the "
                        f"struct does not declare")
    if errs:
        raise CheckError("\n".join(errs))
    return lay, size


def compare(label, mirror, kernel, names):
    (mf, msize), (kf, ksize) = mirror, kernel
    errs = []
    if msize != ksize:
        errs.append(f"{label}: {msize} B, the kernel's struct is {ksize} B")
    for i in range(max(len(mf), len(kf))):
        m = mf[i] if i < len(mf) else None
        k = kf[i] if i < len(kf) else None
        if m is None:
            errs.append(f"{label}: missing the kernel's {k[0]} "
                        f"(@{k[1]}, {k[2]} B)")
        elif k is None:
            errs.append(f"{label}: {m[0]} (@{m[1]}) has no kernel field")
        elif (m[1], m[2]) != (k[1], k[2]) or (names and m[0] != k[0]):
            errs.append(f"{label}: field {i} is {m[0]} @{m[1]} ({m[2]} B); "
                        f"the kernel's is {k[0]} @{k[1]} ({k[2]} B)")
    return errs


def go_types(go_text):
    """{offset: (field, type)} of the go fork's struct."""
    lines = go_text.splitlines()
    out = {}
    for name, off, _, ln in layout(parse_fields(go_text, GO_TYPE, "go", "go fork"))[0]:
        out[off] = (name, GO_FIELD.match(strip_comments([lines[ln]])[0]).group(2))
    return out


def go_va_errs(go_text, kernel):
    """Each kernel user-address field (*_va) must be pointer-typed in Go."""
    typed, errs = go_types(go_text), []
    for kname, off, _, _ in kernel[0]:
        if not kname.endswith("_va") or off not in typed:
            continue
        name, t = typed[off]
        if not go_pointer(t):
            errs.append(f"go fork: {name} @{off} carries the kernel's {kname}, a "
                        f"user address, as {t} -- make it pointer-typed (*T or "
                        f"unsafe.Pointer): the buffer can live on the goroutine "
                        f"stack, and the stack copier adjusts pointer slots only")
    return errs


def u64_class_errs(text, struct=None):
    """Every 8-byte kernel field is a user address (*_va) or listed as not one."""
    label, _, main_struct = KERNEL
    if struct is not None:
        label = f"kernel {struct}"
        wide = {name for name, size, count, _ in parse_fields(text, struct, "kernel", label)
                if size == 8 and count == 1}
        return [f"{label}: {name} is 8 bytes but not named *_va (a user address) "
                f"-- name it *_va, or list it in TAIL_NON_ADDRESS_U64 if it is no address"
                for name in sorted(wide)
                if not name.endswith("_va") and name not in TAIL_NON_ADDRESS_U64.get(struct, ())]
    struct = main_struct
    wide = {name for name, size, count, _ in parse_fields(text, struct, "kernel", label)
            if size == 8 and count == 1}
    errs = [f"{label}: {name} is 8 bytes but neither named *_va (a user address) "
            f"nor listed in NON_ADDRESS_U64 -- classify it, so that the go fork's "
            f"pointer rule covers it if it is an address"
            for name in sorted(wide)
            if not name.endswith("_va") and name not in NON_ADDRESS_U64]
    errs += [f"{label}: NON_ADDRESS_U64 lists {name}, which the struct does not "
             f"declare as an 8-byte field -- the list has gone stale"
             for name in sorted(NON_ADDRESS_U64 - wide)]
    return errs


# The ext_flags word: each mirror defines the kernel's SPAWN_EXT_* members at the
# same bits, and its FLAGS_ALL mask names exactly those members -- a probe that
# derives "the next unknown bit" from a mask missing a member sends a bit the
# kernel reads a tail for.
EXT_FLAG_FORMS = {
    "kernel": (r"^#define\s+SPAWN_EXT_(\w+)\s+\(1u\s*<<\s*(\d+)\)",
               r"^#define\s+SPAWN_EXT_FLAGS_ALL\s+\(([^)]*)\)", "SPAWN_EXT_"),
    "libt": (r"^#define\s+T_SPAWN_EXT_(\w+)\s+\(1u\s*<<\s*(\d+)\)",
             r"^#define\s+T_SPAWN_EXT_FLAGS_ALL\s+\(([^)]*)\)", "T_SPAWN_EXT_"),
    "libthyla-rs": (r"^pub const T_SPAWN_EXT_(\w+): u32 = 1 << (\d+);",
                    r"^pub const T_SPAWN_EXT_FLAGS_ALL: u32 = ([^;]*);", "T_SPAWN_EXT_"),
}


def ext_flags(text, label):
    """(members {name: bit}, the FLAGS_ALL mask's member names) for one source."""
    member, mask, prefix = EXT_FLAG_FORMS[label]
    members = {m.group(1): int(m.group(2)) for m in re.finditer(member, text, re.M)}
    m = re.search(mask, text, re.M)
    if not members or not m:
        raise CheckError(f"{label}: no ext_flags members or no FLAGS_ALL mask")
    names = {n.strip()[len(prefix):] for n in m.group(1).split("|")
             if n.strip().startswith(prefix)}
    return members, names


# Pouch names only the bits it sends, so each must be the kernel's member of
# that name at the kernel's bit; it keeps no mask.
EXT_FLAG_SUBSETS = {
    "pouch-env": r"^\+#define\s+POUCH_SPAWN_EXT_(\w+)\s+\(1u\s*<<\s*(\d+)\)",
    "pouch-cwd": r"^\+#define\s+POUCH_SPAWN_EXT_(\w+)\s+\(1u\s*<<\s*(\d+)\)",
    "pouch-job": r"^\+#define\s+POUCH_SPAWN_EXT_(\w+)\s+\(1u\s*<<\s*(\d+)\)",
    "pouch-account": r"^\+#define\s+POUCH_SPAWN_EXT_(\w+)\s+\(1u\s*<<\s*(\d+)\)",
    "pouch-root": r"^\+#define\s+POUCH_SPAWN_EXT_(\w+)\s+\(1u\s*<<\s*(\d+)\)",
}


def ext_flag_errs(texts):
    kmembers, knames = ext_flags(texts["kernel"], "kernel")
    errs = []
    if knames != set(kmembers):
        errs.append(f"kernel: ext flag mask names {sorted(knames)}, members are "
                    f"{sorted(kmembers)}")
    for label in ("libt", "libthyla-rs"):
        members, names = ext_flags(texts[label], label)
        if members != kmembers:
            errs.append(f"{label}: ext flag members {members} != kernel {kmembers}")
        if names != set(kmembers):
            errs.append(f"{label}: ext flag mask names {sorted(names)}, kernel "
                        f"members are {sorted(kmembers)}")
    for label, form in EXT_FLAG_SUBSETS.items():
        members = {m.group(1): int(m.group(2))
                   for m in re.finditer(form, texts[label], re.M)}
        if not members:
            errs.append(f"{label}: defines no ext flag member")
        for name, bit in members.items():
            if kmembers.get(name) != bit:
                errs.append(f"{label}: ext flag member {name} is bit {bit}, kernel "
                            f"has {kmembers.get(name)}")
    return errs


# What a root's own flags word may hold. Each source names every one of them, at the
# kernel's bit; pouch writes the value and not the shift.
ROOT_FLAG_FORMS = {
    "kernel": r"^#define\s+SPAWN_ROOT_(\w+)\s+\(1u\s*<<\s*(\d+)\)",
    "libt": r"^#define\s+T_SPAWN_ROOT_(\w+)\s+\(1u\s*<<\s*(\d+)\)",
    "libthyla-rs": r"^pub const T_SPAWN_ROOT_(\w+): u32 = 1 << (\d+);",
    "pouch-root": r"^\+#define\s+POUCH_SPAWN_ROOT_(\w+)\s+(\d+)u",
}
ROOT_FLAG_MASK = r"^#define\s+SPAWN_ROOT_FLAGS_ALL\s+\(([^)]*)\)"


def root_flag_errs(texts):
    of = {label: {m.group(1): int(m.group(2)) if label == "pouch-root" else 1 << int(m.group(2))
                  for m in re.finditer(form, texts[label], re.M)}
          for label, form in ROOT_FLAG_FORMS.items()}
    kernel = of.pop("kernel")
    m = re.search(ROOT_FLAG_MASK, texts["kernel"], re.M)
    names = {n.strip() for n in m.group(1).split("|")} if m else set()
    errs = [f"{label}: root flags {flags} != kernel {kernel}"
            for label, flags in of.items() if flags != kernel]
    if not kernel or names != {f"SPAWN_ROOT_{n}" for n in kernel}:
        errs.append(f"kernel: root flag mask names {sorted(names)}, members are {sorted(kernel)}")
    return errs


def check(texts, go_text):
    """Every mismatch, as messages; raises CheckError on an unreadable source."""
    kernel = kernel_layout(texts["kernel"])
    errs = u64_class_errs(texts["kernel"])
    for label, _, struct, lang in MIRRORS:
        lay = layout(parse_fields(texts[label], struct, lang, label))
        errs += compare(label, lay, kernel, names=True)
    if go_text is not None:
        lay = layout(parse_fields(go_text, GO_TYPE, "go", "go fork"))
        errs += compare("go fork", lay, kernel, names=False)
        errs += go_va_errs(go_text, kernel)
    if go_text is not None:
        listed = {struct for _, mirrors in EXT_TAILS for _, struct, _ in mirrors}
        errs += [f"go fork: declares a record tail type {t} that EXT_TAILS does "
                 f"not hold to the kernel -- list it beside its kernel tail"
                 for t in GO_TAIL.findall(go_text) if t not in listed]
    errs += ext_flag_errs(texts)
    errs += root_flag_errs(texts)
    for m in POUCH_MIRROR_NAME.finditer(texts["pouch-series"]):
        errs.append(f"pouch series: a patch outside {sorted(POUCH_MIRROR_PATCHES)} edits "
                    f"a spawn mirror: {m.group(0).strip()[:80]}")
    for name, want in POUCH_ERRNOS.items():
        m = re.search(r"^#define\s+%s\s+(\d+)\b" % name, texts["kernel-errno"], re.M)
        if not m or int(m.group(1)) != want:
            errs.append(f"kernel errno: {name} is {m.group(1) if m else 'undefined'}, but "
                        f"pouch's posix_spawn returns it as the Linux errno {want}")
    for kstruct, mirrors in EXT_TAILS:
        ktail = kernel_layout(texts["kernel"], kstruct)
        errs += u64_class_errs(texts["kernel"], kstruct)
        for label, struct, lang in mirrors:
            lay = layout(parse_fields(texts[label], struct, lang, f"{label} {struct}"))
            errs += compare(f"{label} {struct}", lay, ktail, names=True)
    return kernel, errs


def fails(texts, go_text):
    try:
        return bool(check(texts, go_text)[1])
    except CheckError:
        return True


def reported(texts, go_text, needle):
    """Whether the check reports a fault naming needle -- a mutation that another
    rule happens to catch proves nothing about the rule it was aimed at."""
    try:
        return any(needle in e for e in check(texts, go_text)[1])
    except CheckError as e:
        return needle in str(e)


def edit_line(text, lang, index, fn):
    """Apply fn to line `index` of the struct's source (a patch keeps its +)."""
    lines = text.splitlines()
    if lang == "patch":
        lines[index] = lines[index][:1] + fn(lines[index][1:])
    else:
        lines[index] = fn(lines[index])
    return "\n".join(lines)


def self_test(texts, go_text):
    """Mutations this check must report; the names of those it missed."""
    missed = []
    targets = [(label, struct, lang, label) for label, _, struct, lang in MIRRORS]
    targets += [(label, struct, lang, f"{label} {struct}")
                for _, mirrors in EXT_TAILS for label, struct, lang in mirrors]
    for label, struct, lang, name in targets:
        fields = parse_fields(texts[label], struct, lang, name)
        last = fields[-1][3]
        dropped = dict(texts)
        dropped[label] = edit_line(texts[label], lang, last, lambda l: "")
        if not fails(dropped, go_text):
            missed.append(f"{name} without its last field")
        a, b = fields[-2], fields[-1]
        if a[1] == b[1]:
            swapped = edit_line(texts[label], lang, a[3],
                                lambda l: re.sub(r"\b%s\b" % a[0], b[0], l, count=1))
            swapped = edit_line(swapped, lang, b[3],
                                lambda l: re.sub(r"\b%s\b" % b[0], a[0], l, count=1))
            t = dict(texts)
            t[label] = swapped
            if not fails(t, go_text):
                missed.append(f"{name} with {a[0]} and {b[0]} swapped")
        if lang == "rust":
            packed = texts[label].replace("#[repr(C)]\npub struct " + struct,
                                          "#[repr(C, packed)]\npub struct " + struct, 1)
            t = dict(texts)
            t[label] = packed
            if packed == texts[label] or not fails(t, go_text):
                missed.append(f"{name} as #[repr(C, packed)]")
            plain_head = "#[repr(C)]\npub struct " + struct
            for shape, head in (
                    ("a cfg_attr repr(packed) above its #[repr(C)]",
                     "#[cfg_attr(all(), repr(packed))]\n" + plain_head),
                    ("a multi-line cfg_attr repr(packed) above its #[repr(C)]",
                     "#[cfg_attr(\n    all(),\n    repr(packed)\n)]\n" + plain_head)):
                t = dict(texts)
                t[label] = texts[label].replace(plain_head, head, 1)
                if t[label] == texts[label] or not fails(t, go_text):
                    missed.append(f"{name} with {shape}")
    if go_text is not None:
        fields = parse_fields(go_text, GO_TYPE, "go", "go fork")
        last = fields[-1][3]
        if not fails(texts, edit_line(go_text, "go", last, lambda l: "")):
            missed.append("go fork without its last field")
        widened = edit_line(go_text, "go", last,
                            lambda l: re.sub(r"\buint32\b", "uint64", l))
        if widened != go_text and not fails(texts, widened):
            missed.append("go fork with its last field widened")
        typed = go_types(go_text)
        vas = [(kname, off) for kname, off, _, _ in kernel_layout(texts["kernel"])[0]
               if kname.endswith("_va") and off in typed and go_pointer(typed[off][1])]
        ln = {off: f[3] for f, (_, off, _, _) in
              zip(fields, layout(fields)[0])}
        if not vas:
            missed.append("go fork address fields (none is pointer-typed to mutate)")
        stray = go_text + "\n\ntype spawnExtProbe struct {\n\tx uint32\n}\n"
        if not reported(texts, stray, "EXT_TAILS does not hold"):
            missed.append("a go fork tail type no EXT_TAILS entry lists")
        for kname, off in vas:
            integer = edit_line(go_text, "go", ln[off],
                                lambda l: re.sub(r"\*\w+|unsafe\.Pointer", "uint64", l, count=1))
            if integer == go_text or not reported(texts, integer, "a user address"):
                missed.append(f"go fork with {typed[off][0]} (the kernel's {kname}) "
                              f"as an integer")
    kfields = parse_fields(texts["kernel"], KERNEL[2], "kernel", "kernel")
    grown = edit_line(texts["kernel"], "kernel", kfields[-1][3],
                      lambda l: l + "\n    u32 unasserted_field;")
    t = dict(texts)
    t["kernel"] = grown
    if not fails(t, go_text):
        missed.append("a kernel field with no offsetof assert")
    for kstruct, _ in EXT_TAILS:
        tf = parse_fields(texts["kernel"], kstruct, "kernel", f"kernel {kstruct}")
        t = dict(texts)
        t["kernel"] = edit_line(texts["kernel"], "kernel", tf[-1][3],
                                lambda l: l + "\n    u32 unasserted_field;")
        if not fails(t, go_text):
            missed.append(f"a {kstruct} field with no offsetof assert")
        # An address field loses its suffix; a tail with none gains an 8-byte
        # field without one. Either way the u64 rule must report it.
        t = dict(texts)
        tail_va = [f[0] for f in tf if f[0].endswith("_va")]
        if tail_va:
            t["kernel"] = re.sub(r"\b%s\b" % tail_va[0], tail_va[0][:-3] + "_addr",
                                 texts["kernel"])
        else:
            # Asserted and sized, so the layout holds and only the u64 rule
            # has anything to say about it.
            _, size = layout(tf)
            off = (size + 7) & ~7
            k = edit_line(texts["kernel"], "kernel", tf[-1][3],
                          lambda l: l + "\n    u64 addr;")
            k = re.sub(r"(_Static_assert\(\s*sizeof\(\s*struct\s+%s\s*\)\s*==\s*)\d+"
                       % kstruct, lambda m: m.group(1) + str(off + 8), k, count=1)
            t["kernel"] = k + (f"\n_Static_assert(__builtin_offsetof(struct {kstruct}, "
                               f"addr) == {off}, \"\");\n")
        if t["kernel"] == texts["kernel"] or not reported(t, go_text, "not named *_va"):
            missed.append(f"a {kstruct} 8-byte field without the _va suffix")
    # The ext_flags word: a mirror missing a member, a mask missing one, and a
    # kernel member no mirror has yet must each be reported as such.
    t = dict(texts)
    t["libt"] = re.sub(r"^#define\s+T_SPAWN_EXT_ENV\s.*$", "", texts["libt"], count=1, flags=re.M)
    if t["libt"] == texts["libt"] or not reported(t, go_text, "ext flag"):
        missed.append("a libt ext flag member dropped")
    t = dict(texts)
    t["libthyla-rs"] = re.sub(r"(T_SPAWN_EXT_FLAGS_ALL: u32 = [^;]*?)\s*\|\s*T_SPAWN_EXT_ENV",
                              r"\1", texts["libthyla-rs"], count=1)
    if t["libthyla-rs"] == texts["libthyla-rs"] or not reported(t, go_text, "ext flag mask"):
        missed.append("a libthyla-rs ext flag mask missing a member")
    t = dict(texts)
    t["kernel"] = re.sub(r"^(#define\s+SPAWN_EXT_FLAGS_ALL\s+\([^)]*)\)",
                         r"\1 | SPAWN_EXT_NEXT)\n#define SPAWN_EXT_NEXT (1u << 9)",
                         texts["kernel"], count=1, flags=re.M)
    if t["kernel"] == texts["kernel"] or not reported(t, go_text, "ext flag members"):
        missed.append("a kernel ext flag member no mirror defines")
    t = dict(texts)
    t["pouch-env"] = re.sub(r"^(\+#define\s+POUCH_SPAWN_EXT_ENV\s+\(1u\s*<<\s*)\d+",
                            r"\g<1>3", texts["pouch-env"], count=1, flags=re.M)
    if t["pouch-env"] == texts["pouch-env"] or not reported(t, go_text, "ext flag member ENV"):
        missed.append("a pouch ext flag member at the wrong bit")
    t = dict(texts)
    t["pouch-cwd"] = re.sub(r"^(\+#define\s+POUCH_SPAWN_EXT_CWD\s+\(1u\s*<<\s*)\d+",
                            r"\g<1>1", texts["pouch-cwd"], count=1, flags=re.M)
    if t["pouch-cwd"] == texts["pouch-cwd"] or not reported(t, go_text, "ext flag member CWD"):
        missed.append("pouch's cwd flag at the wrong bit")
    t = dict(texts)
    t["pouch-job"] = re.sub(r"^(\+#define\s+POUCH_SPAWN_EXT_JOB\s+\(1u\s*<<\s*)\d+",
                            r"\g<1>4", texts["pouch-job"], count=1, flags=re.M)
    if t["pouch-job"] == texts["pouch-job"] or not reported(t, go_text, "ext flag member JOB"):
        missed.append("pouch's job flag at the wrong bit")
    t = dict(texts)
    t["pouch-root"] = re.sub(r"^(\+#define\s+POUCH_SPAWN_EXT_ROOT\s+\(1u\s*<<\s*)\d+",
                             r"\g<1>3", texts["pouch-root"], count=1, flags=re.M)
    if t["pouch-root"] == texts["pouch-root"] or not reported(t, go_text, "ext flag member ROOT"):
        missed.append("pouch's root flag at the wrong bit")
    for label, old, new in (("libt", "T_SPAWN_ROOT_CONFINED          (1u << 1)", "T_SPAWN_ROOT_CONFINED          (1u << 2)"),
                            ("libthyla-rs", "pub const T_SPAWN_ROOT_CONFINED: u32 = 1 << 1;", ""),
                            ("pouch-root", "POUCH_SPAWN_ROOT_CONFINED 2u", "POUCH_SPAWN_ROOT_CONFINED 1u"),
                            ("kernel", "(SPAWN_ROOT_NONE | SPAWN_ROOT_CONFINED)", "(SPAWN_ROOT_NONE)")):
        t = dict(texts)
        t[label] = texts[label].replace(old, new)
        if t[label] == texts[label] or not reported(t, go_text, "root flag"):
            missed.append(f"{label}: a root flag missing or at another bit")
    t = dict(texts)
    t["pouch-account"] = re.sub(r"^(\+#define\s+POUCH_SPAWN_EXT_ACCOUNT\s+\(1u\s*<<\s*)\d+",
                                r"\g<1>1", texts["pouch-account"], count=1, flags=re.M)
    if t["pouch-account"] == texts["pouch-account"] or not reported(t, go_text, "ext flag member ACCOUNT"):
        missed.append("pouch's account flag at the wrong bit")
    t = dict(texts)
    t["pouch-series"] = texts["pouch-series"] + "\n-#define POUCH_SPAWN_EXT_ENV (1u << 2)\n+#define POUCH_SPAWN_EXT_ENV (1u << 3)\n"
    if not reported(t, go_text, "edits a spawn mirror"):
        missed.append("a later pouch patch that edits a spawn mirror")
    t = dict(texts)
    t["kernel-errno"] = re.sub(r"^(#define\s+T_E_2BIG\s+)7\b", r"\g<1>8", texts["kernel-errno"],
                               count=1, flags=re.M)
    if t["kernel-errno"] == texts["kernel-errno"] or not reported(t, go_text, "T_E_2BIG is 8"):
        missed.append("a kernel T_E value pouch returns as a Linux errno, renumbered")
    first_va = next(n for n, _, _, _ in kernel_layout(texts["kernel"])[0]
                    if n.endswith("_va"))
    t = dict(texts)
    t["kernel"] = re.sub(r"\b%s\b" % first_va, first_va[:-3], texts["kernel"])
    if t["kernel"] == texts["kernel"] or not reported(t, go_text, "neither named *_va"):
        missed.append(f"a kernel address field ({first_va}) without its _va suffix")
    return missed


def main():
    texts = {KERNEL[0]: (ROOT / KERNEL[1]).read_text()}
    for label, rel, _, _ in MIRRORS:
        texts[label] = (ROOT / rel).read_text()
    for label, rel in TAIL_SOURCES.items():
        texts[label] = (ROOT / rel).read_text()
    series_dir = ROOT / POUCH_SERIES
    names = [ln.strip() for ln in (series_dir / "series").read_text().splitlines()
             if ln.strip() and not ln.lstrip().startswith("#")]
    texts["pouch-series"] = "\n".join((series_dir / n).read_text() for n in names
                                       if n not in POUCH_MIRROR_PATCHES)
    texts["kernel-errno"] = (ROOT / KERNEL_ERRNO).read_text()
    gofork = pathlib.Path(os.environ.get(
        "GOFORK", str(pathlib.Path.home() / "projects" / "go-thylacine")))
    go_path = gofork / GO_REL
    go_text = go_path.read_text() if go_path.is_file() else None

    # The real comparison first: the self-test's mutations are measured against
    # a passing baseline, and on a failing one a mutation can undo the fault
    # (swapping an already-swapped pair back) and read as blindness.
    try:
        kernel, errs = check(texts, go_text)
        if errs:
            print("spawn-args mirror check: FAILED -- struct sys_spawn_args or "
                  "a mirror of it breaks a rule:", file=sys.stderr)
            for e in errs:
                print(f"  {e}", file=sys.stderr)
            return 1
        missed = self_test(texts, go_text)
    except CheckError as e:
        print(f"spawn-args mirror check: CANNOT CHECK\n{e}", file=sys.stderr)
        return 1
    if missed:
        print("spawn-args mirror check: the check is BLIND to: "
              + "; ".join(missed), file=sys.stderr)
        return 1
    checked = [m[0] for m in MIRRORS]
    tails = "; ".join(f"{k} ok ({', '.join(m[0] for m in ms)})" for k, ms in EXT_TAILS)
    goline = (f"go fork ok (offsets, sizes, pointer-typed addresses; {go_path})"
              if go_text is not None
              else f"go fork SKIPPED ({go_path} absent)")
    lay, size = kernel
    print(f"spawn-args mirror check: kernel {size} B / {len(lay)} fields, every "
          f"u64 classified; "
          f"{len(checked)} in-tree mirrors ok ({', '.join(checked)}); {goline}; "
          f"tails: {tails}; ext flag members + mask ok (libt, libthyla-rs), "
          f"bits ok ({', '.join(EXT_FLAG_SUBSETS)}); no other pouch patch edits a "
          f"mirror; kernel T_E values pouch returns ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
