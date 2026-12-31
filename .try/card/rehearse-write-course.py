"""How often DKIOCEJECT is refused with EBUSY for a made-up disk that was opened for writing, who has it open then, and for how long. DIR is new."""
import fcntl, os, pathlib, plistlib, subprocess, sys, time
T = pathlib.Path(sys.argv[1]).resolve(); T.mkdir(); N = int(os.environ.get('N', 40))
out = lambda *a: subprocess.run([str(x) for x in a], capture_output=True, check=True).stdout
img, SIZE = T / 'i', 96 << 20
row = lambda kind, first, n: bytes([0, 254, 255, 255, kind, 254, 255, 255]) + first.to_bytes(4, 'little') + n.to_bytes(4, 'little')
table = bytes(446) + row(0x0c, 2048, 65536) + row(0x39, 67584, 65536) + row(0x39, 133120, (SIZE >> 9) - 133120) + bytes(16) + b'\x55\xaa'
with open(img, 'xb') as f: f.write(table); f.truncate(SIZE)
print(out('sw_vers', '-productVersion').decode().strip(), flush=True)
busy, longest = 0, 0
for i in range(N):
    e = plistlib.loads(out('hdiutil', 'attach', '-plist', '-nomount', '-imagekey', 'diskimage-class=CRawDiskImage', img))['system-entities']
    d = min((x['dev-entry'] for x in e), key=len)
    info = plistlib.loads(out('diskutil', 'info', '-plist', d))
    if info.get('BusProtocol') != 'Disk Image': sys.exit(f'{d} is no disk of ours')
    fd = os.open(d.replace('/dev/', '/dev/r'), os.O_RDWR)
    os.pwrite(fd, table, 0); fcntl.ioctl(fd, 0x20006416)
    t = time.time()
    while os.pread(fd, 1 << 20, 0) and time.time() - t < (i % 5) * 0.2: pass
    t = time.time(); tries = 0
    while True:
        try: fcntl.ioctl(fd, 0x20006415); break
        except OSError as x:
            tries += 1
            if tries == 1:
                busy += 1
                r = subprocess.run((['sudo', '-n'] if os.environ.get('CI') else []) + ['lsof', d, d.replace('/dev/', '/dev/r')], capture_output=True, text=True)
                print(f'{i}: {x}\n{r.stdout[-900:]}{r.stderr[-200:]}', flush=True)
            if time.time() - t > 20: print('never'); break
            time.sleep(0.05)
    if tries: longest = max(longest, time.time() - t); print(f'{i}: ejected after {tries} more tries, {time.time() - t:.2f} s', flush=True)
    os.close(fd)
    for _ in range(40):
        if not any(x['image-path'] == str(img) for x in plistlib.loads(out('hdiutil', 'info', '-plist'))['images']): break
        time.sleep(0.1)
    else: print(f'{i}: still attached', flush=True); subprocess.run(['hdiutil', 'detach', d], capture_output=True)
print(f'PASS: {busy} of {N} were busy, the longest {longest:.2f} s')
