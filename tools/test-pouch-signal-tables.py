#!/usr/bin/env python3
"""Run Pouch's six signal tables against one another and against the kernel's notes: a signal in one of them is in all."""
if not __debug__:raise SystemExit(__file__+': run without -O or PYTHONOPTIMIZE: its verdicts are asserts')
import argparse
import re
import subprocess
from pathlib import Path

SRC, ACT, HDR = 'src/signal/_pouch_signal.c', 'src/signal/sigaction.c', 'src/internal/_pouch_signal.h'
MUTANTS = {   # one row out of each table, and one that names another signal
    'no-note-for-the-signal': (SRC, '    case SIGTTIN:\n        *out = "tty:ttin";\n        return 0;\n', ''),
    'not-in-the-mask': (SRC, ' || sigismember(s, SIGTTIN) == 1)', ')'),
    'not-in-the-take-word': (SRC, '    if (sigismember(s, SIGTTIN) == 1)  t |= POUCH_NOTE_TAKE_TTY_TTIN;\n', ''),
    'not-read-from-the-take-word': (SRC, '    if (t & POUCH_NOTE_TAKE_TTY_TTIN)  sigaddset(out, SIGTTIN);\n', ''),
    'not-read-from-the-mask': (SRC, '        sigaddset(out, SIGTTIN);\n    }\n', '    }\n'),
    'no-signal-for-the-note': (SRC, '    if (__pouch_note_name_eq(name, "tty:ttin"))   return SIGTTIN;\n', ''),
    'another-signal-for-the-note': (SRC, '"tty:ttin"))   return SIGTTIN;', '"tty:ttin"))   return SIGTSTP;'),
    'no-handler-for-the-signal': (ACT, ' && sig != SIGTTIN)', ')'),
    'another-row-of-the-take-word': (HDR, 'TTY_TTIN  (1ull << 21)', 'TTY_TTIN  (1ull << 22)'),
}
HARNESS = r'''
int main(void)
{
    int bad = 0;
    for (int sig = 1; sig < 32; sig++) {
        const char *name = 0;
        if (__pouch_sig_to_note(sig, &name) != 0) continue;
        printf("note %s\n", name);
        if (__pouch_note_to_sig(name) != sig) { printf("BAD %s: the note names signal %d, not %d\n", name, __pouch_note_to_sig(name), sig); bad = 1; }
        if (sig == SIGKILL) continue;    /* neither masked nor waited for */
        sigset_t one, out;
        sigemptyset(&one);
        sigaddset(&one, sig);
        __pouch_note_to_sigset(__pouch_sigset_to_note(&one), &out);
        if (sigismember(&out, sig) != 1) { printf("BAD %s: lost through the mask\n", name); bad = 1; }
        __pouch_take_to_sigset(__pouch_sigset_to_take(&one), &out);
        for (int o = 1; o < 32; o++)
            if ((sigismember(&out, o) == 1) != (o == sig)) { printf("BAD %s: the take word turns signal %d\n", name, o); bad = 1; }
    }
    return bad;
}
'''
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('musl', type=Path, help='musl with the Pouch series applied')
p.add_argument('output', type=Path, help='a new directory')
p.add_argument('--cc', default='/opt/homebrew/opt/llvm/bin/clang')
p.add_argument('--mutant', choices=sorted(MUTANTS), help='plant this one, and want the harness to see it')
a = p.parse_args()
root = Path(__file__).resolve().parent.parent
a.output.mkdir(parents=True, exist_ok=False)
text = {f: (a.musl/f).read_text() for f in (SRC, ACT, HDR)}
if a.mutant:
    f, old, new = MUTANTS[a.mutant]
    assert text[f].count(old) == 1, (a.mutant, text[f].count(old), old)
    text[f] = text[f].replace(old, new)

def function(name):
    m = re.search(r'^hidden [\w ]*\*?'+name+r'\([^)]*\)\n\{\n.*?^\}\n', text[SRC], re.M | re.S)
    assert m, name
    return m.group(0)

names = ('__pouch_note_name_eq', '__pouch_sig_to_note', '__pouch_sigset_to_note', '__pouch_note_to_sigset', '__pouch_sigset_to_take',
         '__pouch_take_to_sigset', '__pouch_note_to_sig')
bodies = [function(n) for n in names]
defines = re.findall(r'^#define POUCH_NOTE_(?:BIT_|TAKE_|NAME_MAX)\w* .*$', text[HDR], re.M)
c = a.output/'tables.c'
c.write_text('#include <signal.h>\n#include <stdint.h>\n#include <stdio.h>\n#define hidden static\n' + '\n'.join(defines) + '\n'
             + ''.join(b[:b.index('\n{')]+';\n' for b in bodies) + '\n'.join(bodies) + HARNESS)
exe = a.output/'pouch-signal-tables'
subprocess.run([a.cc, '-std=gnu11', '-Wall', '-Wextra', str(c), '-o', str(exe)], check=True)
run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
bad = [l for l in run.stdout.splitlines() if l.startswith('BAD ')]
have = set(re.findall(r'^note (\S+)$', run.stdout, re.M))

# sigaction takes each signal that has a note and can be caught
rows = dict(re.findall(r'case (SIG\w+):\n\s*\*out = "([^"]+)";', text[SRC]))
taken = set(re.findall(r'sig != (SIG\w+)', text[ACT]))
bad += [f'BAD {n}: sigaction refuses {s}' for s, n in rows.items() if s != 'SIGKILL' and s not in taken]

# every note of the kernel's table that stands for a signal, and the kernel's own rows of the take word
hdr = (root/'kernel/include/thylacine/notes.h').read_text() + (root/'kernel/include/thylacine/syscall.h').read_text()
macro = dict(re.findall(r'^#define (NOTE_NAME_\w+)\s+"([^"]+)"', hdr, re.M))
table = re.search(r'g_known_notes\[\] = \{\n(.*?)^\};', (root/'kernel/notes.c').read_text(), re.M | re.S).group(1)
known = {macro.get(n, n.strip('"')) for n in re.findall(r'^    \{ ("[^"]+"|NOTE_NAME_\w+),', table, re.M)}
assert {'interrupt', 'tty:hup'} <= known, known
bad += [f'BAD {n}: a note of the kernel that no signal names' for n in sorted(known - have - {'sak'})]
kernel = dict(re.findall(r'^\s*(?:#define )?NOTE_TAKE_(TTY_\w+)\s*=?\s*\(?1u?l*\s*<<\s*(\d+)', hdr, re.M))
pouch = dict(re.findall(r'^#define POUCH_NOTE_TAKE_(TTY_\w+)\s+\(1ull << (\d+)\)', text[HDR], re.M))
assert len(kernel) >= 5, kernel
bad += [f'BAD {k}: the take word has bit {pouch.get(k)}, the kernel {v}' for k, v in kernel.items() if pouch.get(k) != v]
print('\n'.join(bad) if bad else f'ALL OK: {len(have)} notes, {len(kernel)} rows of the take word')
if a.mutant:
    print(f'{a.mutant}: '+('seen' if bad else 'NOT SEEN'))
    raise SystemExit(not bad)
assert not bad and run.returncode == 0, run.returncode
