#!/usr/bin/env python3
"""The kernel stack gate: what the deepest call chain of a thread uses of its 16 KiB.

A kernel stack that overflows faults on its guard and ends the machine, and which chain
is the deepest is not visible in any one function: a buffer of 200 bytes in a helper
adds to every chain above it. So the built kernel is measured, on every build.

What is added up, from the linked ELF:

  a thread that came from user mode    the exception frame, the deepest chain below the
                                       functions vectors.S calls for it, and what the
                                       thread's own start left under the frame (0 where
                                       userland_enter resets the stack pointer)
  a kernel thread                      the deepest chain below its entry function
  an interrupt on top of either        a second exception frame and the deepest chain of
                                       the handlers, or of the preemption that follows
  a page fault inside a user copy      a third, and the chain of the demand pager; every
                                       uaccess_* function may take one

The sum has to leave MARGIN of the stack free.

A frame is the sum of what a function takes off sp in its body. A direct call is read off
the branch. An indirect call is found by its source line (llvm-symbolizer), and what it
can reach by the slot's name there: the functions that slot is ever set to in the source,
a parameter's by what the callers hand over. One that finds no origin FAILS the gate; it
is not left out. A call the compiler merged from several lines (line 0) counts for every
indirect call of its function.

What a graph cannot know stands in the tables below, each row with its reason, and a row
that names nothing any more, or changes nothing, fails too. A function counts once in a
chain, but for those AGAIN names (and once again below what ONCE names): a ring of calls that
a thread goes round more often than that, and that AGAIN does not have, is counted too low. Calls that end the machine are not
followed: the dump may use the rest.

Not covered: the boot CPUs' own stacks (start.S, smp.c) and kernel/test/.

  check-kernel-stack.py --elf ELF [--show [FUNCTION...]]
  check-kernel-stack.py --self-test
"""
import argparse
import bisect
import collections
import itertools
import os
import pathlib
import random
import re
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
MARGIN = 3 * 1024

# vectors.S's calls. EL0: below the exception frame at the top of a thread's stack. IRQ:
# below a second frame, wherever the thread was. FAULT: a fault inside the kernel.
EL0 = ["exception_sync_lower_el", "preempt_check_irq", "el0_return_die_check",
       "el0_return_stop_check", "notes_deliver_at_el0_return", "el0_birth_park",
       "sched_finish_task_switch", "el0_birth_frame_init"]
IRQ = ["exception_irq_curr_el", "preempt_check_irq"]
FAULT = "exception_sync_curr_el"
DEADLY = ["exception_unexpected", "kstack_overflow_fault", "_torpor", "el1h_sync_overflow"]
ENTER = ["userland_enter", "userland_enter_held"]

# Functions that take a new thread's entry function, by that parameter's name.
THREADS = ["thread_create", "thread_create_with_arg", "thread_create_kthread_for"]

# What the compiler names a piece of code that it took out of several functions.
SHARED = re.compile(r"OUTLINED_FUNCTION_\d+")

# Not followed: they do not come back.
ENDS = ["extinction", "extinction_with_addr", "__stack_chk_fail"]

# Assembly that calls through a register, and what stands for it here.
ASM = {
    "_el1_main": "the boot CPU's jump to C, on the boot stack",
    "secondary_entry": "a secondary CPU's jump to C, on its boot stack",
    "thread_trampoline": "a kernel thread's entry: THREADS",
}
# Assembly that sets sp from a register.
SP = {
    "_start", "_el1_main", "secondary_entry", "secondary_entry_el1", "cpu_switch_context",
    "el1h_sync", "el1h_sync_overflow", "userland_enter", "userland_enter_held",
}

# (caller, prefix, reason): of an indirect call's targets only those are meant.
ONLY = [
    ("spoor_transport_send", "devpipe_", "an attach takes pipe ends alone"),
    ("spoor_transport_recv", "devpipe_", "an attach takes pipe ends alone"),
    ("spoor_transport_recv_ready", "devpipe_", "an attach takes pipe ends alone"),
]
# (function, slots, reason): what is never reached below the function: "SLOT -P Q" is every
# function a Dev has for SLOT, but those whose name begins with P or Q; "=F" is F itself.
# Of pipes the ends of a pipe mount: whoever holds the last file or directory of its session
# closes them.
_FILES = ["close -dev9p_ devramfs_ devpipe_", "fd_close"]
_DIRS = ["close -dev9p_ devramfs_ devpipe_ devproc_ devctl_ devsrv_ dev_ devenv_ devhw_ devpci_", "fd_close"]
NEVER = [
    ("stalk_resolve", _DIRS, "a walk holds directories, mount sources and session roots"),
    ("stalk_cross_src", _DIRS, "a mount's source is a directory"),
    ("union_list_unref", _DIRS, "a union is made of directories"),
    ("p9_attached_unref", _DIRS, "a session holds its root"),
    ("wb_holders_land", _FILES + ["=union_list_unref"], "a holder is an open 9P file"),
    ("wb_holders_queue", _FILES + ["=union_list_unref"], "a holder is an open 9P file"),
    ("spoor_unkeep", _FILES + ["=union_list_unref"], "what a mapping or a writeback keeps is a file"),
    ("burrow_free_counted", _FILES + ["=union_list_unref"], "a mapping's source is a file"),
    ("dev9p_lock_flush_job_release", _FILES, "the job holds a 9P file"),
    ("spoor_transport_close", ["close -devpipe_", "fd_close", "handover"], "an attach takes pipe ends alone"),
    (FAULT, ["read -dev9p_ devramfs_", "=poll_readable"], "only a file backs a mapping, never a terminal"),
    ("syscall_dispatch", ["=preempt_check_irq"], "it returns at once under Thread.in_syscall"),
    ("viv_poll_translated", ["=sys_resolve_in_cwd"], "it opens its sockets' `ready`, and /net/... is absolute"),
    ("sys_open_create_kpath_how", ["=sys_resolve_in_cwd"], "it has joined the path before it opens it"),
    ("dev9p_reclaim", ["=attached_destroy_inner"], "whose walk wants a number holds the session"),
    ("p9_attached_unhold", ["=attached_destroy_inner"], "the file that is handed over holds its session"),
    ("attached_let_go", ["=attached_destroy_inner", "=p9_attached_unhold"],
     "the caller's reference keeps the session, and the cache's files of it are no holders"),
    ("loom_sqpoll_main", ["=loom_dir_meet_mounts", "=loom_dir_mutation_gate"], "a poll thread refuses an op that changes a directory before either"),
    ("loom_dir_meet_mounts", ["=dir_entry_of_path"], "a ring gives a component of its own, never a path"),
    ("weft_binding_clunk_unmap", ["=image_cache_reclaim_dev", "=image_cache_reclaim_unnamed", "=burrow_free_counted"], "the binding holds the ring's memory"),
    ("weft_binding_release", ["=image_cache_reclaim_dev", "=image_cache_reclaim_unnamed", "=spoor_unkeep", "=spoor_clunk"], "a ring's memory is no file's"),
]
# (functions, times, reason): how often each of them may be in one chain.
AGAIN = [
    (["sys_resolve_kpath_for_proc"], 2, "a relative path is joined to the working directory and resolved again"),
    (["spoor_clunk", "spoor_last_ref_gone", "dev9p_close", "p9_attached_unref", "p9_attached_unref_unheld"], 3,
     "a session's last file ends the session that took its place, and that one's last holder lets the "
     "image cache's files of it go"),
    (["attached_destroy_inner"], 2, "the one that took its place ends below it"),
    (["image_cache_reclaim_dev", "idle_leave", "burrow_free_counted", "spoor_unkeep"], 2,
     "the last image of a dead session ends it, and the one that took its place lets its images go"),
    (["burrow_unref", "burrow_unref_charged"], 3,
     "the drop that leaves an image to the cache alone sends the cache for it, and then as above"),
    (["free_pages"], 2, "a block's last page can let its account go, and that a page of the slab's"),
]
# (function, functions, reason): of those AGAIN names, which are at most once in what is below the function.
_IMAGE = ["image_cache_reclaim_dev", "idle_leave", "burrow_free_counted", "spoor_unkeep", "burrow_unref", "burrow_unref_charged"]
ONCE = [
    ("dev9p_reclaim", _IMAGE, "whose walk wants a number holds the session, so none of its images is the last"),
    ("p9_attached_unhold", _IMAGE, "the file that is handed over holds its session, so none of its images is the last"),
    ("attached_let_go", _IMAGE, "the caller's reference holds the session, so none of its images is the last"),
]
# (caller, callee, reason): the reference the caller drops there is never the last one, so
# nothing is freed below it.
HELD = [
    ("dev9p_poll_arm", "p9_attached_unref", "the polled file holds its session"),
    ("dev9p_poll_snapshot_release", "p9_attached_unref", "the polled file holds its session"),
    ("poll_readable", "handle_put", "the reader holds the terminal through its read"),
]


def blank(text):
    """Comments, literals and attributes become spaces; every offset and line stays."""
    def f(m):
        s = m[0]
        if s[0] == "/":
            return re.sub(r"[^\n]", " ", s)
        return s[0] + " " * (len(s) - 2) + s[-1]
    text = re.sub(r"//[^\n]*|/\*.*?\*/|\"(?:\\.|[^\"\\\n])*\"|'(?:\\.|[^'\\\n])*'", f, text,
                  flags=re.S)
    return re.sub(r"__attribute__\s*\(\((?:[^()]|\([^()]*\))*\)\)", lambda m: re.sub(r"[^\n]", " ", m[0]), text)


_PAIR = {o + c: re.compile("[" + re.escape(o + c) + "]") for o, c in ("()", "{}")}


def closing(t, i, pair="()"):
    """The offset behind the bracket that closes the one opened before `i`."""
    depth = 1
    for m in _PAIR[pair].finditer(t, i):
        depth += 1 if m[0] == pair[0] else -1
        if not depth:
            return m.end()
    return len(t)


def split(t):
    """An argument list's parts."""
    parts, depth, start = [], 0, 0
    for i, ch in enumerate(t):
        depth += (ch in "([{") - (ch in ")]}")
        if ch == "," and not depth:
            parts.append(t[start:i])
            start = i + 1
    return [x.strip() for x in parts + [t[start:]]]


def choices(x):
    """What an expression may be: both arms of every choice, without the outer brackets."""
    x = x.strip()
    while x[:1] == "(" and closing(x, 1) == len(x):
        x = x[1:-1].strip()
    depth, q = 0, None
    for i, ch in enumerate(x):
        depth += (ch in "([{") - (ch in ")]}")
        if depth:
            continue
        if ch == "?" and q is None:
            q, inner = i, 0
        elif ch == "?":
            inner += 1
        elif ch == ":" and q is not None:
            if not inner:
                return choices(x[q + 1:i]) + choices(x[i + 1:])
            inner -= 1
    return [x]


def in_test(path):
    return path.startswith("kernel/test/")


Fn = collections.namedtuple("Fn", "file name params text body")
Value = collections.namedtuple("Value", "struct var text file func")    # struct "?": not known

# `int (*const volatile NAME[3])(`, and the member path before a last name.
POINTER = r"\(\s*\*\s*(?:(?:const|volatile)\s+)*(\w+)\s*(?:\[[^\]]*\]\s*)*\)\s*\("
PATH = r"(?:\w+(?:\[[^\]]*\])?(?:->|\.))"


class Source:
    """The kernel's C, as far as a function pointer's origin needs it."""
    DIRS = ("kernel", "mm", "lib", "arch/arm64", "kernel/include/thylacine", "kernel/test")

    def __init__(self, texts):
        self.asm = {n for f, t in texts.items() if f.endswith(".S") for n in re.findall(r"(?m)^(\w+):", t)}
        self.text = {f: blank(t) for f, t in texts.items() if not f.endswith(".S")}
        self.fns = collections.defaultdict(list)
        self.has = collections.defaultdict(set)     # slot -> the structs that declare it
        self.member = collections.defaultdict(set)  # member -> the structs it may be
        self.slots = collections.defaultdict(set)   # slot -> what is put there
        self.sets = collections.defaultdict(set)    # variable -> what is put there
        self.made = collections.defaultdict(set)    # struct -> (name, file) its positional initializers hold
        self.calls = collections.defaultdict(list)  # function -> (arguments, file, function)
        self.taken = set()                          # the functions a pointer is ever set to
        self.types = {n for t in self.text.values() for n in re.findall(r"\btypedef\b[^;{}()]*" + POINTER, t)}
        for f, t in self.text.items():
            self._functions(f, t)
            self._structs(f, t)
        for f, t in self.text.items():
            self._initializers(f, t)
            for m in re.finditer(r"(?m)^#\s*define\b(?:[^\n]*\\\n)*[^\n]*", t):
                self._calls(m[0], (f, ""))
        for fn in [x for v in self.fns.values() for x in v]:
            self._body(fn)
        for v in list(self.slots.values()) + list(self.sets.values()):
            self.taken |= {x.text.lstrip("& ") for x in v if x.text.lstrip("& ") in self.fns}

    @classmethod
    def read(cls, root):
        texts = {}
        for d in cls.DIRS:
            for p in sorted(pathlib.Path(root, d).glob("*.[chS]")):
                texts[f"{d}/{p.name}"] = p.read_text(encoding="utf-8")
        return cls(texts)

    def _functions(self, f, t):
        for m in re.finditer(r"(?m)^[A-Za-z_][^;{}()#=]*?\b(\w+)\s*\(", t):
            i = closing(t, m.end())
            r = re.match(r"\s*\{", t[i:i + 400])
            if not r:
                continue
            params = []
            for a in split(t[m.end():i - 1]):
                x = re.search(POINTER, a) or re.search(r"(\w+)\s*(?:\[[^\]]*\]\s*)*$", a)
                params.append(x[1] if x else "")
            b = i + r.end()
            self.fns[m[1]].append(Fn(f, m[1], params, t[m.end():i], t[b:closing(t, b, "{}")]))

    def _structs(self, f, t):
        for m in re.finditer(r"struct\s+(\w+)\s*\{", t):
            b = t[m.end():closing(t, m.end(), "{}")]
            for k in re.findall(POINTER, b) + [k for ty, k in re.findall(r"\b(\w+)\s+(\w+)\s*;", b)
                                               if ty in self.types]:
                self.has[k].add(m[1])
            for ty, k in re.findall(r"struct\s+(\w+)[\s*]+(?:const\s+)?(\w+)\s*(?:\[[^\]]*\]\s*)*;", b):
                self.member[k].add(ty)

    def _put(self, slot, ty, *rest):
        """An origin of `slot`, unless it is another struct's member of that name."""
        ty = ty if isinstance(ty, set) else {ty or "?"}
        if slot in self.has and ("?" in ty or ty & self.has[slot]):
            self.slots[slot].add(Value(ty.pop() if len(ty) == 1 else "?", *rest))

    def _initializers(self, f, t):
        made = (r"(?:struct\s+(\w+)\s+(\w+)\s*(?:\[\w*\]\s*)?=\s*|"
                r"\(\s*(?:const\s+)?struct\s+(\w+)\s*(?:\[\])?\s*\)\s*)\{")
        for m in re.finditer(made, t):
            b = t[m.end():closing(t, m.end(), "{}")]
            depth = 0
            for x in re.finditer(r"[{}]|\.(\w+)\s*=(?!=)\s*", b):
                if x[1]:
                    i = x.end()
                    v = split(b[i:i + 400].split(";")[0])[0].split("}")[0] if b[i:i + 1] != "{" else "{"
                    if v != "{":
                        self._put(x[1], "?" if depth else m[1] or m[3], m[2] or "", v.strip(), f, "")
                else:
                    depth += 1 if x[0] == "{" else -1
            if not re.search(r"(?:^|[{,])\s*\.\w+\s*=", b):
                for x in re.findall(r"(?<![\w.>])(\w+)\b(?!\s*\()", b):
                    self.made[m[1] or m[3]].add((x, f))
        for m in re.finditer(r"(?m)^[A-Za-z_][^;{}()]*" + POINTER + r"[^;{}=]*=\s*([^;{]+);", t):
            self.sets[m[1]].add(Value("", "", m[2].strip(), f, ""))

    def _calls(self, t, at):
        for m in re.finditer(r"\b(\w+)\s*\(", t):
            if m[1] in self.fns:
                self.calls[m[1]].append((split(t[m.end():closing(t, m.end()) - 1]),) + at)

    def _type(self, fn, path):
        """The structs the last step of a member path may be."""
        n = re.search(r"(\w+)(?:\[[^\]]*\])?(?:->|\.)$", path)[1]
        if not re.fullmatch(PATH, path):
            return set(self.member.get(n, ())) or {"?"}
        decl = r"\bstruct\s+(\w+)[\s*]+(?:const\s+)?%s\b" % n
        return (set(re.findall(decl, fn.text + fn.body)) or
                set(re.findall("(?m)^[^;{}()\n]*" + decl, self.text[fn.file])) or
                set(re.findall(r"(?m)^\}\s*()%s\b" % n, self.text[fn.file])) or {"?"})

    def _body(self, fn):
        at = (fn.file, fn.name)
        for m in itertools.chain(
                re.finditer(r"(?:->|\.)(\w+)\s*=(?!=)\s*([^;]+);", fn.body),
                re.finditer(r"__atomic_(?:store|exchange)_n\s*\(\s*&[^,;]*?(?:->|\.)(\w+)\s*,\s*([^,;]+),", fn.body)):
            before = fn.body[max(0, m.start(1) - 160):m.start(1)]
            if m[1] in self.has and not re.search(r"[{,]\s*\.$", before):     # that is an initializer's
                path = re.search(r"%s+$" % PATH, before)
                self._put(m[1], self._type(fn, path[0]) if path else "?", "", m[2].strip(), *at)
        for n, v in (
                re.findall(r"(?<![\w.>])(\w+)\s*(?:\)\s*\([^;={}]*\)\s*)?=(?!=)\s*([^;]+);", fn.body) +
                re.findall(r"__atomic_(?:store|exchange)_n\s*\(\s*&(\w+)\s*,\s*([^,;]+),", fn.body)):
            self.sets[n].add(Value("", "", v.strip(), *at))
        self._calls(fn.body, at)

    def fn(self, name, file):
        v = self.fns.get(name, [])
        return next((x for x in v if x.file == file), v[0] if v else None)

    def elements(self, n, file):
        """What is put into the static array `n` of `file`; None unless each mention of it is an element by value."""
        t, out, seen = self.text.get(file, ""), [], 1
        if not re.search(r"(?m)^static\s[\w\s*]*\b%s\s*\[[^\]]*\]\s*;" % n, t):
            return None
        for fn in [x for v in self.fns.values() for x in v if x.file == file]:
            for m in re.finditer(r"\b%s\s*\[[^\[\]]*\](?:\s*=(?!=)\s*([^;]+);)?" % n, fn.body):
                seen += re.search(r"(?<!&)&\s*$", fn.body[:m.start()]) is None
                out += [Value("", "", m[1].strip(), file, fn.name)] if m[1] else []
        return out if seen == len(re.findall(r"\b%s\b" % n, t)) else None

    def is_file_scope(self, name, file):
        n = re.escape(name)
        return re.search(r"(?m)^[A-Za-z_][^;(){}]*\b%s\s*(?:\[|=|;)|"
                         r"^[A-Za-z_][^;{}()]*\(\s*\*\s*(?:(?:const|volatile)\s+)*%s\s*\)" % (n, n),
                         self.text.get(file, "")) is not None


class Resolver:
    """What a call through a pointer can reach, by every origin the source shows: a set, or
    None where one of them cannot be followed. What kernel/test/ sets adds nothing."""

    def __init__(self, source, known):
        self.s, self.known, self.memo = source, known, {}

    def _once(self, key, f, *a):
        if key not in self.memo:
            self.memo[key] = set()          # what asks for itself adds nothing
            self.memo[key] = f(*a)
        return self.memo[key]

    def slot(self, recv, slot):
        return self._once((recv, slot), self._slot, recv, slot)

    def name(self, n, file, func):
        return self._once((n, file, func), self._name, n, file, func)

    def _all(self, values):
        out = set()
        for x in values:
            v = set() if in_test(x.file) else self._value(x.text, x.file, x.func)
            if v is None:
                return None
            out |= v
        return out

    def _value(self, x, file, func):
        x = re.sub(r"^\((?:const\s+)?(?:struct\s+)?\w+[\s*]*(?:\(\s*\*\s*\)\s*\([^()]*\))?\)\s*(?=[\w&(])", "", x)
        c = choices(x)
        if len(c) > 1:
            return self._all([Value("", "", v, file, func) for v in c])
        x = c[0]
        if re.fullmatch(r"NULL|0", x):
            return set()
        m = re.fullmatch(r"&?\s*(\w+)", x)
        if m:
            if m[1] in self.known:
                return {m[1]}
            if m[1] in self.s.fns:
                return set()                # the compiler left none: no pointer holds it
            return self.name(m[1], file, func)
        m = re.fullmatch(r"(%s+)(\w+)" % PATH, x)
        if m:
            return self.slot(m[1], m[2])
        m = re.match(r"__atomic_(?:load|exchange)_n\s*\(\s*&(%s*)(\w+)\s*," % PATH, x)
        if m:
            return self.slot(m[1], m[2]) if m[1] else self.name(m[2], file, "")
        return None

    def _slot(self, recv, slot):
        c = self.s.slots.get(slot, set())
        base = re.fullmatch(r"(\w+)\.", recv)
        one = {x for x in c if base and x.var == base[1]}
        dev = {x for x in c if x.struct == "Dev"}
        if one:
            c = one
        elif "Dev" in self.s.has.get(slot, ()) and re.search(r"(?:\bdev|\bd|\bcd)(?:->|\.)$", recv):
            c = dev
        elif c - dev:
            c = c - dev
        if c:
            return self._all(c)
        return {x for ty in self.s.has.get(slot, ()) for x, f in self.s.made.get(ty, ())
                if x in self.known and not in_test(f)} or None

    def _name(self, n, file, func):
        fn = self.s.fn(func, file) if func else None
        c = {x for x in self.s.sets.get(n, ()) if x.file == file and x.func == func}
        if fn and n in fn.params:
            if func in self.s.taken:
                return None                 # who calls it through a pointer hands over what?
            i = fn.params.index(n)
            c |= {Value("", "", a[i], f, g) for a, f, g in self.s.calls.get(func, ()) if i < len(a)}
        elif not c and self.s.is_file_scope(n, file):
            c = self.s.sets.get(n, ())
        return self._all(c) if c else None

    def _element(self, n, file):
        c = self.s.elements(n, file)
        return self._all(c) if c else None

    def call(self, file, func, text):
        """The targets of the call that `text` begins with, seen in `func`; and its name."""
        m = re.match(r"(%s*)(\w+)(\[[^\]]*\])?\s*\(" % PATH, text)
        if not m:
            return None, text[:40].strip()
        if m[3]:
            return None if m[1] else self._once((m[2], file, "[]"), self._element, m[2], file), m[1] + m[2] + m[3]
        return self.slot(m[1], m[2]) if m[1] else self.name(m[2], file, func), m[1] + m[2]


class Func:
    __slots__ = ("name", "frame", "to", "sites", "sp", "resets")

    def __init__(self, name):
        self.name, self.frame, self.to, self.sites, self.sp, self.resets = name, 0, set(), [], [], False


def parse(lines):
    """The functions of an `llvm-objdump -d --no-show-raw-insn`, by address."""
    fns, cur, hist = {}, None, []
    for l in lines:
        if l.endswith(">:"):
            m = re.match(r"([0-9a-f]+) <(.+)>:$", l)
            if m:
                cur, hist = fns.setdefault(int(m[1], 16), Func(m[2])), []
            continue
        m = re.match(r"\s*([0-9a-f]+):\s+(\S+)\s*(.*)$", l)
        if not m or cur is None:
            continue
        op, arg = m[2], m[3]
        if op == "sub" and arg.startswith("sp, sp, #"):
            k = re.match(r"sp, sp, #(\w+)(, lsl #12)?", arg)
            cur.frame += int(k[1], 0) << (12 if k[2] else 0)
        elif op.startswith("st") and "[sp, #-" in arg and arg.endswith("]!"):
            cur.frame += int(re.search(r"\[sp, #-(\w+)\]!", arg)[1], 0)
        elif arg.startswith("sp, ") and "#" not in arg:
            cur.sp.append(f"{op} {arg}")
            cur.resets = cur.resets or not cur.frame
        elif op[:3] == "blr" or op[:3] == "bra" or op == "br":
            reg = arg.split(",")[0]
            made = [h for h in hist[-16:] if re.match(reg + r"\b", h[1])]
            # A switch's table: the register is the sum of a base and an entry.
            if op[:3] == "blr" or not (made and made[-1][0] == "add"):
                cur.sites.append(int(m[1], 16))
        elif op[0] == "b" or op[:2] in ("cb", "tb"):
            k = re.search(r"0x([0-9a-f]+) <", arg)
            if k:
                cur.to.add(int(k[1], 16))
        hist.append((op, arg))
    return fns


class Kernel:
    """The call graph, and what is wrong with it (`bad`)."""

    def __init__(self, fns, where, source, only=ONLY, never=NEVER, held=HELD, again=AGAIN, once=ONCE):
        # where: site -> [(function, file, line, column)], innermost first
        self.f, self.bad, self.memo, self.used = fns, [], {}, set()
        self.solved, self.guess, self.bit, self.mine, self.many = collections.defaultdict(list), {}, {}, {}, 0
        self.by = collections.defaultdict(list)
        for a, f in fns.items():
            self.by[f.name].append(a)
        self.res = Resolver(source, set(self.by))
        self.source = source
        starts = sorted(fns)
        self.to = {}
        for a, f in fns.items():
            r = {starts[bisect.bisect_right(starts, x) - 1] for x in f.to if x >= starts[0]}
            if f.name in ENTER:             # its end is the return to user mode, inside another symbol
                r &= f.to
            self.to[a] = r - {a}
        # The source is asked whom a function calls, so one that calls nobody needs none: the atomic
        # helpers, which a macro writes, where the compiler keeps them as functions. Nor does a piece
        # that several functions have in common and the compiler made one (-moutline, the suite's): its
        # frame and its calls are read like any other's, and an indirect one has its line.
        self.bad += [f"{n} is in the kernel, and neither in the C nor in the assembly this reads"
                     for n in self.by if n not in source.fns and n not in source.asm and not SHARED.fullmatch(n) and
                     any(not SHARED.fullmatch(fns[b].name) for a in self.by[n] for b in self.to[a])]
        self.indirect = 0
        for a, f in fns.items():
            self._sites(a, f, where, only)
        self._rows(only, never)
        for caller, callee, _ in held:
            pairs = [(a, c) for a in self.by.get(caller, ()) for c in self.by.get(callee, ())
                     if c in self.to[a]]
            if not pairs:
                self.bad.append(f"HELD: {caller} does not call {callee}")
            for a, c in pairs:
                self.to[a].remove(c)
                self._node(f"{callee} (held)", self.f[c].frame, [a], ())
        self.times = {}
        for names, n, _ in again:
            for name in names:
                if name not in self.by:
                    self.bad.append(f"AGAIN names {name}, which is gone")
                self.times.update((a, n) for a in self.by.get(name, ()))
        self.once, self.lone = {}, []
        for top, names, _ in once:
            if top not in self.by:
                self.bad.append(f"ONCE names {top}, which is gone")
            for name in names:
                more = {a: sum(self._bits(a)) for a in self.by.get(name, ()) if self.times.get(a, 1) > 1}
                if not more:
                    self.bad.append(f"ONCE {top}: AGAIN does not have {name}")
                self.lone.append((top, name, set(more)))
                for a in self.by.get(top, ()):
                    self.once.setdefault(a, []).extend(more.values())
        for f in fns.values():
            if f.sp and f.name not in SP and not self._of_test(f):
                self.bad.append(f"{f.name} sets sp from a register ({f.sp[0]}): its frame cannot be read")

    def _of_test(self, f):
        return any(in_test(x.file) for x in self.source.fns.get(f.name, ())) and \
            all(in_test(x.file) for x in self.source.fns.get(f.name, ()))

    def _sites(self, a, f, where, only):
        found, blind = set(), []
        for s in f.sites:
            fr = where[s]
            func, file, line, col = fr[0]
            if in_test(file) or in_test(fr[-1][1]):
                continue
            if file.endswith(".S"):
                if f.name not in ASM:
                    self.bad.append(f"{f.name} ({file}:{line}) calls through a register: name it in ASM")
                continue
            self.indirect += 1
            if not line:
                blind.append((func, file))
                continue
            text = "\n".join(self.source.text.get(file, "").split("\n")[line - 1:line + 1])[max(col - 1, 0):]
            v, what = self.res.call(file, func, text)
            if v is None:
                self.bad.append(f"{f.name}: the call `{what}` ({file}:{line}) has no origin the source shows")
                continue
            for caller, prefix, _ in only:
                if caller == func:
                    kept = {x for x in v if x.startswith(prefix)}
                    if kept and kept != v:
                        self.used.add(caller)
                    v = kept
            found |= v
        if blind and not found:
            self.bad.append(f"{f.name}: an indirect call without a line, and none beside it to stand for it")
        self.to[a] |= {x for n in found for x in self.by[n]}

    def _slot(self, row):
        if row[0] == "=":
            return {row[1:]} & set(self.by)
        slot, _, but = row.partition(" -")
        names = {v.text for v in self.source.slots.get(slot, ()) if v.struct == "Dev" and v.text in self.by}
        return {n for n in names if not but or not n.startswith(tuple(but.split()))}

    def _reaches(self, a, goal):
        seen, todo = {a}, [a]
        while todo:
            for c in self.to[todo.pop()]:
                if c in goal:
                    return True
                if c not in seen:
                    seen.add(c)
                    todo.append(c)
        return False

    def _rows(self, only, never):
        for caller, prefix, _ in only:
            if caller not in self.used:
                self.bad.append(f"ONLY {caller}: no call there has {prefix}* among others; drop the row")
        self.never, self.name, self.rows = {}, {}, []
        for top, below, _ in never:
            if top not in self.by:
                self.bad.append(f"NEVER names {top}, which is gone")
            for row in below:
                goal = {x for n in self._slot(row) for x in self.by[n]}
                self.rows.append((top, row, goal))
                for a in self.by.get(top, ()):
                    self.never[a] = self.never.get(a, 0) | sum(self.name.setdefault(x, 1 << len(self.name)) for x in goal)

    def stale(self):
        """The rows that keep nothing out."""
        for top, row, goal in self.rows:
            if self.by.get(top) and not any(self._reaches(a, goal) for a in self.by[top]):
                self.bad.append(f"NEVER {top}: reaches nothing of `{row}` anyway; drop it")
        for a in self.times:
            if not self._reaches(a, {a}):
                self.bad.append(f"AGAIN {self.f[a].name}: nothing below it calls it; drop it")
        for top, name, goal in self.lone:
            if goal and self.by.get(top) and not any(self._reaches(a, goal) for a in self.by[top]):
                self.bad.append(f"ONCE {top}: reaches no {name} anyway; drop it")

    def unused(self):
        """AGAIN's entries that no chain made: after the sums."""
        for a, n in self.times.items():
            had = self.deepest(a, count=a)[0]
            if had < n and self._reaches(a, {a}):
                self.bad.append(f"AGAIN {self.f[a].name}: {n} times, and no chain has it more than {had}; a function "
                                "between two of them is missing from the row, or the number is too high")

    def _node(self, name, frame, above, below):
        """A step the branches do not show."""
        f, key = Func(name), -1 - len(self.f)
        f.frame = frame
        self.f[key], self.to[key] = f, set(below)
        for a in above:
            self.to[a].add(key)

    def deepest(self, a, until=None, count=None):
        """(bytes, chain) of the deepest chain from `a`; with `until`, of those that end there; with
        `count`, how often that function is in the chain that has it most."""
        self._parts()
        ends = {x for n in ENDS for x in self.by.get(n, ())}
        goal = None if until is None else {x for n in until for x in self.by.get(n, ())}
        what = (until, count)

        def told(a, ban, path):
            """(is it known, the answer, what it is at most) by the answers for `a` so far. One that was
            allowed more is this one's as well if its chain has nothing that is not allowed here."""
            most = None
            for ban0, path0, r, held in self.solved[a, what]:
                if not (ban0 & ~ban or path0 & ~path):
                    if r is None or not ban & held[0] and (not path & ~path0 & held[1] or self._fits(r[1], path)):
                        return True, r, None
                    if most is None or r[0] < most:
                        most = r[0]
            return False, None, most

        def go(a, ban, path):
            ban, path = ban | self.never.get(a, 0), path & self.marks[a]
            key = (a, ban, path, what)
            if key in self.memo:
                return self.memo[key]
            known, r, _ = told(a, ban, path)
            if not known:
                best = (0, ()) if goal is None or a in goal else None
                todo = []
                if goal is None or a not in goal:
                    below = path | self._mark(a, path)
                    for m in self.once.get(a, ()):
                        left = m & ~below
                        below |= left & (left - 1)          # all that are left but one
                    todo = [c for c in self.to[a] if c not in ends and not ban & self.name.get(c, 0) and self._mark(c, below)]
                # The most promising first: the others may then be told off by what they are at most.
                for c in sorted(todo, key=lambda c: (-self.guess.get((c, what), 1 << 30), c)):
                    if best is not None:
                        most = told(c, ban | self.never.get(c, 0), below & self.marks[c])[2]
                        if most is not None and most <= best[0]:
                            continue
                    r = go(c, ban, below)
                    if r is not None and (best is None or r[0] > best[0]):
                        best = r
                # What `until` names is left, not returned from: its own frame is gone.
                own = int(a == count) if count is not None else 0 if goal is not None and a in goal else self.f[a].frame
                r = None if best is None else (best[0] + own, (a,) + best[1])
                held = (0, 0) if r is None else [sum({t.get(f, 0) for f in r[1]}) for t in (self.name, self.mine)]
                self.solved[a, what].append((ban, path, r, held))
                self.guess[a, what] = max(self.guess.get((a, what), 0), r[0] if r else 0)
            self.memo[key] = r
            return r
        return go(a, 0, 0)

    def _bits(self, a):
        """The marks of `a`, one for each time it may be in a chain."""
        if a not in self.bit:
            self.bit[a] = [1 << (self.many + i) for i in range(self.times.get(a, 1))]
            self.many += len(self.bit[a])
            self.mine[a] = sum(self.bit[a])
        return self.bit[a]

    def _mark(self, a, path):
        """What `path` holds for one more entry of `a`, or 0 if it has had them all."""
        return next((m for m in self._bits(a) if not path & m), 0)

    def _fits(self, chain, path):
        """Does a chain leave each function what `path` has had of it?"""
        return all(chain.count(f) <= sum(not path & m for m in self._bits(f)) for f in set(chain))

    def _parts(self):
        """marks[a]: the marks of the functions that `a` calls and that call it back."""
        if getattr(self, "marks", None):
            return
        self.marks, low, num, stack, on = {}, {}, {}, [], set()
        for root in self.to:
            if root in num:
                continue
            num[root] = low[root] = len(num)
            stack.append(root)
            on.add(root)
            work = [(root, iter(self.to[root]))]
            while work:
                v, it = work[-1]
                for w in it:
                    if w not in num:
                        num[w] = low[w] = len(num)
                        stack.append(w)
                        on.add(w)
                        work.append((w, iter(self.to[w])))
                        break
                    if w in on:
                        low[v] = min(low[v], num[w])
                else:
                    work.pop()
                    if work:
                        low[work[-1][0]] = min(low[work[-1][0]], low[v])
                    if low[v] == num[v]:
                        c = set()
                        while v not in c:
                            c.add(stack.pop())
                        on -= c
                        m = sum(sum(self._bits(w)) for w in c)
                        for w in c:
                            self.marks[w] = m

    def worst(self, names):
        r = [self.deepest(a) for n in names for a in self.by.get(n, ())]
        return max(r, default=(0, ()))

    def chain(self, c):
        return " > ".join(f"{self.f[a].name}:{self.f[a].frame}" for a in c)


def measure(k, stack, margin=MARGIN):
    """The sums, as [(what, bytes, chain)]; adds to k.bad what does not fit."""
    vectors = ["_exception_vectors", "el1h_sync"]
    for n in dict.fromkeys(vectors + EL0 + IRQ + [FAULT] + ENTER + THREADS):
        if not k.by.get(n):
            k.bad.append(f"no function {n}: this gate's lists are older than the kernel")
    vec = [a for n in vectors for a in k.by.get(n, ())]
    for a in vec + [a for n in ENTER for a in k.by.get(n, ())]:
        for c in k.to[a]:
            n = k.f[c].name
            if n not in EL0 + IRQ + [FAULT] + DEADLY + ENDS and c not in vec:
                k.bad.append(f"vectors.S calls {n}: put it in EL0, IRQ or DEADLY")
    ctx = k.context
    k._node("(a page fault)", ctx, [a for n in k.by if n.startswith("uaccess_") for a in k.by[n]],
            k.by.get(FAULT, ()))
    k.stale()
    irq = k.worst(IRQ)
    rows = [("an interrupt", ctx + irq[0], irq[1])]
    entries = set()
    for t in THREADS:
        for fn in k.source.fns.get(t, ()):
            entry = next((p for p in fn.params if p == "entry"), None)
            v = k.res.name(entry, fn.file, t) if entry else None
            if not v:
                k.bad.append(f"{t}: no thread's entry function is found")
            entries |= v or set()
    top = (0, ())
    for n in sorted(entries):
        r = k.worst([n])
        rows.append((f"kernel thread {n}", r[0] + rows[0][1], r[1]))
        if all(k.f[a].resets for e in ENTER for a in k.by.get(e, ())):
            continue
        for a in k.by[n]:
            left = k.deepest(a, tuple(ENTER))
            if left and left[0] > top[0]:
                top = left
    for n in EL0:
        r = k.worst([n])
        if r[1]:
            rows.append((f"from user mode, {n}", top[0] + ctx + r[0] + rows[0][1], top[1] + r[1]))
    k.unused()
    for what, size, chain in rows:
        if size > stack - margin:
            k.bad.append(f"{what}: {size} of {stack} bytes, {size - (stack - margin)} past the limit of "
                         f"{stack - margin}\n    {k.chain(chain)}")
    return rows


def tool(name):
    here = os.path.join(os.environ.get("LLVM_PREFIX", "/opt/homebrew/opt/llvm"), "bin", name)
    r = here if os.path.exists(here) else shutil.which(name)
    if not r:
        sys.exit(f"check-kernel-stack: no {name} (LLVM_PREFIX)")
    return r


def load(elf, root):
    r = subprocess.run([tool("llvm-objdump"), "-d", "--no-show-raw-insn", elf], capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"check-kernel-stack: llvm-objdump: {r.stderr.strip()[:200]}")
    fns = parse(r.stdout.split("\n"))
    sites = [s for f in fns.values() for s in f.sites]
    r = subprocess.run([tool("llvm-symbolizer"), "--obj=" + elf, "--inlines"], capture_output=True, text=True,
                       input="".join(f"{s:#x}\n" for s in sites))
    parts = r.stdout.strip().split("\n\n")
    if r.returncode or len(parts) != len(sites):
        sys.exit(f"check-kernel-stack: llvm-symbolizer answered {len(parts)} of {len(sites)} sites")
    where = {}
    for s, b in zip(sites, parts):
        b, fr = b.split("\n"), []
        for i in range(0, len(b) - 1, 2):
            path, line, col = b[i + 1].rsplit(":", 2)
            m = re.search(r"(?:^|/)((?:kernel|mm|lib|arch)/.*)$", os.path.relpath(path, root) if
                          path.startswith(str(root)) else path)
            fr.append((b[i], m[1] if m else path, int(line), int(col)))
        where[s] = fr
    k = Kernel(fns, where, Source.read(root))
    text = pathlib.Path(root, "arch/arm64/exception.h").read_text()
    k.context = int(re.search(r"#define\s+EXCEPTION_CTX_SIZE\s+(\w+)", text)[1], 0)
    text = pathlib.Path(root, "kernel/include/thylacine/thread.h").read_text()
    a, b = re.search(r"#define\s+THREAD_KSTACK_SIZE\s+\((\d+)\s*\*\s*(\d+)\)", text).groups()
    return k, int(a) * int(b)


# The self-test's kernel. A function is its steps: `N` takes N bytes off sp, `NAME` calls
# it, `*TEXT` is the indirect call that TEXT begins in its source (`*F/TEXT` in that of F,
# inlined; `*0` one without a line), `~NAME` a branch into its middle, `=LINE` stands as it
# is. CASES has the sums, by hand.
TINY = {
    "_exception_vectors": "exception_sync_lower_el exception_irq_curr_el preempt_check_irq el0_return_die_check "
                          "el0_return_stop_check notes_deliver_at_el0_return",
    "el1h_sync": "exception_sync_curr_el",
    "userland_enter": "=mov_sp,_x9 288 el0_birth_frame_init",
    "userland_enter_held": "=mov_sp,_x9 288 sched_finish_task_switch el0_birth_park",
    "exception_sync_lower_el": "16 sys_read sys_close",
    "sys_read": "96 *c->dev->read uaccess_store",
    "sys_close": "=add_x9,_x9,_x10 =br_x9",
    "uaccess_store": "",
    "ram_read": "=stp_x29,_x30,_[sp,_#-400]!",
    "pipe_read": "304",
    "exception_sync_curr_el": "32 ram_read",
    "exception_irq_curr_el": "48 *h(",
    "tick": "160",
    "worker": "512",
    "thunk": "736 userland_enter",
    **{n: "16" for n in THREADS + ["gic_attach", "boot"]},
    **{n: "32" for n in ["preempt_check_irq", "el0_return_die_check", "el0_return_stop_check", "extinction",
                         "notes_deliver_at_el0_return", "el0_birth_park", "sched_finish_task_switch",
                         "el0_birth_frame_init"]},
}
TINY_C = """
struct Dev { long (*read)(struct Spoor *c); long (*poke)(int n); };
struct Dev devram = { .read = ram_read, };
struct Dev devpipe = { .read = pipe_read, };
typedef void (*irq_fn)(unsigned n, void *arg);
struct irq_slot { irq_fn handler; void *arg; };
void gic_attach(unsigned n, irq_fn handler, void *arg) { struct irq_slot *slot = at(n); slot->handler = handler; }
void exception_irq_curr_el(void) { struct irq_slot *slot = at(1); irq_fn h = slot->handler; h(1, slot->arg); }
struct Thread *thread_create(struct Proc *p, void (*entry)(void)) { return make(p, entry); }
struct Thread *thread_create_with_arg(struct Proc *p, void (*entry)(void *), void *arg) { return make(p, entry); }
struct Thread *thread_create_kthread_for(struct Proc *p, void (*entry)(void *)) { return make(p, entry); }
void boot(void) {
    gic_attach(30, tick, 0);
    thread_create(0, worker); thread_create_with_arg(0, thunk, 0); thread_create_kthread_for(0, worker);
}
void sys_read(struct Spoor *c) { c->dev->read(c); uaccess_store(c); }
"""
# 288 a frame, 16 the entry, 96 sys_read, then the fault (288 + 32 + 400), 288 + 48 + 160 the interrupt.
BASE = 288 + 16 + 96 + (288 + 32 + 400) + (288 + 48 + 160)
HOOK = "struct Hook { void (*hook)(int n); };\nvoid sys_close(struct Hook *p, int n) { p->hook(n); }\n"
VIA = {"sys_close": "*p->hook(", "deep": "1000", "arm": "16"}     # sys_close reaches deep: BASE + 184
ROW = "a reason"
MANY = {**VIA, "sys_close": "*g_many[n](n)"}
ARRAY = "static irq_fn g_many[2];\nvoid sys_close(int n) { if (n && g_many[n]) g_many[n](n); }\n"

CASES = [
    # name, functions, C behind the rest, tables, the sum or a part of the one failure
    ("as it is", {}, "", {}, BASE),
    ("a deep frame", {"ram_read": "=sub_sp,_sp,_#0x4,_lsl_#12"}, "", {}, "from user mode, exception_sync_lower_el"),
    ("no fault in a copy", {"sys_read": "96 *c->dev->read"}, "", {}, 288 + 16 + 96 + 400 + 496),
    ("a deep handler", {"tick": "1000"}, "", {}, BASE + 840),
    ("a deep preemption", {"preempt_check_irq": "1000"}, "", {}, 2 * (288 + 1000)),
    ("a deep kernel thread", {"worker": "12900"}, "", {}, "kernel thread worker: 13396 of 16384 bytes, 84 past"),
    ("a deep birth park", {"el0_birth_park": "12600"}, "", {}, "from user mode, el0_birth_park"),
    ("a first entry that keeps its caller", {"userland_enter": "288 el0_birth_frame_init"}, "", {}, BASE + 736),
    ("one that resets too late", {"userland_enter": "288 =mov_sp,_x9 el0_birth_frame_init"}, "", {}, BASE + 736),
    ("one that ends inside the vectors", {"thunk": "12000 userland_enter",
     "userland_enter": "=mov_sp,_x9 288 el0_birth_frame_init ~_exception_vectors"}, "", {}, BASE),
    ("a tail call", {"sys_close": "=ldr_x2,_[x8] *p->hook(", "deep": "1000"},
     HOOK + "struct Hook a = { .hook = deep };", {}, BASE + 184),
    ("a call that ends the machine", {"ram_read": "400 extinction", "extinction": "9000"}, "", {}, BASE),
    ("a function that comes back to itself", {"ram_read": "400 again", "again": "64 ram_read"}, "", {}, BASE + 64),
    ("one that does so twice", {"ram_read": "400 again", "again": "64 ram_read"}, "", {"again": [(["ram_read"], 2, ROW)]},
     BASE + 64 + 400),
    ("and three times", {"ram_read": "400 again", "again": "64 ram_read"}, "",
     {"again": [(["ram_read", "again"], 3, ROW)]}, BASE + 64 + 2 * 464),
    ("a second way round that is another", {"ram_read": "400 one two", "one": "8 ram_read low", "two": "16 ram_read",
                                            "low": "300"}, "", {"again": [(["ram_read"], 2, ROW)]}, BASE + 16 + 400 + 8 + 300),
    ("two ways that differ in how often alone", {"sys_close": "ring far", "far": "100 left", "ring": "400 left right",
                                                 "left": "16 ring", "right": "8 ring"}, "",
     {"again": [(["ring"], 2, ROW)]}, 288 + 16 + 100 + 16 + 400 + 8 + 400 + 496),
    ("AGAIN more often than any chain has it", {"ram_read": "400 again", "again": "64 ram_read"}, "",
     {"again": [(["ram_read"], 3, ROW)]}, "AGAIN ram_read: 3 times, and no chain has it more than 2"),
    ("AGAIN for what does not come back", {}, "", {"again": [(["tick"], 2, ROW)]}, "AGAIN tick: nothing below"),
    ("AGAIN for what is gone", {}, "", {"again": [(["tock"], 2, ROW)]}, "AGAIN names tock"),
    ("twice, but once below another", {"ram_read": "8 ring", "ring": "400 again", "again": "64 ring"}, "",
     {"again": [(["ring", "again"], 2, ROW)], "once": [("ram_read", ["ring", "again"], ROW)]}, BASE - 400 + 8 + 464),
    ("once below, and once above it", {"ram_read": "400 again", "again": "64 ram_read low", "low": "8 ram_read"}, "",
     {"again": [(["ram_read"], 3, ROW), (["again"], 2, ROW)], "once": [("low", ["ram_read"], ROW)]}, BASE + 64 + 464 + 8 + 400),
    ("ONCE below what is gone", {"ram_read": "400 again", "again": "64 ram_read"}, "",
     {"again": [(["ram_read"], 2, ROW)], "once": [("tock", ["ram_read"], ROW)]}, "ONCE names tock"),
    ("ONCE for what AGAIN does not have", {"ram_read": "400 again", "again": "64 ram_read"}, "",
     {"again": [(["ram_read"], 2, ROW)], "once": [("ram_read", ["again"], ROW)]}, "AGAIN does not have again"),
    ("ONCE where it is not reached", {"ram_read": "400 again", "again": "64 ram_read"}, "",
     {"again": [(["ram_read"], 2, ROW)], "once": [("tick", ["ram_read"], ROW)]}, "ONCE tick: reaches no ram_read"),
    ("the longer way round a ring", {"sys_close": "one two", "one": "16 two low", "two": "16 one lower",
                                     "low": "1600", "lower": "1500"}, "", {}, 288 + 16 + 32 + 1600 + 496),
    ("the same ring from the other side", {"sys_close": "one two", "two": "16 one lower", "one": "16 two low",
                                           "low": "1600", "lower": "1500"}, "", {}, 288 + 16 + 32 + 1600 + 496),
    ("a call without a line", {"sys_read": "96 *0 uaccess_store"}, "", {}, "without a line"),
    ("one beside another", {"sys_read": "96 *0 *c->dev->read uaccess_store"}, "", {}, BASE),
    ("sp from a register", {"sys_close": "=mov_sp,_x3"}, "", {}, "sets sp from a register (mov sp, x3)"),
    ("assembly that calls through a register", {"entry_stub": "*0"}, None, {}, "name it in ASM"),
    ("a function the reader does not see", {"sys_close": "odd", "odd": "16 ram_read"}, None, {}, "neither in the C"),
    ("a piece the compiler shares", {"sys_close": "OUTLINED_FUNCTION_3", "OUTLINED_FUNCTION_3": "2000 ram_read"}, None, {},
     288 + 16 + 2000 + 400 + 496),
    ("such a piece in a function the reader does not see", {"sys_close": "odd", "odd": "2000 OUTLINED_FUNCTION_3",
                                                           "OUTLINED_FUNCTION_3": "16"}, None, {}, 288 + 16 + 2000 + 16 + 496),
    ("and that calls another as well", {"sys_close": "odd", "odd": "16 OUTLINED_FUNCTION_3 ram_read",
                                        "OUTLINED_FUNCTION_3": "16"}, None, {}, "neither in the C"),
    ("one that calls nobody", {"sys_close": "odd", "odd": "1000"}, None, {}, BASE + 184),
    ("one that calls through a register", {"sys_close": "odd", "odd": "16 *0"}, None, {}, "without a line"),
    ("a new call from the vectors", {"el1h_sync": "exception_sync_curr_el tick"}, "", {}, "vectors.S calls tick"),
    ("a new call from the first entry", {"userland_enter": "=mov_sp,_x9 288 el0_birth_frame_init tick"}, "", {},
     "vectors.S calls tick"),
    ("a name of these lists that is gone", {"thread_create": None}, "", {}, "no function thread_create:"),
    ("a thread whose entry is not known", {}, "void more(void) { thread_create(0, pick(1)); }", {},
     "thread_create: no thread's entry"),
    # Where a pointer comes from.
    ("a member by name", VIA, HOOK + "struct Hook a = { .hook = deep, };", {}, BASE + 184),
    ("a member by place", VIA, HOOK + "struct Hook a = { deep };", {}, BASE + 184),
    ("a member of a member", VIA, HOOK + "struct Big b = { .h = { .hook = deep }, };", {}, BASE + 184),
    ("an assignment", VIA, HOOK + "void arm(struct Hook *q) { q->hook = deep; }", {}, BASE + 184),
    ("a choice", VIA, HOOK + "void arm(struct Hook *q, int n) { q->hook = n ? (n > 1 ? 0 : (deep)) : NULL; }", {},
     BASE + 184),
    ("an assignment through an odd path", VIA, HOOK + "void arm(struct Hook **q) { (*q)->hook = deep; }", {}, BASE + 184),
    ("an initializer in a function", VIA, HOOK + "void arm(struct Hook *q) { q->hook = deep; "
     "struct Sig s = { .on = 1, .hook = count(1), }; }\nstruct Sig { long hook; int on; };", {}, BASE + 184),
    ("a cast", VIA, HOOK + "void arm(struct Hook *q) { q->hook = (void (*)(int))deep; }", {}, BASE + 184),
    ("an atomic store", VIA, HOOK + "void arm(struct Hook *q) { __atomic_store_n(&q->hook, deep, __ATOMIC_RELEASE); }",
     {}, BASE + 184),
    ("a parameter", VIA, HOOK + "void arm(struct Hook *q, void (*f)(int)) { q->hook = f; }\n"
     "void more(void) { arm(at(1), deep); }", {}, BASE + 184),
    ("a macro's argument", VIA, HOOK + "void arm(struct Hook *q, void (*f)(int)) { q->hook = f; }\n"
     "#define ARM(q) \\\n    arm(q, deep)\n", {}, BASE + 184),
    ("a member of a named type", VIA, HOOK.replace("void (*hook)(int n)", "irq_fn hook") +
     "void arm(struct Hook *q) { q->hook = deep; }", {}, BASE + 184),
    ("a variable", {**VIA, "sys_close": "*g_hook("}, "static void (*volatile g_hook)(int n) = deep;\n"
     "void sys_close(int n) { g_hook(n); }", {}, BASE + 184),
    ("a variable's copy", {**VIA, "sys_close": "*h("}, "static void (*g_hook)(int n);\nvoid arm(void) { g_hook = deep; }\n"
     "static __attribute__((noinline)) void sys_close(int n) { void (*h)(int) = __atomic_load_n(&g_hook, 0); h(n); }",
     {}, BASE + 184),
    ("another struct's member of that name", VIA, HOOK + "void arm(struct Hook *q, struct Sig *s) { q->hook = deep; "
     "s->hook = count(s); }\nstruct Sig { long hook; };", {}, BASE + 184),
    ("one variable's member", {**VIA, "sys_close": "*a.hook(", "low": "8"},
     "struct Hook { void (*hook)(int n); };\nstruct Hook a = { .hook = low };\nstruct Hook b = { .hook = deep };\n"
     "void sys_close(int n) { a.hook(n); }", {}, BASE),
    ("a Dev's slot", {**VIA, "sys_close": "*t->poke("}, "struct Tape { long (*poke)(int n); };\n"
     "struct Tape tape = { .poke = tick };\nstruct Dev devdeep = { .poke = deep };\n"
     "void sys_close(struct Tape *t) { t->poke(1); }", {}, BASE),
    ("a slot no Dev has, by a name a Dev has", {**VIA, "sys_close": "*d->hook("}, HOOK.replace("*p,", "*d,").replace(
     "p->", "d->") + "struct Hook a = { .hook = deep };", {}, BASE + 184),
    ("what is not a Dev's", {"deep": "1000"}, "struct Tape { long (*read)(int n); };\n"
     "struct Tape tape = { .read = deep };", {}, BASE),
    ("a call the compiler inlined", {**VIA, "sys_close": "*fire/h("}, "static inline void fire(void (*h)(int)) { h(1); }\n"
     "void sys_close(int n) { fire(deep); }", {}, BASE + 184),
    ("a variable behind another of its name", {**VIA, "sys_close": "*h("}, "static void (*h)(int n) = tick;\n"
     "void sys_close(int n) { void (*h)(int) = deep; h(n); }", {}, BASE + 184),
    ("what only a comment or a string says", VIA, HOOK + "void arm(struct Hook *q) { q->hook = deep; "
     "/* q->hook = pick(1); */ log(\"q->hook = pick(2);\"); }", {}, BASE + 184),
    ("an origin that is not shown", VIA, HOOK + "void arm(struct Hook *q) { q->hook = pick(1); }", {},
     "the call `p->hook` (kernel/tiny.c:"),
    ("one shown and one not", VIA, HOOK + "void arm(struct Hook *q) { q->hook = deep; }\n"
     "void more(struct Hook *q) { q->hook = pick(1); }", {}, "the call `p->hook` (kernel/tiny.c:"),
    ("a parameter of a function called through a pointer", VIA, HOOK +
     "void arm(struct Hook *q, void (*f)(int)) { q->hook = f; }\nvoid more(void) { arm(at(1), deep); g_arm = arm; }", {},
     "the call `p->hook` (kernel/tiny.c:"),
    ("a function the compiler left out", {"sys_close": "*p->hook("}, HOOK + "void gone(int n) { }\n"
     "void arm(struct Hook *q) { q->hook = gone; }", {}, BASE),
    ("a hook that only a test sets", {**VIA, "sys_close": "*g_hook("}, "void (*volatile g_hook)(int n);\n"
     "void sys_close(int n) { g_hook(n); }\n//TEST\nvoid arm(void) { g_hook = deep; }", {}, BASE),
    ("an array's elements", MANY, ARRAY + "void arm(irq_fn f) { for (int i = 0; i < 2; i++) if (!g_many[i]) { "
     "g_many[i] = f; return; } }\nvoid more(void) { arm(tick); arm(deep); }", {}, BASE + 184),
    ("one of them not shown", MANY, ARRAY + "void arm(void) { g_many[0] = tick; g_many[1] = pick(1); }", {},
     "the call `g_many[n]` (kernel/tiny.c:"),
    ("an array nothing is put into", MANY, ARRAY, {}, "the call `g_many[n]` (kernel/tiny.c:"),
    ("an array that begins with some", MANY, ARRAY.replace("[2];", "[2] = { deep };") +
     "void arm(void) { g_many[1] = tick; }", {}, "the call `g_many[n]` (kernel/tiny.c:"),
    ("an array that other files see", MANY, ARRAY.replace("static ", "") + "void arm(void) { g_many[1] = tick; }", {},
     "the call `g_many[n]` (kernel/tiny.c:"),
    ("an element's address", MANY, ARRAY + "void arm(void) { g_many[1] = tick; pick(& g_many[0]); }", {},
     "the call `g_many[n]` (kernel/tiny.c:"),
    ("an array handed over", MANY, ARRAY + "void arm(void) { g_many[1] = tick; pick(g_many); }", {},
     "the call `g_many[n]` (kernel/tiny.c:"),
    ("a member's element", {**VIA, "sys_close": "*q->many[n](n)"}, "struct Many { irq_fn many[2]; };\n"
     "void sys_close(struct Many *q, int n) { q->many[n](n); }\nvoid arm(struct Many *q) { q->many[1] = deep; }", {},
     "the call `q->many[n]` (kernel/tiny.c:"),
    # The rows.
    ("ONLY", {"pipe_read": "1000"}, "", {"only": [("sys_read", "ram_", ROW)]}, BASE),
    ("without it", {"pipe_read": "1000"}, "", {}, BASE + 280),
    ("ONLY what is there anyway", {}, "", {"only": [("exception_irq_curr_el", "tick", ROW)]}, "ONLY exception_irq_curr_el"),
    ("ONLY what is not there", {}, "", {"only": [("sys_read", "tape_", ROW)]}, "ONLY sys_read: no call"),
    ("NEVER a slot's", {"pipe_read": "1000"}, "", {"never": [("sys_read", ["read -ram_"], ROW)]}, BASE),
    ("NEVER one function", {"pipe_read": "1000"}, "", {"never": [("sys_read", ["=pipe_read"], ROW)]}, BASE),
    ("NEVER what is not reached", {}, "", {"never": [("sys_close", ["read"], ROW)]}, "NEVER sys_close: reaches nothing"),
    ("NEVER in two parts, one idle", {}, "", {"never": [("sys_read", ["read -ram_", "=tick"], ROW)]},
     "NEVER sys_read: reaches nothing of `=tick`"),
    ("NEVER below what is gone", {}, "", {"never": [("sys_seek", ["read"], ROW)]}, "NEVER names sys_seek"),
    ("HELD", {"ram_read": "400 put", "put": "16 free_it", "free_it": "900"}, "", {"held": [("ram_read", "put", ROW)]},
     BASE + 16),
    ("without it ", {"ram_read": "400 put", "put": "16 free_it", "free_it": "900"}, "", {}, BASE + 916),
    ("HELD where nothing is put", {}, "", {"held": [("ram_read", "tick", ROW)]}, "HELD: ram_read does not call tick"),
]


def tiny(fns, more, tables):
    """The self-test's kernel with `fns` changed and `more` behind its source."""
    fns = {n: s for n, s in {**TINY, **fns}.items() if s is not None}
    c, _, test = (TINY_C + (more or "") + "\n").partition("//TEST\n")
    asm = {"_exception_vectors", "el1h_sync", "uaccess_store", "entry_stub"} | set(ENTER)
    c += "".join(f"void {n}(void) {{ }}\n" for n in fns if n not in asm and n != "odd" and not SHARED.fullmatch(n) and
                 not re.search(r"\b%s\([^;]*\) \{" % n, c))
    texts = {"kernel/tiny.c": c, "kernel/test/tiny.c": test, "arch/arm64/tiny.S": "".join(f"{n}:\n" for n in asm)}
    at, a = {}, 0x1000
    for n, s in fns.items():
        at[n] = a
        a += 4 * len(s.split()) + 8
    lines, where = [], {}
    for n, s in fns.items():
        a = at[n]
        lines += ["", f"{a:016x} <{n}>:"]
        for x in s.split():
            if x.isdigit():
                op = f"sub\tsp, sp, #{x}"
            elif x[0] == "=":
                op = x[1:].replace("_", " ").replace(" ", "\t", 1)
            elif x[0] == "*":
                op = "br\tx2" if "ldr" in s else "blr\tx8"
                src = "arch/arm64/tiny.S" if n in asm else "kernel/tiny.c"
                inner, text = x[1:].split("/") if "/" in x else (n, x[1:])
                i = c.find(text, c.find(f" {inner}(")) if x != "*0" else 0
                where[a] = [(inner, src, c.count("\n", 0, i) + 1 if x != "*0" else 0, i - c.rfind("\n", 0, i)),
                            (n, src, 1, 1)]
            else:
                to = x.lstrip("~")
                op = f"bl\t{at[x]:#x} <{x}>" if to == x else f"b\t{at[to] + 4:#x} <{to}+0x4>"
            lines.append(f"{a:x}:      \t{op}")
            a += 4
        lines.append(f"{a:x}:      \tret")
    rows = {"only": [], "never": [], "held": [], "again": [], "once": [], **tables}
    k = Kernel(parse(lines), where, Source(texts), **rows)
    k.context = 288
    return k


def same_as_all(rounds, rng):
    """The search leaves out what it can tell is not the deepest. Small graphs, where every chain can be
    walked, say whether it is right: how many are not alike."""
    wrong = 0
    for _ in range(rounds):
        n = rng.randint(4, 9)
        names = ["f%d" % i for i in range(n)]
        calls = {a: rng.sample(names, rng.randint(0, min(4, n))) for a in names}
        frames = {a: 16 * rng.randint(1, 40) for a in names}
        k = Kernel({i: Func(a) for i, a in enumerate(names)}, {}, Source({}), [], [], [], [], [])
        k.bad, k.times = [], {i: rng.randint(2, 3) for i in range(n) if rng.random() < .35}
        for i, a in enumerate(names):
            k.f[i].frame, k.to[i] = frames[a], {names.index(c) for c in calls[a]} - {i}
        lone = {i: rng.sample(sorted(k.times), rng.randint(1, len(k.times))) for i in range(n) if k.times and rng.random() < .3}
        k.once = {i: [sum(k._bits(f)) for f in fs] for i, fs in lone.items()}
        never = {i: set(rng.sample(range(n), 2)) for i in range(n) if rng.random() < .2}
        for i, goal in never.items():
            k.never[i] = sum(k.name.setdefault(x, 1 << len(k.name)) for x in goal)

        def every(a, left, ban, count):
            ban, left = ban | never.get(a, set()), {**left, a: left[a] - 1}
            left.update({f: min(left[f], 1) for f in lone.get(a, ())})
            below = [every(c, left, ban, count) for c in k.to[a] if left[c] and c not in ban]
            return max(below, default=0) + (int(a == count) if count is not None else k.f[a].frame)
        for a, count in [(rng.randrange(n), None), (rng.randrange(n), None), (rng.randrange(n), rng.randrange(n))]:
            size, chain = k.deepest(a, count=count)
            made = sum(int(x == count) if count is not None else k.f[x].frame for x in chain)
            wrong += size != every(a, {i: k.times.get(i, 1) for i in range(n)}, set(), count) or made != size
    return wrong


def self_test():
    failed = 0
    wrong = same_as_all(400, random.Random(1))
    if wrong:
        failed += 1
        print(f"FAIL: {wrong} chains of small graphs are not the deepest")
    for name, fns, more, tables, want in CASES:
        try:
            k = tiny(fns, more, tables)
            got = max(size for what, size, _ in measure(k, 16384) if what.startswith("from user mode"))
            bad = list(dict.fromkeys(k.bad))
        except (KeyError, RecursionError) as e:
            got, bad = 0, [f"{type(e).__name__}: {e}"]
        if isinstance(want, int):
            ok = got == want and not bad
        else:
            ok = len(bad) == 1 and want in bad[0]
        if not ok:
            failed += 1
            print(f"FAIL: {name}: {want} was expected; the sum is {got}" + "".join(f"\n    {b}" for b in bad))
    print(f"check-kernel-stack: self-test: {len(CASES) + 1 - failed} of {len(CASES) + 1} cases answer as they should")
    return 1 if failed else 0


def main():
    ap = argparse.ArgumentParser(description="the kernel stack gate")
    ap.add_argument("--elf")
    ap.add_argument("--root", default=str(ROOT))
    ap.add_argument("--show", nargs="*", metavar="FUNCTION")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    if args.self_test:
        sys.exit(self_test())
    if not args.elf:
        ap.error("--elf or --self-test")
    k, stack = load(args.elf, args.root)
    rows = measure(k, stack)
    if args.show is not None:
        for what, size, chain in sorted(rows, key=lambda r: -r[1]):
            print(f"{size:6} {what}\n       {k.chain(chain)}")
        for n in args.show:
            r = k.worst([n])
            print(f"{r[0]:6} below {n}\n       {k.chain(r[1])}")
    if k.bad:
        for b in dict.fromkeys(k.bad):
            print(f"FAIL: {b}")
        return 1
    what, size, _ = max(rows, key=lambda r: r[1])
    print(f"check-kernel-stack: the deepest is {what} at {size} of {stack} bytes "
          f"(limit {stack - MARGIN}); {len(k.f)} functions, {k.indirect} indirect calls followed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
