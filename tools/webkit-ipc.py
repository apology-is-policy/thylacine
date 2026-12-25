#!/usr/bin/env python3
"""WebKit's message layer over hyphae (usr/ports/webkit/patches 0007 and 0008) on a
Linux host, under WebKit's own tests of connections, events and streams and ours
(tools/webkit-ipc/tests). JavaScriptCore's build has no message layer, so this is
what runs it until WebCore is ported.

  stage DIR [--fork F] [--commit C]
                              where the gathered fork is: DIR gets its sources, with
                              the lines for Thylacine compiled on Linux too, what
                              WebKit generates, and this tool. Files outside of the
                              fork's sparse cone are fetched. Copy DIR to the host.
  build DIR [KIND] [-j N]     KIND: plain, asan (with ubsan) or tsan
  run DIR [KIND] [--only RE]  each suite in a process of its own
  faults DIR [--only RE]      each planted fault, against the tests that are for it;
                              needs a plain build whose run is green
                              (one that only runs out of time is caught when its
                              tests need a quarter of that at most without it)
  names DIR                   the faults that no longer fit the source; none is good

The host needs clang 19, ninja, ICU's and gtest's headers and libraries. A compile
takes up to 1 GB: cap the whole (systemd-run --user --scope -p MemoryMax=..).

A stand-in answers the kernel's calls (hypha-linux.cpp): SOCK_SEQPACKET pairs and a
table of offers. How full a queue is, who wakes first and what is counted are then
Linux's. Those are for the kernel's own tests.
"""
from pathlib import Path
import argparse, concurrent.futures as cf, io, json, os, re, resource, shutil, subprocess, sys, tarfile, time
HERE = Path(__file__).resolve().parent
BED = HERE / 'webkit-ipc'
sys.dont_write_bytecode = True

# From the fork, whole; then single files, most of them outside of the sparse cone.
DIRS = ['Source/WTF/wtf', 'Source/WTF/icu', 'Source/bmalloc/bmalloc', 'Source/bmalloc/libpas/src/libpas',
        'Source/WebKit/Platform/IPC']
SCRIPTS = 'Source/WebKit/Scripts/'
TESTS = 'Tools/TestWebKitAPI/'
MESSAGES = ['IPCTester', 'IPCStreamTester', 'IPCConnectionTester', 'IPCTesterReceiver', 'IPCStreamTesterProxy']
FILES = ['Source/WebCore/platform/' + f for f in ('PlatformExportMacros.h', 'SharedBuffer.h', 'SharedMemory.h', 'SharedMemory.cpp', 'unix/SharedMemoryUnix.cpp')]
FILES += ['Source/WebKit/config.h', 'Source/WebKit/Platform/Logging.h']
FILES += [SCRIPTS + f for f in ('generate-serializers.py', 'webkit/__init__.py', 'webkit/messages.py', 'webkit/model.py', 'webkit/parser.py',
                                'webkit/opaque_ipc_types.py', 'webkit/opaque_ipc_types.tracking.in')]
FILES += ['Source/WebKit/Shared/%s.messages.in' % m for m in MESSAGES]
FILES += ['Source/WebKit/Shared/' + f for f in ('IPCStreamTesterIdentifier.h', 'IPCTester.serialization.in', 'WTFArgumentCoders.serialization.in')]
FILES += [TESTS + f for f in ('config.h', 'Helpers/Test.h', 'Helpers/TestWebKitAPIPrefix.h', 'Helpers/Utilities.h', 'Helpers/Utilities.cpp', 'Helpers/WTFTestUtilities.h')]
SUITES = ['ConnectionTests', 'EventTests', 'MessageSenderTests', 'StreamConnectionTests', 'StreamConnectionBufferTests', 'StreamConnectionEncoderTests', 'StreamConnectionWorkQueueTests']
FILES += [TESTS + 'Tests/IPC/' + f for f in ['IPCTestUtilities.h', 'IPCTestUtilities.cpp'] + [s + '.cpp' for s in SUITES]]

CONNECTION = 'Source/WebKit/Platform/IPC/thylacine/ConnectionThylacine.cpp'
# What is changed for this host alone: file, how often, pattern, replacement.
EDITS = [
    # Ten seconds in the connection are two here: several tests wait for them.
    (CONNECTION, 1, r'(longestWait = )10_s', r'\g<1>2_s'),
    # And less memory, for a host that has little. One of their replies has 100 MB.
    (CONNECTION, 1, r'(unreceivedLimitOfAll = )256', r'\g<1>128'),
    # Our tests alone have less of this one, 128 MiB. WebKit's have what the product has.
    (CONNECTION, 1, r'(static_assert\(unsentLimitOfAll / bytesOfFile <= 512\);\n)',
     r'\1extern std::atomic<size_t> g_unsentLimitOfAll;\n#define unsentLimitOfAll g_unsentLimitOfAll.load()\n'),
    # They give 2004 files at once. A process has 1024 descriptors, and here a connection ends when 512 wait to be
    # sent, which they do when the other side is the slower one, under TSan every time.
    (TESTS + 'Tests/IPC/StreamConnectionTests.cpp', 1, r'(SendAndInvalidate\)\n\{\n    const uint64_t messageCount = )2004', r'\g<1>500'),
    # Two threads send while this one goes from opening the connection to its first wait. When both messages are there
    # before it, the wait hands out the first itself and says so. With 20 ms between the two that is what always happens.
    (TESTS + 'Tests/IPC/ConnectionTests.cpp', 1, r'(i < 30u; i \+= 3\) \{\n.*\n\s+EXPECT_TRUE\(result == IPC::Error::NoError)\);',
     r'\1 || (!i && result == IPC::Error::WaitingOnAlreadyDispatchedMessage));'),
    # A reply of 100 MB takes 0.45 s, and longer beside other work, so 1 s proves nothing.
    # A wake-up that is lost still fails at 10 s.
    (TESTS + 'Tests/IPC/ConnectionTests.cpp', 1, r'(kDefaultWaitForTimeout = )1_s', r'\g<1>10_s'),
    # Their callback outlives the loop variable that it refers to.
    (TESTS + 'Tests/IPC/ConnectionTests.cpp', 1, r'\[&\] (\(uint64_t value\) \{\n\s+replies\.add\(i, value\))', r'[&, i] \1'),
    # They count 60 reports. Here the connection ends after the first, as their FIXME there asks for, and
    # what they have ready for that day is run.
    (TESTS + 'Tests/IPC/ConnectionTests.cpp', 3, r'(i < 1)60(u; \+\+i\) \{\n\s+auto invalidMessage = serverClient)', r'\g<1>01\2'),
    (TESTS + 'Tests/IPC/ConnectionTests.cpp', 1, r'if \(\(false\)\) (\{\n\s+while \(replies\.size\(\) < 60u\))', r'if ((true)) \1'),
    # The handler wakes the test before it has invalidated its connection, which the test's
    # end then does from the wrong thread: wait for the handler.
    (TESTS + 'Tests/IPC/EventTests.cpp', 2, r'    pair->event\.wait\(\);\n\}',
     '    pair->event.wait();\n    BinarySemaphore isHandled;\n    runLoop->dispatch([&] { isHandled.signal(); });\n    isHandled.wait();\n}'),
]
KINDS = {'plain': '', 'asan': '-fsanitize=address,undefined -fno-sanitize-recover=undefined -fsanitize-ignorelist=BED/ubsan.ignore -fno-omit-frame-pointer -DASSERT_ENABLED=1',
         'tsan': '-fsanitize=thread -gline-tables-only -DASSERT_ENABLED=1'}
FLAGS = ('-std=c++23 -O1 -fno-exceptions -fno-rtti -DHAVE_CONFIG_H=1 -DBUILDING_WITH_CMAKE=1 -DBUILDING_JSCONLY__=1 -DPAS_BMALLOC=1 -D_GNU_SOURCE '
         '-D_GLIBCXX_ASSERTIONS -DHYPHA_EMULATION=1 -Wno-everything')
WRAPPED = 'read write writev close mmap socketpair'.split()


def fail(why):
    sys.exit('webkit-ipc: ' + why)


def lines(name):
    return [l.strip() for l in (BED / name).read_text().split('\n') if l.strip()]


# ---- stage

def stage(d, fork, commit):
    if d.exists():
        if not (d / 'COMMIT').is_file():
            fail('%s is there, and this tool did not make it' % d)
        for name in ('Source', 'Tools', 'gen', 'webkit-ipc'):
            shutil.rmtree(d / name, ignore_errors=True)
    d.mkdir(parents=True, exist_ok=True)
    (d / 'COMMIT').write_text('unfinished\n')
    git = ['git', '-C', str(fork)]
    head = subprocess.run(git + ['rev-parse', commit + '^{commit}'], capture_output=True, text=True, check=True).stdout.strip()
    tar = subprocess.run(git + ['archive', '--format=tar', head, '--'] + DIRS, capture_output=True, check=True).stdout
    with tarfile.open(fileobj=io.BytesIO(tar)) as t:
        t.extractall(d, filter='data')
    for f in FILES:
        at = d / f
        at.parent.mkdir(parents=True, exist_ok=True)
        r = subprocess.run(git + ['show', '%s:%s' % (head, f)], capture_output=True)
        if r.returncode:
            fail('the fork has no %s: %s' % (f, r.stderr.decode().strip()[:200]))
        at.write_bytes(r.stdout)
    shutil.copytree(BED, d / 'webkit-ipc', ignore=shutil.ignore_patterns('__pycache__'))
    shutil.copy2(__file__, d)
    if not (d / CONNECTION).is_file():
        fail('%s has no message layer for Thylacine: patch 0008 is not applied' % fork)
    guarded = 0
    # WTF's other lines for Thylacine are about its memory and its threads, not about messages.
    for f in [d / 'Source/WTF/wtf/NativePromise.h'] + [f for part in ('WebKit', 'WebCore') for f in (d / 'Source' / part).rglob('*')]:
        if f.suffix not in ('.h', '.cpp', '.in'):
            continue
        text = f.read_text()
        new = re.sub(r'(?<!\()OS\(THYLACINE\)', '(OS(THYLACINE) || defined(HYPHA_EMULATION))', text)
        if new != text:
            guarded += 1
            f.write_text(new)
    if not guarded:
        fail('nothing in the fork says OS(THYLACINE)')
    for f, count, old, new in EDITS:
        text, n = re.subn(old, new, (d / f).read_text())
        if n != count:
            fail('%s: %r fits %d times, not %d' % (f, old, n, count))
        (d / f).write_text(text)
    generate(d)
    (d / 'COMMIT').write_text(head + '\n')
    print('staged %s: %d files, %d with lines for Thylacine' % (head[:12], sum(f.is_file() for f in d.rglob('*')), guarded))
    unfit = [f[0] for f in faults() if misfit(d, f)]
    if unfit:
        fail('planted faults that no longer fit: ' + ', '.join(unfit))


# The message names and serializers of the few types that these tests use, by WebKit's own scripts.
def generate(d):
    webkit = d / 'Source/WebKit'
    out = d / 'gen'
    tmp = out / 'tmp'
    tmp.mkdir(parents=True)
    sys.path.insert(0, str(webkit / 'Scripts'))
    from webkit import messages, model, parser
    receivers = []
    for name in MESSAGES:
        text = (webkit / ('Shared/%s.messages.in' % name)).read_text()
        text = '\n'.join(l for l in text.split('\n') if not re.match(r'#(if|endif|else)', l))
        receivers.append(parser.parse(io.StringIO(text)))
    receivers.append(parser.parse(io.StringIO('messages -> WebPageProxy {\n    HandleMessage(String messageName) -> (bool ok) Synchronous\n}\n')))
    receivers = model.generate_global_model(receivers)
    (out / 'MessageNames.h').write_text(messages.generate_message_names_header(receivers))
    (out / 'MessageNames.cpp').write_text(messages.generate_message_names_implementation(receivers))
    inputs = [webkit / ('Platform/IPC/%s.serialization.in' % n) for n in ('MessageFlags', 'IPCSemaphore', 'IPCEvent', 'ConnectionHandle', 'StreamServerConnection')]
    inputs += [d / 'webkit-ipc/SharedMemory.serialization.in', webkit / 'Shared/WTFArgumentCoders.serialization.in']
    r = subprocess.run([sys.executable, '-B', str(webkit / 'Scripts/generate-serializers.py'), 'cpp', *map(str, inputs), '--output-dir', str(tmp)], capture_output=True, text=True, cwd=tmp)
    if r.returncode:
        fail('generate-serializers.py: ' + r.stderr[-800:])
    for name in ('GeneratedSerializers.h', 'GeneratedSerializers.cpp', 'WebKitPlatformGeneratedSerializers.cpp', 'GeneratedWebKitSecureCoding.h'):
        if (tmp / name).is_file():
            shutil.move(tmp / name, out / name)
    shutil.rmtree(tmp)
    for name in ('GeneratedSerializers.cpp', 'WebKitPlatformGeneratedSerializers.cpp'):
        if not (out / name).is_file():
            fail('generate-serializers.py wrote no ' + name)


# ---- build

def object_of(source):
    return 'o/' + source.replace('/', '_') + '.o'


def write_ninja(d, kind):
    src, bed = d / 'Source', d / 'webkit-ipc'
    out = d / ('out-' + kind)
    out.mkdir(exist_ok=True)
    sanitize = KINDS[kind].replace('BED', str(bed))
    include = [bed, bed / 'stubs', d / 'gen', src / 'WTF', src / 'bmalloc', src / 'WebCore', src / 'WebCore/platform', src / 'WTF/wtf/simdutf',
               src / 'WebKit/Platform/IPC', src / 'WebKit/Platform/IPC/unix', src / 'WebKit/Platform', src / 'WebKit', d / TESTS]
    n = ['flags = %s %s %s' % (FLAGS, sanitize, ' '.join('-I%s' % i for i in include)),
         'rule cxx', '  command = clang++ $flags $x -MMD -MF $out.d -c $in -o $out', '  depfile = $out.d', '  deps = gcc',
         'rule ar', '  command = rm -f $out; ar rcs $out $in',
         'rule link', '  command = clang++ %s -o $out $in %s -licuuc -licui18n -licudata -lgtest -lpthread -latomic' % (sanitize, '-Wl,' + ','.join('--wrap=' + w for w in WRAPPED))]

    def compile(source, extra=''):
        n.extend(['build %s: cxx %s' % (object_of(source), d / source), '  x = ' + extra])
        return object_of(source)
    linked = '-DSTATICALLY_LINKED_WITH_WebCore=1 -DSTATICALLY_LINKED_WITH_WTF=1'
    library = [compile('Source/WTF/wtf/' + f, '-DBUILDING_WTF -DSTATICALLY_LINKED_WITH_WTF -iquote %s' % (src / 'WTF/wtf')) for f in lines('wtf.txt')]
    library += [compile('Source/bmalloc/bmalloc/%s.cpp' % f, '-DBUILDING_bmalloc -DUSE_SYSTEM_MALLOC=1 -iquote %s -I%s' % (src / 'bmalloc/bmalloc', src / 'bmalloc/libpas/src/libpas')) for f in lines('bmalloc.txt')]
    n.append('build libwtf.a: ar ' + ' '.join(library))
    common = [compile('webkit-ipc/main.cpp'), compile('webkit-ipc/hypha-linux.cpp')]
    layer = [compile(f, linked + (' -include gtest/gtest.h' if f.startswith('Tools/') else '')) for f in lines('ipc.txt')]
    layer += [compile('%sTests/IPC/%s.cpp' % (TESTS, s), linked + ' -include gtest/gtest.h') for s in SUITES]
    for name, more in (('loop', []), ('ipc', layer)):
        test = compile('webkit-ipc/tests/%s.cpp' % name, linked + ' -I%s' % (d / TESTS / 'Tests/IPC'))
        n.append('build %s.t: link %s libwtf.a' % (name, ' '.join([test] + common + more)))
    n.append('default loop.t ipc.t')
    text = '\n'.join(n) + '\n'
    if not (out / 'build.ninja').is_file() or (out / 'build.ninja').read_text() != text:
        (out / 'build.ninja').write_text(text)
    return out


def build(d, kind, jobs):
    out = write_ninja(d, kind)
    r = subprocess.run(['ninja', '-C', str(out), '-k', '0', '-j', str(jobs)], capture_output=True, text=True, errors='replace')
    (out / 'build.log').write_text(r.stdout + r.stderr)
    if r.returncode:
        seen = dict.fromkeys(l.replace(str(d) + '/', '') for l in (r.stdout + r.stderr).split('\n') if re.search(r'error:|undefined reference|multiple definition', l))
        print('\n'.join(l[:240] for l in list(seen)[:40]))
        fail('%s does not build (%d different errors, %s)' % (kind, len(seen), out / 'build.log'))
    print('%s built' % kind)


# ---- run

# WebKit builds this one for Mach ports alone. An end that dies unopened is silent there; here its
# other side reads the end of the connection, as over any Unix socket.
LEFT_OUT = '*UnopenedAAndInvalidateDoesNotDeliverBDidClose*'
TROUBLE = re.compile(r'Failure$|FAILED  \]|(WARNING|ERROR): \w+Sanitizer|runtime error|ASSERT|SHOULD NEVER|SUMMARY|terminate called|Assertion')


def suite_run(out, program, only, limit, shard=None, first=False):
    env = dict(os.environ, TSAN_OPTIONS='suppressions=%s' % (out.parent / 'webkit-ipc/tsan.supp'))
    # One test of this suite opens 800 connections, each with a thread, and ASan keeps a second stack for each.
    if 'ConnectionTestABBA' in only:
        env['ASAN_OPTIONS'] = 'detect_stack_use_after_return=0'
    if shard:
        env.update(GTEST_SHARD_INDEX=str(shard[0]), GTEST_TOTAL_SHARDS=str(shard[1]))
    start = time.monotonic()
    p = subprocess.Popen([str(out / (program + '.t')) if isinstance(program, str) else str(program[0]), '--gtest_filter=' + only] + (['--gtest_fail_fast'] if first else []),
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace', env=env)
    try:
        text, _ = p.communicate(timeout=limit)
        # A program that exits in the middle of a test may say that all is well.
        rc = p.returncode if p.returncode or '[  PASSED  ]' in text else 99
    except subprocess.TimeoutExpired:
        p.kill()
        text, _ = p.communicate()
        rc = 'no end after %d s' % limit
    return rc, text, time.monotonic() - start


def run(d, kind, only, jobs, limit):
    out = d / ('out-' + kind)
    work = []
    for program in ('loop', 'ipc'):
        text = subprocess.run([str(out / (program + '.t')), '--gtest_list_tests'], capture_output=True, text=True, check=True).stdout
        for suite in re.findall(r'^(\S+\.)', text, re.M):
            if re.search(only, suite):
                shards = 4 if re.search('RunLoopTest|StreamMessageTest|ABBA|RawEndTest|HyphaConnectionTest', suite) else 1
                work += [(program, suite, i, shards) for i in range(shards)]
    if not work:
        fail('no suite is like %r' % only)

    def go(w):
        program, suite, i, shards = w
        return w, suite_run(out, program, '%s*-%s' % (suite, LEFT_OUT), limit, (i, shards))
    with cf.ThreadPoolExecutor(jobs) as pool:
        results = list(pool.map(go, work))
    good = passed = 0
    for (program, suite, i, shards), (rc, text, took) in results:
        name = '%s%d of %d' % (suite, i + 1, shards)
        passed += len(re.findall(r'^\[       OK', text, re.M))
        reports = [l for l in text.split('\n') if TROUBLE.search(l)]
        if rc == 0 and not reports:
            good += 1
            continue
        (out / ('red-%s%d.txt' % (suite.replace('/', '_'), i))).write_text(text)
        last = re.findall(r'^\[ RUN      \] (\S+)', text, re.M)
        print('RED %s: rc=%s, last test %s' % (name, rc, last[-1] if last else 'none'))
        print('\n'.join('    ' + l[:220] for l in dict.fromkeys(reports[:14])))
    slow = sorted(((took, w[1], w[2]) for w, (_, _, took) in results), reverse=True)[:3]
    print('%s: %d of %d processes green, %d tests passed; slowest %s' % (kind, good, len(results), passed, ', '.join('%s%d %.0f s' % (s, i, t) for t, s, i in slow)))
    return good == len(results) and passed > 0


# ---- faults

def faults():
    space = {}
    exec((BED / 'faults.py').read_text(), space)
    return space['FAULTS']


def misfit(d, fault):
    name, source, program, tests, old, new = fault
    return (d / source).read_text().count(old) != 1 or old == new


def plant(d, out, commands, fault):
    """The program with this fault, or why there is none."""
    name, source, program, tests, old, new = fault
    if misfit(d, fault):
        return None, 'does not fit the source'
    work = out / 'faults'
    changed, overlay, obj, binary = (work / (name + e) for e in (Path(source).suffix, '.json', '.o', '.t'))
    changed.write_text((d / source).read_text().replace(old, new))
    # In a header it is in a template that the tests use.
    is_header = source.endswith('.h')
    usual = object_of('webkit-ipc/tests/%s.cpp' % program if is_header else source)
    cc = next(c for c in commands if c.endswith(' -o ' + usual))
    cc = re.sub(r'-MMD -MF \S+ ', '', cc).replace(' -o ' + usual, ' -o %s' % obj)
    if is_header:
        overlay.write_text(json.dumps({'version': 0, 'use-external-names': False, 'roots': [{'name': str(d / source), 'type': 'file', 'external-contents': str(changed)}]}))
        cc = cc.replace(' -c ', ' -ivfsoverlay %s -c ' % overlay)
    else:
        cc = cc.replace(' -c %s ' % (d / source), ' -iquote %s -c %s ' % ((d / source).parent, changed))
    ld = next(c for c in commands if ' -o %s.t ' % program in c).replace(' -o %s.t ' % program, ' -o %s ' % binary)
    ld = ld.replace(' %s ' % usual, ' %s ' % obj) if ' %s ' % usual in ld else ld.replace(' libwtf.a', ' %s libwtf.a' % obj)
    for step, command in (('compile', cc), ('link', ld)):
        r = subprocess.run(command, shell=True, cwd=out, capture_output=True, text=True, errors='replace')
        if r.returncode:
            return None, 'does not %s: %s' % (step, r.stderr.strip()[:300])
    for f in (changed, overlay, obj):
        f.unlink(missing_ok=True)
    return binary, None


def judge(out, binary, fault, limit, usual):
    name, _, _, tests, _, _ = fault
    rc, text, took = suite_run(out, (binary,), tests, limit, first=True)
    binary.unlink()
    ran = re.findall(r'^\[ RUN      \] (\S+)', text, re.M)
    if not ran:
        return name, False, 'no test is like ' + tests
    bad = re.findall(r'^\[  FAILED  \] ([^\s,]+)', text, re.M)
    if rc == 0:
        return name, False, 'SURVIVED %d tests of %s' % (len(ran), tests)
    # A run that is out of time says something only when its tests need far less without the fault.
    if isinstance(rc, str):
        usually = sum(usual.get(t, limit) for t in ran)
        if usually * 4 > limit:
            return name, False, 'ONLY LATE: %s, and %.1f s without the fault' % (rc, usually)
    return name, True, '%s in %s, %.1f s' % (rc if bad == [] else 'red', bad[0] if bad else ran[-1], took)


def run_faults(d, only, jobs, limit):
    out = d / 'out-plain'
    chosen = [f for f in faults() if re.search(only, f[0])]
    if not chosen:
        fail('no fault is like %r' % only)
    commands = subprocess.run(['ninja', '-C', str(out), '-t', 'commands'], capture_output=True, text=True, check=True).stdout.split('\n')
    (out / 'faults').mkdir(exist_ok=True)
    # The tests that are to turn red are green without a fault, by the same run.
    usual = {}
    for program in ('loop', 'ipc'):
        tests = sorted({f[3] for f in chosen if f[2] == program})
        if tests:
            rc, text, took = suite_run(out, program, ':'.join(tests), limit * 4)
            if rc != 0:
                print(text[-1500:])
                fail('without a fault %s ends with %s' % (program, rc))
            usual.update((t, int(ms) / 1000) for t, ms in re.findall(r'^\[       OK \] (\S+) \((\d+) ms\)', text, re.M))
            print('without a fault: %d tests of %s green, %.0f s' % (len(re.findall(r'^\[       OK', text, re.M)), program, took))
    red = 0

    def go(fault):
        binary, why = plant(d, out, commands, fault)
        return judge(out, binary, fault, limit, usual) if binary else (fault[0], False, why)
    with cf.ThreadPoolExecutor(jobs) as pool:
        for name, good, what in pool.map(go, chosen):
            red += good
            print('%-4s %-32s %s' % ('ok' if good else 'LOOK', name, what), flush=True)
    print('%d of %d planted faults red' % (red, len(chosen)))
    return red == len(chosen)


def main():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument('command', choices=['stage', 'build', 'run', 'faults', 'names'])
    a.add_argument('dir', type=Path)
    a.add_argument('kind', nargs='?', choices=list(KINDS), default='plain')
    a.add_argument('--fork', type=Path, default=Path(os.environ.get('WEBKIT_FORK', Path.home() / 'projects/webkit-thylacine')))
    a.add_argument('--commit', default='HEAD', help='of the fork')
    a.add_argument('--only', default='')
    a.add_argument('-j', type=int, default=2)
    a.add_argument('--limit', type=int, default=60, help='seconds for one process of tests')
    o = a.parse_args()
    d = o.dir.resolve()
    if o.command == 'stage':
        return stage(d, o.fork, o.commit)
    if not (d / 'COMMIT').is_file() or (d / 'COMMIT').read_text() == 'unfinished\n':
        fail('%s is not staged' % d)
    if o.command == 'names':
        unfit = [f[0] for f in faults() if misfit(d, f)]
        print('%d faults, %d do not fit%s' % (len(faults()), len(unfit), ': ' + ', '.join(unfit) if unfit else ''))
        return sys.exit(bool(unfit))
    # Sanitized tests open thousands of descriptors.
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    resource.setrlimit(resource.RLIMIT_NOFILE, (min(8192, hard), hard))
    if o.command == 'build':
        return build(d, o.kind, o.j)
    sys.exit(not (run(d, o.kind, o.only, o.j, o.limit) if o.command == 'run' else run_faults(d, o.only, o.j, o.limit)))


if __name__ == '__main__':
    main()
