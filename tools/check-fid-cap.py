#!/usr/bin/env python3
"""The fid table's cap is Stratum's (ARCH 21.12 part 3).

P9_SESSION_FIDS_MAX (kernel/include/thylacine/9p_session.h) must equal Stratum's
STM_9P_MAX_FIDS (include/stratum/9p.h), compared here rather than copied: a table
that outgrew the server's would meet the server's refusal first, under an error
that names no cap. Textual; tools/build.sh runs it with Stratum's source tree.
--self-test proves the comparison tells the cases apart.
"""
import argparse, re, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def define(text, name):
    found = re.findall(r'^[ \t]*#[ \t]*define[ \t]+' + name + r'[ \t]+(\d+)u?\b', text, re.M)
    return int(found[0]) if len(found) == 1 else None


def check(kernel_text, stratum_text):
    k = define(kernel_text, 'P9_SESSION_FIDS_MAX')
    s = define(stratum_text, 'STM_9P_MAX_FIDS')
    if k is None:
        return 'P9_SESSION_FIDS_MAX is not defined exactly once in 9p_session.h'
    if s is None:
        return "STM_9P_MAX_FIDS is not defined exactly once in Stratum's 9p.h"
    if k != s:
        return 'P9_SESSION_FIDS_MAX %d != Stratum STM_9P_MAX_FIDS %d' % (k, s)
    return None


def self_test():
    k = '#define P9_SESSION_FIDS_MAX         4096u\n'
    cases = [
        (k, '#define STM_9P_MAX_FIDS        4096u\n', True),
        (k, '#define STM_9P_MAX_FIDS        1024u\n', False),
        (k, '/* STM_9P_MAX_FIDS 4096 */\n', False),
        (k + k, '#define STM_9P_MAX_FIDS 4096u\n', False),
        ('// P9_SESSION_FIDS_MAX 4096\n', '#define STM_9P_MAX_FIDS 4096u\n', False),
        ('#define P9_SESSION_FIDS_MAX 4096\n', '#  define STM_9P_MAX_FIDS 4096\n', True),
    ]
    for kt, st, ok in cases:
        got = check(kt, st)
        if (got is None) != ok:
            return 'self-test: %r / %r gave %r' % (kt, st, got)
    return None


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--self-test', action='store_true')
    p.add_argument('--stratum', type=Path)
    a = p.parse_args()
    if a.self_test:
        err = self_test()
        if err:
            print(err, file=sys.stderr)
            return 1
        print('check-fid-cap: self-test passed')
        return 0
    if not a.stratum:
        print('check-fid-cap: --stratum DIR is required', file=sys.stderr)
        return 1
    header = a.stratum / 'include/stratum/9p.h'
    try:
        stratum_text = header.read_text()
    except OSError as e:
        print('check-fid-cap: cannot read %s: %s' % (header, e), file=sys.stderr)
        return 1
    kernel_text = (ROOT / 'kernel/include/thylacine/9p_session.h').read_text()
    err = check(kernel_text, stratum_text)
    if err:
        print('check-fid-cap: ' + err, file=sys.stderr)
        return 1
    print('check-fid-cap: P9_SESSION_FIDS_MAX == STM_9P_MAX_FIDS == %d'
          % define(kernel_text, 'P9_SESSION_FIDS_MAX'))
    return 0


if __name__ == '__main__':
    sys.exit(main())
