"""rehearse-start1.py TREE KERNEL ARCHIVE OUT MODE: start 1 with the files that go on its card, on QEMU's Raspberry Pi 4 (11.2 or later, $THYLACINE_QEMU, for its random number generator),
at the addresses of the card's config.txt, with a command line as the firmware makes it: the words of the public CM4 tree, and behind them the card's cmdline.txt. The console is the PL011, as the card has it.
MODE, for the kernel that goes on the card:
  word     the card as it is. QEMU's firmware does not know one of the questions, so there is no picture, and all else has to go on
  plain    without cmdline.txt: nothing about a screen may be said
  none     without the generator: no program may be started
and for the same kernel built with THYLACINE_FAULT_TEST=screen_of_qemu, which must NEVER go on a card:
  screen   with a picture: OUT/picture.ppm and picture.txt, and the 32 lines have to be the end of what the wire has
  refused  the firmware refuses a picture and gives it back: all else has to go on
  lost     the firmware falls silent: no picture, no card's look, and the start says so to its end
OUT/serial has what the machine says, OUT/timed the same by the time. The last line is "START1 PASS" or "START1 FAIL why"."""
import importlib.util, os, pathlib, re, struct, subprocess, sys, tempfile, time

TREE_AT = pathlib.Path(sys.argv[1]).resolve()
sys.path.insert(0, str(TREE_AT / 'tools'))
import fdt, logpicture  # noqa: E402
AT, TREE, ENTRY = 0x8000000, 0x4000000, 0x80000
PUBLIC = b'coherent_pool=1M 8250.nr_uarts=1 snd_bcm2835.enable_headphones=0 cgroup_disable=memory numa_policy=interleave nvme.max_host_mem_size_mb=32'
CARD = b' thylacine.log-screen=firmware'
WORDS = {'plain': b'', 'none': CARD, 'word': CARD, 'screen': CARD, 'refused': CARD + b' thylacine.test-firmware=refused', 'lost': CARD + b' thylacine.test-firmware=lost'}
FIRST = 'board-first: this machine runs from memory. The Warden is started once, and nothing else.'
LAST = 'board-first: RAM diagnostic only. No disk was opened. No login or retry.'
WHOLE = 'board-first: the Warden has ended with 0. The look is complete.'
ASKED = re.compile(r'board-owner: (\d+) answers in (\d+) s; the rate was between 0 and 0 Hz, and the firmware took \d+ us at the longest$')
# What QEMU's firmware answers, always the same: the owner may not vouch for it. The board's answers are others.
OWNER = ["board-owner: the clock's state: 00030001 answered 80000008: 0000000c 00000001", 'board-owner: its measured rate: 00030047 answered 80000000: 0000000c 00000000',
         "board-owner: the selector's pin: 00030043 answered 80000000: 00000084 00000000 00000000 00000000 00000000", 'board-owner: its level: 00030041 answered 80000000: 00000084 00000000',
         'board-owner: this answer does not fit: no card with it']
GOOD = ['  random: BCM2711 generator reseed OK', FIRST, 'warden: board-owner ask-only mmio=0xfe00b880+0x40 page=0xfe00b000 dma-max=4096 no card', *OWNER, ASKED, WHOLE, LAST]
SAYS = {
    'plain': GOOD,
    'word': ['  screen: no picture: the firmware does not know a question', *GOOD],
    'refused': ['  screen: no picture: another form', *GOOD],
    'screen': [re.compile(r'  screen: what is printed is on the monitor too: a picture at 0x[0-9a-f]{16}, \d+ bytes a line; '), *GOOD],
    # The kernel keeps the mailbox, so the owner gets none and says nothing, and the Warden says why it gives up.
    'lost': ['  screen: no picture: the firmware does not answer', '  screen: the firmware may still answer, so nobody asks it again: this start has no card',
             "  kobj_mmio: reserved kernel range the firmware's mailbox PA=0x00000000fe00b880 size=0x0000000000000040", FIRST,
             'warden: board diagnostic failed: owner closed stdout before READY', re.compile(r'board-first: the Warden has ended with 1\. The look is NOT complete\.$'), LAST],
    'none': ['EXTINCTION: CSPRNG unseeded: no source gave the boot reseed entropy; refusing to start userspace'],
}
# How no line begins.
NEVER = ['cardfs', 'Thylacine login', 'QEMU ONLY', 'warden: the card', '  screen: off']
MORE = {'plain': ['  screen:'], 'none': ['board-', 'warden', '  joey: rforking'], 'lost': [WHOLE, 'board-owner'], 'word': ['  screen: what'], 'refused': ['  screen: what'], 'screen': ['  screen: no picture']}
LIMIT, STAYS = 240, 6


def is_(want, line):
    """The whole line, or what a pattern says of it."""
    return bool(want.match(line)) if isinstance(want, re.Pattern) else line == want


def judge(mode, text, other, stayed, picture):
    """What is wrong with what the wire has, the other port has, and the monitor shows; `stayed`: for how long nothing more was waited for behind the last line."""
    whole, at, bad = text.replace('\r', '').splitlines(), 0, []
    for want in SAYS[mode]:                         # one behind the other
        n = next((i for i in range(at, len(whole)) if is_(want, whole[i])), None)
        if n is None:
            bad.append(f'it does not say {getattr(want, "pattern", want)!r}' + (' behind ' + repr(whole[at - 1][:80]) if at else ''))
        else:
            at = n + 1
        if (times := sum(is_(want, x) for x in whole)) > 1:
            bad.append(f'it says {times} times {getattr(want, "pattern", want)!r}')
    # One answer a second for a minute, or sixty of them (board-owner's look).
    for count, seconds in ((int(m[1]), int(m[2])) for m in map(ASKED.match, whole) if m):
        if not 1 <= count <= 60 or seconds < count - 1 or (count < 60 and seconds < 60):
            bad.append(f'{count} answers in {seconds} s cannot be')
    # With an emulator's firmware the owner says these six lines and no other.
    owner = [x for x in whole if x.startswith('board-owner:')]
    if ASKED in SAYS[mode] and (owner[:-1] != OWNER or not ASKED.match(owner[-1])):
        bad.append(f'the owner says {[x for x in owner if x not in OWNER and not ASKED.match(x)] or len(owner)}')
    never = NEVER + MORE.get(mode, []) + ([] if mode == 'none' else ['EXTINCTION: '])
    bad += [f'it says {x!r}' for x in whole if x.startswith(tuple(never))]
    if mode != 'none' and (behind := whole[next((i for i, x in enumerate(whole) if x.startswith(LAST)), len(whole)):]) and behind != [LAST]:
        bad.append(f'behind the last line comes {(behind[1:] or behind)[0]!r}')
    if stayed < STAYS:
        bad.append(f'it was looked at for {stayed:.1f} s behind its end, and not for {STAYS}')
    if other:
        bad.append('the other serial port is not silent')
    if mode == 'screen':
        if not picture:
            return bad + ['there is no picture']
        got = logpicture.read(picture)
        want = [' Thylacine: a copy of the console. Nothing here may ask you for a password.', *logpicture.log(text), *[''] * 12]
        bad += [f'line {n} of the monitor is {g!r}, and not {w!r}' for n, (g, w) in enumerate(zip(got, want, strict=True)) if g != w][:4]
    return bad


def main():
    kernel, ramfs, out = (pathlib.Path(a).resolve() for a in sys.argv[2:5])
    mode = sys.argv[5]
    spec = importlib.util.spec_from_file_location('bb', TREE_AT / 'tools/board-boots.py')
    sys.modules['bb'] = b = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(b)
    out.mkdir()
    tokens, reserve = fdt.decode(b.scanned())
    b.pi4(b'/soc/serial@7e201000')(tokens)
    b.prop(tokens, 'chosen', 'bootargs', PUBLIC + WORDS[mode] + b'\0')
    b.prop(tokens, 'chosen', 'linux,initrd-start', struct.pack('>I', AT))
    b.prop(tokens, 'chosen', 'linux,initrd-end', struct.pack('>I', AT + ramfs.stat().st_size))
    if mode == 'none':
        b.gone(tokens, b.RNG)
    (out / 'tree').write_bytes(fdt.encode(tokens, reserve))
    bad, text, stayed = [], '', 0
    with tempfile.TemporaryDirectory() as d, (out / 'qemu').open('wb') as log, (out / 'timed').open('w') as timed:
        s, began = pathlib.Path(d), time.time()
        vm = subprocess.Popen([os.environ['THYLACINE_QEMU'], '-M', 'raspi4b', '-kernel', str(kernel), '-display', 'none', '-monitor', 'none', '-qmp', f"unix:{s / 'q'},server=on,wait=off", '-S',
                               '-serial', f"file:{out / 'serial'}", '-serial', f"file:{out / 'aux'}", '-gdb', f"unix:{s / 'g'},server=on,wait=off",
                               '-device', f"loader,file={out / 'tree'},addr={TREE:#x},force-raw=on", '-device', f'loader,file={ramfs},addr={AT:#x},force-raw=on'],
                              stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
        try:
            monitor = b.Monitor(s / 'q', began + 30)
            monitor.until(rb'\{"QMP": .*?\}\r?\n')
            monitor.ask('qmp_capabilities')
            b.Debugger(s / 'g', began + 30).start(TREE, ENTRY)
            lines, end = 0, None                    # since when its last line is there
            while time.time() - began < LIMIT and vm.poll() is None:
                time.sleep(0.25)
                text = (out / 'serial').read_text(errors='replace').replace('\r', '')
                whole = text.split('\n')[:-1]
                for line in whole[lines:]:
                    timed.write(f'{time.time() - began:8.1f} {line}\n')
                lines = len(whole)
                # It stays when all is said, and nothing comes behind it.
                if end is None and any(is_(SAYS[mode][-1], x) for x in whole):
                    end = time.time()
                stayed = time.time() - end if end else 0
                if stayed >= STAYS:
                    break
            if vm.poll() is not None:
                bad.append(f'QEMU ended with {vm.returncode}')
            elif end is None:
                bad.append(f'it has no end within {LIMIT} s')
            else:
                monitor.ask('screendump', filename=str(out / 'picture.ppm'))
        except (OSError, ValueError) as e:
            bad.append(f'{e}: {(out / "qemu").read_text(errors="replace")[-300:]}')
        finally:
            vm.kill()
            vm.wait()
    dump = out / 'picture.ppm'
    bad += judge(mode, text, (out / 'aux').read_bytes(), stayed, dump.read_bytes() if dump.exists() else b'')
    if mode == 'screen' and dump.exists():
        (out / 'picture.txt').write_text('\n'.join(logpicture.read(dump.read_bytes())) + '\n')
    whole = text.splitlines()
    for x in whole[-45:]:
        print('   ', x[:200])
    print(f'{mode}: {time.time() - began:.0f} s, {len(whole)} lines')
    print('START1 ' + ('FAIL ' + '; '.join(bad) if bad else 'PASS'))
    return bool(bad)


if __name__ == '__main__':
    sys.exit(main())
