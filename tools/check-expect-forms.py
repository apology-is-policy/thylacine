#!/usr/bin/env python3
"""A scenario's wait must give expect its arms in a form expect reads as arms.

expect takes a single argument as a list of arms only when a newline comes before its
first word, and only when it is the sole argument. Anything else is one literal pattern
with no action: no arm is armed, the wait runs out and returns, and no failure arm in it
can fire. Run on expect 5.45, each of these fired nothing:

    expect -timeout N {arms}          a flag, and any flag: -i, -nocase, -iread, --, -notr
    expect { -ex "a" {} timeout {} }  on one line, and { -re foo }, { timeout exit }
    lc_within N { -ex "a" {} }        the same, since it passes its block on
    expect_before -i $id {arms}       expect_before and expect_after go by the same rule

This has happened twice: lib.exp's lc_fail_detail, and every wait in
ls-halcyon-paste-flow.exp. lc_within with its arms on their own lines is the form.
`expect -timeout N -re {a} {b}`, `expect -timeout N {a} {b}`, `expect -timeout N "a"` and
`expect {a}` are not blocks of arms, and fine. A variable or a command after a flag is a
hit, because its contents cannot be read from here: `expect -timeout N "$pat"` says it is
one pattern. The same wait through `uplevel N` or `eval` is a hit too, because `eval`
strips a level of braces and this reads none of it: write it directly.

A pattern may hold no lazy quantifier (`.+?`, `[^x]*?`). Tcl gives a whole pattern the
preference of its first quantifier, so one behind `\\d+` or `x*` is as greedy as that, and
when two of the guest's lines come in one read the match spans both. Say what the text may
not hold: `[^\\r\\n]+`.

An `-ex` text may hold only ASCII. With a character beyond it expect 5.45 takes more off its
buffer than it matched, so the next wait misses what stood there, or it dies of SIGBUS.
`-re` with the text's own signs escaped does neither.

A wait may not be for a text that the line just typed holds. ut draws that line before it runs
it, its arguments as plain bytes, so the wait is over before the command has done anything.
`echo x-done | tr a-z A-Z` and a wait for `X-DONE` say that it ran, and so does `$status`. A
variable is compared by its name.

An exact text may not go over two lines. The services write to the same console, a line at a
time, and one of theirs may come between. `cat a b | tr '\\n' ' '` puts both on one line.

A scenario may not name a proc after one of expect's own commands. The library's helpers
would call it: with a `proc send` of the scenario's, lc_raw_send typed the login's name into
that, and not at the guest. (`exit` may be wrapped, by one that keeps the real one.)

Run with no arguments to check the tree (rc 1 on a hit) or --self-test for the
checker's own controls. --root DIR checks another tree.
"""
import argparse
import pathlib
import re
import sys
import warnings

# A command word: the start of a line, or after `;`, `{` or `[`.
COMMAND = re.compile(r"(?:^|[;{\[])[ \t]*(expect_before|expect_after|expect|lc_within)(?=[ \t\\])", re.M)
INDIRECT = re.compile(r"(?:^|[;{\[])[ \t]*(?:uplevel[ \t]+#?\d+|eval)[ \t]+(?:expect|lc_within)\b", re.M)
# These end the command's own flags. -brace is an error on expect 5.45, so it is no quiet wait.
NOT_A_FLAG = {"-re", "-ex", "-gl", "-brace"}
LAZY = re.compile(r"(?:\.|\]|\)|\\[dwsDWS])[*+]\?")
OWN = re.compile(r"^[ \t]*proc[ \t]+(send(?:_error|_log|_tty|_user)?|expect(?:_after|_background|_before|_tty|_user)?|exp_\w+|spawn|sleep|wait|close|interact|system|trap|stty|match_max|log_file|log_user)[ \t]", re.M)
EXACT = re.compile(r'(?:^|[ \t{])-ex[ \t]+("(?:\\.|[^"\\\n])*"|\{[^}\n]*\}|[^ \t\n]+)', re.M)
BEYOND = re.compile(r"[^\x00-\x7f]|\\x[89a-fA-F][0-9a-fA-F]|\\u(?:00[89a-fA-F]|0[1-9a-fA-F]|[1-9a-fA-F])|\\[23][0-7][0-7]")
ARM_WORDS = {"timeout", "eof", "default", "full_buffer", "null"}
TYPING = re.compile(r"(?:^|[;{\[])[ \t]*(lc_send|lc_raw_send|send|lc_run_expect(?:_hardfail(?:_re)?)?|lc_expect(?:_re)?|expect|lc_within)(?=[ \t\\])|^(proc) ", re.M)
SPELLED = re.compile(r"\\(.)|\$(\{\w+\}|\w+)(\(\w+\))?|\[([^\[\]]*)\]", re.S)


def line_of(text, at):
    return text.count("\n", 0, at) + 1


def closing(text, at, opener, closer):
    """Index of the closer of the group opening at `at`, or len(text)."""
    depth = 0
    while at < len(text):
        c = text[at]
        if c == "\\":
            at += 2
            continue
        depth += (c == opener) - (c == closer)
        if depth == 0:
            return at
        at += 1
    return len(text)


def words(text, at, lines=False):
    """The words of the command from `at` to its end, as Tcl splits them, or with `lines`
    those of every line, without the comments between them."""
    out = []
    while at < len(text):
        c = text[at]
        if c == "\\" and text[at + 1 : at + 2] == "\n":
            at += 2
        elif c in " \t" or lines and c in "\n;":
            at += 1
        elif lines and c == "#" and not text[text.rfind("\n", 0, at) + 1 : at].strip():
            at = text.find("\n", at) if "\n" in text[at:] else len(text)
        elif c in "\n;]}":
            break
        elif c == "{":
            end = closing(text, at, "{", "}")
            out.append(text[at : end + 1])
            at = end + 1
        elif c == '"':
            end = at + 1
            while end < len(text) and text[end] != '"':
                end += 2 if text[end] == "\\" else 1
            out.append(text[at : end + 1])
            at = end + 1
        else:
            begin = at
            while at < len(text) and text[at] not in " \t\n;]}":
                if text[at] == "[":
                    at = closing(text, at, "[", "]") + 1
                elif text[at] == "\\":
                    at += 2
                else:
                    at += 1
            out.append(text[begin:at])
    return out


def holds_arms(block):
    """Whether a braced word is meant as arms and not as one pattern."""
    inner = block[1:-1]
    if "\n" in inner or re.search(r"[ \t]\{", inner) is not None:
        return True
    parts = inner.split()
    return len(parts) > 1 and (parts[0].startswith("-") or parts[0] in ARM_WORDS)


def dead(args, within=False):
    flagged = False
    i = 1 if within else 0
    while i < len(args) and args[i].startswith("-") and args[i] not in NOT_A_FLAG:
        flagged = True
        takes_value = args[i] == "-i" or (len(args[i]) > 2 and "-timeout".startswith(args[i]))
        i += 2 if takes_value else 1
    if len(args) - i != 1:
        return False
    word = args[i]
    if word.startswith("{"):
        if not flagged and re.match(r"\{[ \t]*\n", word):
            return False
        return holds_arms(word)
    return flagged and word[0] in "$["


def findings(text):
    hits = []
    for m in COMMAND.finditer(text):
        begin = text.rfind("\n", 0, m.start() + 1) + 1
        if text[begin : m.end()].lstrip().startswith("#"):
            continue
        if dead(words(text, m.end()), m.group(1) == "lc_within"):
            hits.append(line_of(text, m.end()))
    for m in INDIRECT.finditer(text):
        begin = text.rfind("\n", 0, m.start() + 1) + 1
        if not text[begin : m.end()].lstrip().startswith("#"):
            hits.append(line_of(text, m.end()))
    return hits


def lazy(text):
    lines = enumerate(text.split("\n"), 1)
    return [n for n, line in lines if LAZY.search(line) and not line.lstrip().startswith("#")]


def beyond(text):
    found = [m for m in EXACT.finditer(text) if BEYOND.search(m.group(1))]
    lines = text.split("\n")
    return [n for n in (line_of(text, m.start(1)) for m in found) if not lines[n - 1].lstrip().startswith("#")]


def said(word):
    """A word as Tcl hands it on, with a name in the place of what only a run knows."""
    if word.startswith("{"):
        return word[1:-1]

    def one(m):
        if m.group(1) is not None:
            return {"r": "\r", "n": "\n", "t": "\t", "\n": " "}.get(m.group(1), m.group(1))
        name = m.group(4) if m.group(4) is not None else m.group(2).strip("{}") + (m.group(3) or "")
        return "\ue000" + name.encode().hex() + "\ue001"

    return SPELLED.sub(one, word[1:-1] if word.startswith('"') else word)


def drawn(line):
    """A typed line as ut writes it: its first word in a colour, and the rest as it is."""
    first, blank, rest = line.partition(" ")
    return "\x1b[0m" + first + "\x1b[0m" + blank + rest + "\r\x1b[30C\r\n"


def meets(flag, wanted, line):
    if flag == "-ex":
        return wanted in drawn(line)
    try:
        with warnings.catch_warnings():
            warnings.simplefilter("ignore")
            pattern = re.compile(re.sub(r"\\[ymM]", r"\\b", wanted), re.S)
    except re.error:
        return False
    # One that an empty line meets as well asks for the prompt.
    return pattern.search(drawn(line)) is not None and pattern.search(drawn("")) is None


def arms(kind, args):
    """The patterns of a wait, each with its flag."""
    args = args[1:] if kind == "lc_within" else args
    if len(args) == 1 and args[0].startswith("{"):
        args = words(args[0][1:-1], 0, True)
    return [(flag, said(word)) for flag, word in zip(args, args[1:]) if flag in ("-re", "-ex")]


def echoed(text):
    hits, typed = [], []
    for m in TYPING.finditer(text):
        begin = text.rfind("\n", 0, m.start() + 1) + 1
        if text[begin : m.end()].lstrip().startswith("#"):
            continue
        kind = m.group(1) or m.group(2)
        args = words(text, m.end())
        wants = []
        if kind == "lc_send" and args:
            typed.append(said(args[0]))
        elif kind in ("lc_raw_send", "send") and args:
            # Keys; a whole line only when they end in the return key.
            keys = [said(word) for word in (args[:1] if kind == "lc_raw_send" else args) if word != "--"]
            typed += [key[:-1] for key in keys if key.endswith("\r")]
        elif kind.startswith("lc_run_expect") and len(args) > 1:
            typed.append(said(args[0]))
            wants = [("-ex", said(args[1]))]
        elif kind in ("lc_expect", "lc_expect_re") and args:
            wants = [("-re" if kind == "lc_expect_re" else "-ex", said(args[0]))]
        elif kind in ("expect", "lc_within"):
            wants = arms(kind, args)
        if any(meets(flag, wanted, line) for flag, wanted in wants for line in typed):
            hits.append(line_of(text, m.end()))
        # A wait takes what was typed before it off the wire.
        typed = [] if wants or kind == "proc" else typed
    return hits


def across(text):
    """The exact texts with a line's end inside."""
    hits = []
    for m in TYPING.finditer(text):
        begin = text.rfind("\n", 0, m.start() + 1) + 1
        if text[begin : m.end()].lstrip().startswith("#"):
            continue
        kind, args, exact = m.group(1), words(text, m.end()), []
        if kind in ("lc_run_expect", "lc_run_expect_hardfail"):
            exact = args[1:2]
        elif kind == "lc_expect":
            exact = args[:1]
        elif kind in ("expect", "lc_within"):
            exact = [word for flag, word in arms(kind, args) if flag == "-ex"]
        else:
            continue
        texts = exact if kind in ("expect", "lc_within") else [said(word) for word in exact]
        if any("\n" in t.strip("\r\n") for t in texts):
            hits.append(line_of(text, m.end()))
    return hits


def taken(text):
    return [line_of(text, m.start(1)) for m in OWN.finditer(text)]


def self_test():
    bad = [
        'expect -timeout 5 {\n    -ex "a" { puts b }\n    timeout {}\n}\n',
        'proc p {} {\n    expect -timeout $t {\n        eof { lc_fail x }\n    }\n}\n',
        'expect -timeout 5 { -ex "a" {} }\n',
        'if {$x} { expect -timeout 5 { -ex "a" {} } }\n',
        'set r [expect -timeout 5 {\n    -ex "a" {}\n}]\n',
        'expect -i $id -timeout 5 {\n    -ex "a" {}\n}\n',
        'expect -i $id {\n    -ex "a" {}\n}\n',
        'expect -timeout [expr {$t + 1}] {\n    -ex "a" {}\n}\n',
        'expect -timeout 5 \\\n    {\n    -ex "a" {}\n}\n',
        'expect -timeout 5 $arms\n',
        'expect { -ex "a" {} timeout {} }\n',
        'expect { eof {} timeout {} }\n',
        'catch { expect { eof {} } }\n',
        'lc_within 5 { -ex "a" {} timeout {} }\n',
        'expect -notransfer -timeout 5 {\n    -ex "a" {}\n}\n',
        'expect -timeout 5 -nocase {\n    -ex "a" {}\n}\n',
        'expect -timeo 5 {\n    -ex "a" {}\n}\n',
        'expect { # a comment\n    -ex "a" {}\n}\n',
        'expect -iread {\n    -ex "a" {}\n}\n',
        'expect -timestamp {\n    -ex "a" {}\n}\n',
        'expect -notr {\n    -ex "a" {}\n}\n',
        'expect -noc {\n    -ex "a" {}\n}\n',
        'expect -ind {\n    -ex "a" {}\n}\n',
        'expect -- {\n    -ex "a" {}\n}\n',
        'expect -time 5 {\n    -ex "a" {}\n}\n',
        'expect { -re foo }\n',
        'expect { timeout exit }\n',
        'expect_before { -ex "a" {} timeout {} }\n',
        'expect_before -i $id {\n    -ex "a" {}\n}\n',
        'expect_after -i $id {\n    -ex "a" {}\n}\n',
        'uplevel 1 expect {\n    -ex "a" {}\n}\n',
        'eval expect {{\n    -ex "a" {}\n}}\n',
    ]
    good = [
        'expect -timeout 5 -re {a} {puts b} timeout {}\n',
        'expect -timeout 5 {a} {puts b}\n',
        'expect -timeout 5 {a} \\\n    {puts b}\n',
        'set timeout 5\nexpect {\n    -ex "a" {}\n}\n',
        'lc_within 5 {\n    -ex "a" {}\n}\n',
        '# not `expect -timeout 5 {...}`\n',
        'catch { expect -timeout 5 timeout {} eof {} }\n',
        'expect -i $id -re {a} {b}\n',
        'expect -brace -timeout 5 {\n    -ex "a" {}\n}\n',
        'puts "expect -timeout 5 {a}"\n',
        'expect_before -timeout 5 {a}\n',
        'expect -timeout 5 "login:"\n',
        'expect -timeout 5 {login:}\n',
        'expect {login: x}\n',
        'expect {  \n    -ex "a" {}\n}\n',
        'expect -re {a b}\n',
        'expect $arms\n',
        'lc_within 5 {\n    timeout {}\n}\n',
        'proc lc_within {n arms} {\n}\n',
        'expect_before {\n    -ex "a" {}\n}\n',
        'expect -timeout 5 "$pat"\n',
        'uplevel 1 [list expect $arms]\n',
        'expect {timeout}\n',
    ]
    ok = True
    for t in bad:
        if not findings(t):
            print("check-expect-forms: self-test MISSED:", repr(t))
            ok = False
    for t in good:
        if findings(t):
            print("check-expect-forms: self-test FALSE HIT:", repr(t))
            ok = False
    for t in ("    -re {a (\\d+) (.+?) b} {}\n", "regexp {a.*?b} $t\n", "    -re {[^x]+?y} {}\n", "    -re {\\s*?y} {}\n"):
        if lazy("#\n" + t) != [2]:
            print("check-expect-forms: self-test MISSED:", repr(t))
            ok = False
    for t in ("    -re {(\\d+)\\*? leaf} {}\n", "    -re {a\\r?\\n} {}\n", "    # not {.*?}\n", "    -re {(ab)?.+c} {}\n"):
        if lazy(t):
            print("check-expect-forms: self-test FALSE HIT:", repr(t))
            ok = False
    for t in ('    -ex "\u017elu\u0165" {}\n', '    -ex "a \\u00e9" {}\n', '    -ex "\\xe2\\x8a" {}\n', '    -ex {\u22a2} {}\n', 'expect -ex \u00b5\n',
              '    -ex "\\u22a2" {}\n', '    -ex "\\342" {}\n', '    -ex "a \\" \u00e9" {}\n'):
        if beyond("#\n" + t) != [2]:
            print("check-expect-forms: self-test MISSED:", repr(t))
            ok = False
    for t in ('    -ex "a" { puts "\u00e9" }\n', '    -re {\u00e9} {}\n', '    # -ex "\u00e9"\n', '    -ex "\\x1b\\[33m> \\u001b" {}\n', '    -ex "\\033\\177" {}\n', '    -ex $pat {}\n'):
        if beyond(t):
            print("check-expect-forms: self-test FALSE HIT:", repr(t))
            ok = False
    met = [
        'lc_run_expect "echo a-1" "a-1"\n',
        'lc_run_expect_hardfail "tar x && echo A-1" \\\n    "A-1" "not"\n',
        'lc_run_expect_hardfail_re {echo A-1} {A-1} {bad}\n',
        'lc_send "ps; echo A-1"\nexpect {\n    -re "x9" { lc_fail "y" }\n    # not yet\n    -ex "A-1" {\n        set z 1\n    }\n    timeout {}\n}\n',
        'lc_send "echo A-1"\nlc_within 5 {\n    -re {A-1[\\r\\n]} {}\n}\n',
        'lc_send "echo A-1"\nexpect -ex "A-1" {}\n',
        'lc_send "echo A-1 > f"\nlc_run_expect "cat f" "A-1"\n',
        'lc_send "echo $a-1"\nlc_expect "$a-1" "p"\n',
        'lc_send "echo $a-1"\nexpect {\n    -re $a  {}\n}\n',
        'lc_send "echo [string tolower $a]"\nlc_expect_re "[string tolower $a]" "p"\n',
        'lc_run_expect "ls | wc -l" "0"\n',
        'if {$x} { lc_run_expect {echo b "c d"} {"c d"} }\n',
        'send -- "echo A-1\\r"\nexpect {\n    -ex "A-1" {}\n}\n',
        'lc_raw_send "echo A-1\\r" "p"\nlc_expect "A-1" "q"\n',
    ]
    not_met = [
        'lc_run_expect "echo a-1 | tr a-z A-Z" "A-1"\n',
        'lc_send "echo a-$b"\nlc_expect "a-$c" "p"\n',
        'lc_send "echo A-1"\nlc_expect "x" "p"\nlc_expect "A-1" "p"\n',
        '# lc_run_expect "echo A-1" "A-1"\n',
        'lc_send "echo A-1"\nexpect {\n    -re {\\u22a2|\\r} {}\n}\n',
        'lc_send "echo t \\$status"\nlc_expect "t 0\\r" "p"\n',
        'lc_send "echo t \\$status"\nexpect {\n    -re "\\[\\r\\n\\]t (\\[0-9\\]+)\\r" {}\n}\n',
        'proc a {} {\n    lc_send "echo A-1"\n}\nproc b {} {\n    lc_expect "A-1" "p"\n}\n',
        'lc_send "ps"\nexpect {\n    -re {a} { lc_fail "A ps B" }\n    timeout {}\n}\n',
        'send -- "echo a-1 | tr a-z A-Z\\r"\nexpect {\n    -ex "A-1" {}\n}\n',
        'lc_raw_send ":w A-1" "p"\nlc_expect "A-1" "q"\n',
    ]
    for t in met:
        if len(echoed(t)) != 1:
            print("check-expect-forms: self-test MISSED:", repr(t))
            ok = False
    for t in not_met:
        if echoed(t):
            print("check-expect-forms: self-test FALSE HIT:", repr(t))
            ok = False
    for t in ('lc_run_expect "cat a b" "x\\r\\ny"\n', 'lc_expect "x\\ny" "p"\n', 'expect {\n    -ex "x\\r\\ny" {}\n}\n',
              'lc_within 5 {\n    -re {x\\ny} {}\n    -ex "\\nx\\r\\n\\r\\ny" {}\n}\n', 'lc_run_expect_hardfail "cat a b" "x\\ny" "z"\n'):
        if len(across(t)) != 1:
            print("check-expect-forms: self-test MISSED:", repr(t))
            ok = False
    for t in ('lc_run_expect "cat a" "\\r\\nx\\r\\n"\n', 'lc_send "x\\ny"\n', '# lc_expect "x\\ny" "p"\n', 'lc_expect_re {x[^y]*\\ny} "p"\n',
              'lc_run_expect "cat a" {x\\ny}\n', 'lc_expect "x" "p\\nq"\n'):
        if across(t):
            print("check-expect-forms: self-test FALSE HIT:", repr(t))
            ok = False
    for t in ("proc send {args} {\n}\n", "    proc expect_user {} {}\n", "proc wait {n} {\n}\n"):
        if taken("#\n" + t) != [2]:
            print("check-expect-forms: self-test MISSED:", repr(t))
            ok = False
    for t in ("proc sender {args} {\n}\n", "# proc send {args} {\n", "proc want {re} {\n    send x\n}\n", "proc exit {{code 0}} {\n}\n"):
        if taken(t):
            print("check-expect-forms: self-test FALSE HIT:", repr(t))
            ok = False
    return ok


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--root", default=str(pathlib.Path(__file__).resolve().parent.parent))
    args = ap.parse_args()
    if args.self_test:
        return 0 if self_test() else 1
    tools = pathlib.Path(args.root, "tools")
    # The scenarios, and the Tcl two of them share (it is no scenario, so no .exp).
    files = sorted(set(tools.rglob("*.exp")) | set(tools.glob("interactive/*.tcl")))
    if not files:
        print("check-expect-forms: no .exp under", args.root, "-- the check read nothing")
        return 1
    bad = 0
    for f in files:
        for line in findings(f.read_text(errors="replace")):
            print(f"{f}:{line}: expect reads this block as one pattern, so nothing in it is armed; put the arms on their own lines, with lc_within for a limit")
            bad += 1
        for line in lazy(f.read_text(errors="replace")):
            print(f"{f}:{line}: Tcl takes a lazy quantifier for a greedy one behind any other; say what the text may not hold")
            bad += 1
        for line in beyond(f.read_text(errors="replace")):
            print(f"{f}:{line}: behind an -ex match of a character beyond ASCII expect 5.45 loses what follows, or dies; use -re with the text escaped")
            bad += 1
        for line in echoed(f.read_text(errors="replace")):
            print(f"{f}:{line}: the line that is typed holds what this waits for, and ut draws it before it runs it; wait for what the command computes")
            bad += 1
        for line in across(f.read_text(errors="replace")):
            print(f"{f}:{line}: a service's line may come between the two lines of this text; have the command write them as one")
            bad += 1
        for line in taken(f.read_text(errors="replace")):
            print(f"{f}:{line}: this proc takes the name of one of expect's commands, which lib.exp calls; name it something else")
            bad += 1
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
