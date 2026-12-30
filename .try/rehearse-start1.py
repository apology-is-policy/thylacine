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

tree, kernel, ramfs, out = (pathlib.Path(a).resolve() for a in sys.argv[1:5])
MODE = sys.argv[5]
assert MODE in ('word', 'plain', 'none', 'screen', 'refused', 'lost')
sys.path.insert(0, str(tree / 'tools'))
import fdt, logpicture  # noqa: E402
spec = importlib.util.spec_from_file_location('bb', tree / 'tools/board-boots.py')
sys.modules['bb'] = b = importlib.util.module_from_spec(spec)
spec.loader.exec_module(b)
AT, TREE, ENTRY = 0x8000000, 0x4000000, 0x80000
PUBLIC = b'coherent_pool=1M 8250.nr_uarts=1 snd_bcm2835.enable_headphones=0 cgroup_disable=memory numa_policy=interleave nvme.max_host_mem_size_mb=32'
CARD = b' thylacine.log-screen=firmware'
WORDS = {'plain': b'', 'none': CARD, 'word': CARD, 'screen': CARD, 'refused': CARD + b' thylacine.test-firmware=refused', 'lost': CARD + b' thylacine.test-firmware=lost'}[MODE]
FIRST = 'board-first: this machine runs from memory. The Warden is started once, and nothing else.'
LAST = 'board-first: RAM diagnostic only. No disk was opened. No login or retry.'
WHOLE = 'board-first: the Warden has ended with 0. The look is complete.'
ASKED = re.compile(r'board-owner: \d+ answers in \d+ s; the rate was between \d+ and \d+ Hz, and the firmware took \d+ us at the longest')
GOOD = ['  random: BCM2711 generator reseed OK', FIRST, ASKED, WHOLE, LAST]
SAYS = {
    'plain': GOOD,
    'word': ['  screen: no picture: the firmware does not know a question', *GOOD],
    'refused': ['  screen: no picture: another form', *GOOD],
    'screen': [re.compile(r'  screen: what is printed is on the monitor too: a picture at 0x[0-9a-f]{16}, \d+ bytes a line; '), *GOOD],
    'lost': ['  screen: no picture: the firmware does not answer', '  screen: the firmware may still answer, so nobody asks it again: this start has no card', FIRST, re.compile(r'board-first: .* The look is NOT complete\.'), LAST],
    'none': ['EXTINCTION: CSPRNG unseeded'],
}[MODE]
NEVER = {'plain': ['  screen:'], 'none': ['board-first']}.get(MODE, []) + ([] if MODE == 'none' else ['EXTINCTION: ']) + ([WHOLE, 'board-owner: answer'] if MODE == 'lost' else []) + ['cardfs', 'Thylacine login', 'QEMU ONLY', 'warden: the card']
LIMIT, STAYS = 240, 6


def is_(want, line):
    return want.match(line) if isinstance(want, re.Pattern) else line.startswith(want)


def main():
    out.mkdir()
    tokens, reserve = fdt.decode(b.scanned())
    b.pi4(b'/soc/serial@7e201000')(tokens)
    b.prop(tokens, 'chosen', 'bootargs', PUBLIC + WORDS + b'\0')
    b.prop(tokens, 'chosen', 'linux,initrd-start', struct.pack('>I', AT))
    b.prop(tokens, 'chosen', 'linux,initrd-end', struct.pack('>I', AT + ramfs.stat().st_size))
    if MODE == 'none':
        b.gone(tokens, b.RNG)
    (out / 'tree').write_bytes(fdt.encode(tokens, reserve))
    bad, text = [], ''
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
            lines, end = 0, None
            while time.time() - began < LIMIT and vm.poll() is None:
                time.sleep(0.25)
                text = (out / 'serial').read_text(errors='replace').replace('\r', '')
                whole = text.split('\n')[:-1]
                for line in whole[lines:]:
                    timed.write(f'{time.time() - began:8.1f} {line}\n')
                lines = len(whole)
                # It stays when all is said, and nothing comes behind it.
                if end is None and any(is_(SAYS[-1], x) for x in whole):
                    end = time.time() + STAYS
                if end and time.time() > end:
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
    whole, at = text.splitlines(), 0
    for want in SAYS:                               # one behind the other
        n = next((i for i in range(at, len(whole)) if is_(want, whole[i])), None)
        if n is None:
            bad.append(f'it does not say {getattr(want, "pattern", want)!r}' + (' behind ' + repr(whole[at - 1][:80]) if at else ''))
        else:
            at = n + 1
    bad += [f'it says {x!r}' for x in whole if x.startswith(tuple(NEVER))]
    if MODE != 'none' and whole and not is_(LAST, whole[-1]):
        bad.append(f'behind the last line comes {whole[-1]!r}')
    if (out / 'aux').read_bytes():
        bad.append('the other serial port is not silent')
    if MODE == 'screen' and (out / 'picture.ppm').exists():
        got = logpicture.read((out / 'picture.ppm').read_bytes())
        (out / 'picture.txt').write_text('\n'.join(got) + '\n')
        want = [' Thylacine: a copy of the console. Nothing here may ask you for a password.', *logpicture.log(text), *[''] * 12]
        bad += [f'line {n} of the monitor is {g!r}, and not {w!r}' for n, (g, w) in enumerate(zip(got, want, strict=True)) if g != w][:4]
    for x in whole[-45:]:
        print('   ', x[:200])
    print(f'{MODE}: {time.time() - began:.0f} s, {len(whole)} lines')
    print('START1 ' + ('FAIL ' + '; '.join(bad) if bad else 'PASS'))
    return bool(bad)


if __name__ == '__main__':
    sys.exit(main())
