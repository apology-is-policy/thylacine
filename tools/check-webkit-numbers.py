#!/usr/bin/env python3
"""WebKit's patches (usr/ports/webkit/patches) carry numbers of the kernel's: call
numbers, and limits that they stay below. WebKit is built from its own tree and cannot
include the kernel's headers, and a build without CHUNK_WEBKIT does not compile it at
all, so a number that changes in the kernel would be noticed on a device, or never.

  check-webkit-numbers.py [--root R]   compares each with its header. A limit that the
                                       kernel has raised is a note, not a failure
  check-webkit-numbers.py --self-test  each comparison fails when the kernel's is halved
"""
from pathlib import Path
import argparse, re, sys

# What it is; in the patches; the header, and there; what holds between the two.
EQUAL = (lambda ours, kernel: ours == kernel), 'be the same'
NUMBERS = [
    ('the call for the instruction cache', r'register long x8 __asm__\("x8"\) = (\d+)L;', 'syscall.h', r'SYS_ICACHE_SYNC\s*= (\d+),', *EQUAL),
    ("JavaScriptCore's code region in MiB", r'#define FIXED_EXECUTABLE_MEMORY_POOL_SIZE_IN_MB (\d+)', 'syscall.h', r'#define JIT_REGION_MAX\s+\((\d+)u \* 1024u \* 1024u\)',
     lambda ours, kernel: ours <= kernel, 'be no larger than the largest region'),
    ('the call dup', r'SysDup = (\d+),', 'syscall.h', r'SYS_DUP\s*= (\d+),', *EQUAL),
    ('the call hypha', r'SysHypha = (\d+),', 'syscall.h', r'SYS_HYPHA\s*= (\d+),', *EQUAL),
    ('the call offer', r'SysOffer = (\d+),', 'syscall.h', r'SYS_OFFER\s*= (\d+),', *EQUAL),
    ('the call claim', r'SysClaim = (\d+),', 'syscall.h', r'SYS_CLAIM\s*= (\d+),', *EQUAL),
    ("claim's flag for dropping an offer", r'claimDrop = (\d+);', 'syscall.h', r'#define SYS_CLAIM_DROP\s+(\d+)u\b.*', *EQUAL),
    ('the flag for closing at exec', r'closeOnExec = (\d+);', 'syscall.h', r'#define SYS_HANDLE_CLOSE_ON_EXEC\s+(\d+)u', *EQUAL),
    ('the right to read', r'RightRead = (1 << \d+),', 'handle.h', r'#define RIGHT_READ\s+\((1u << \d+)\)', *EQUAL),
    ('the right to write', r'RightWrite = (1 << \d+),', 'handle.h', r'#define RIGHT_WRITE\s+\((1u << \d+)\)', *EQUAL),
    ('the right to hand on', r'RightTransfer = (1 << \d+),', 'handle.h', r'#define RIGHT_TRANSFER\s+\((1u << \d+)\)', *EQUAL),
    ('a hypha as a kind of file', r'KindHypha = (1 << \d+),', 'syscall.h', r'#define SYS_OFFER_HYPHA\s+(\d+)u', *EQUAL),
    ('a waterhole as a kind of file', r'KindWaterhole = (1 << \d+),', 'syscall.h', r'#define SYS_OFFER_WATERHOLE\s+(\d+)u', *EQUAL),
    ('the record of an offered file', r'static_assert\(sizeof\(OfferedFile\) == (\d+)\);', 'syscall.h', r'_Static_assert\(sizeof\(struct t_offer_file\) == (\d+) &&', *EQUAL),
    ('the record of a claimed file', r'static_assert\(sizeof\(ClaimedFile\) == (\d+)\);', 'syscall.h', r'_Static_assert\(sizeof\(struct t_claim_file\) == (\d+) &&', *EQUAL),
    ('the files of one message', r'attachmentMaxAmount = (\d+);', 'syscall.h', r'#define SYS_OFFER_FILES_MAX\s+(\d+)u',
     lambda ours, kernel: ours <= kernel, 'fit in one offer'),
    ('the body of one message in MiB', r'largestBody = (\d+) \* MB;', 'burrow.h', r'#define WATERHOLE_PAGES_MAX\s+(\d+)u\b.*',
     lambda ours, kernel: ours * 256 <= kernel, 'fit in the pages that a process may share'),
    ('the files that wait to be sent', r'static_assert\(unsentLimitOfAll / bytesOfFile <= (\d+)\);', 'handle.h', r'#define PROC_HANDLE_LIMIT\s+(\d+)',
     lambda ours, kernel: ours * 2 <= kernel, 'be no more than half of the handles of a process'),
    ('what one run loop waits for', r'maxDescriptorSources = (\d+);', 'poll.h', r'#define POLL_FEW_NFDS\s+(\d+)',
     lambda ours, kernel: ours + 1 <= kernel,
     'leave room for the pipe that wakes the loop in a poll() that needs no memory: a longer one may be refused'),
    ("a semaphore's queue in bytes", r'queueSize = (\d+);', 'hypha.h', r'#define HYPHA_QUEUE_MIN\s+\((\d+)u \* 1024u\)',
     lambda ours, kernel: ours == kernel * 1024, 'be the smallest that there is, given in KiB'),
    ('the call mount', r'mountCall = (\d+);', 'syscall.h', r'SYS_MOUNT\s*= (\d+),', *EQUAL),
    ("mount's flag for taking a name's place", r'insteadOfWhatIsThere = (\d+);', 'territory.h', r'#define MREPL\s+(0x[0-9a-f]+)', *EQUAL),
    ('the call unlink', r'unlinkCall = (\d+);', 'syscall.h', r'SYS_UNLINK\s*= (\d+),', *EQUAL),
    ('the call open', r'openCall = (\d+);', 'syscall.h', r'SYS_OPEN\s*= (\d+),', *EQUAL),
    ("unlink's flag for a directory", r'anEmptyDirectory = (0x[0-9a-f]+);', 'syscall.h', r'#define SYS_UNLINK_REMOVEDIR\s+(0x[0-9a-f]+u)', *EQUAL),
    ("open's flag for a file that nobody reads", r'notOpen = (0x[0-9a-f]+);', 'syscall.h', r'#define SYS_WALK_OPEN_OPATH\s+(0x[0-9a-f]+u)', *EQUAL),
    ("open's flag for a link itself", r'notWhereItLeads = (0x[0-9a-f]+);', 'syscall.h', r'#define SYS_WALK_OPEN_NOFOLLOW\s+(0x[0-9a-f]+u)', *EQUAL),
]
# What these two could be: WebKit gives up at them, so it should have what the kernel gives.
COULD_BE = {'the files that wait to be sent': lambda kernel: kernel // 2, 'what one run loop waits for': lambda kernel: kernel - 1}


def only(what, where, pattern, text):
    found = re.findall(r'^\s*(?:static constexpr \w+ |constexpr \w+ )?' + pattern + r'\s*(?://.*|/\*.*)?$', text, re.M)
    if len(found) != 1:
        sys.exit('check-webkit-numbers: %s: %d places in %s, not one (%s)' % (what, len(found), where, pattern))
    one, _, shift = found[0].partition(' << ')
    return int(one.rstrip('u'), 0) << int(shift or 0)


def main():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument('--root', type=Path, default=Path(__file__).resolve().parent.parent)
    a.add_argument('--self-test', action='store_true')
    o = a.parse_args()
    patches = sorted((o.root / 'usr/ports/webkit/patches').glob('*.patch'))
    lines = []
    for line in '\n'.join(p.read_text() for p in patches).split('\n'):
        if line.startswith('+') and not line.startswith('+++'):
            lines.append(line[1:])
        elif line.startswith('-') and not line.startswith('---') and line[1:] in lines:
            lines.remove(line[1:])  # a later patch replaces what an earlier one had put there
    added = '\n'.join(lines)
    bad = 0
    for what, pattern, header, theirs, holds, rule in NUMBERS:
        ours = only(what, 'the patches', pattern, added)
        kernel = only(what, header, theirs, (o.root / 'kernel/include/thylacine' / header).read_text())
        if o.self_test:
            if not holds(ours, kernel) or not holds(ours, kernel // 2):
                continue
            print('check-webkit-numbers: %s: %d is still accepted when %s says %d' % (what, ours, header, kernel // 2))
        elif holds(ours, kernel):
            if what in COULD_BE and COULD_BE[what](kernel) > ours:
                print('check-webkit-numbers: note: %s: the patches say %d, and with %d in %s it could be %d' % (what, ours, kernel, header, COULD_BE[what](kernel)))
            continue
        else:
            print('check-webkit-numbers: %s: the patches say %d and %s says %d; the first must %s' % (what, ours, header, kernel, rule))
        bad += 1
    if bad:
        return 1
    print('check-webkit-numbers: %d numbers, %s' % (len(NUMBERS), 'each comparison can fail' if o.self_test else "all as the kernel's headers have them"))


if __name__ == '__main__':
    sys.exit(main())
