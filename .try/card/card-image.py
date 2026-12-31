#!/usr/bin/env python3
"""card-image.py STAGE OUT KERNEL_SHA256 ARCHIVE_SHA256 query|read|write: the first 513 MiB of the card for a start from RAM, as a file. No disk is written.
`query` is start 1, the owner that asks for a minute, `read` start 2, the reader of the card, and `write` the one that writes to it. The table and the other two partitions of these two plan.py puts to it.

STAGE is the staging folder of docs/TOOLING.md 2.1 (HDMI variant), OUT a new folder outside of it. The two digests are those of build-start.py's
manifest, never of the files in STAGE. Astra's checker (checker/, 282f19c9f2f9) looks at STAGE before, and at the finished image, mounted for reading, behind it.
Both reports have to be the same. OUT comes to be at the end, when nothing went wrong: card.img, stage.json, image.json, SHA256."""
import contextlib, hashlib, json, os, pathlib, plistlib, re, shutil, subprocess, sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import layout  # noqa: E402

DIRS, FILES = {'overlays'}, {'config.txt', 'cmdline.txt', 'thylacine.bin', 'diagnostic.cpio', 'start4.elf', 'fixup4.dat', 'bcm2711-rpi-cm4.dtb', 'overlays/disable-bt.dtbo'}


PROFILE = {'query': ('query_sha256', lambda digests: ['--query-sha256', *digests, '--query-screen']), 'read': ('cm4_read_sha256', lambda digests: ['--cm4-read-sha256', *digests]),
           'write': ('cm4_write_sha256', lambda digests: ['--cm4-write-sha256', *digests])}


def run(*what):
    r = subprocess.run([str(x) for x in what], capture_output=True)
    if r.returncode:
        raise SystemExit(f'NO IMAGE: {what[0]} {what[1]}: {(r.stderr or r.stdout).decode(errors="replace").strip()[-300:]}')
    return r.stdout


def entries(root):
    """Every name below, with the bytes of the files. A link or anything else that is neither a file nor a folder ends it."""
    dirs, files = set(), {}
    for at, below, here in os.walk(root, onerror=lambda e: (_ for _ in ()).throw(e)):
        for n in below + here:
            p = pathlib.Path(at, n)
            name = str(p.relative_to(root))
            if p.is_symlink() or not (p.is_dir() or p.is_file()):
                raise SystemExit(f'NO IMAGE: {name} is neither a file nor a folder')
            if p.is_dir():
                dirs.add(name)
            else:
                files[name] = p.read_bytes()
    return dirs, files


def only_these(root):
    dirs, files = entries(root)
    if dirs != DIRS or set(files) != FILES:
        raise SystemExit(f'NO IMAGE: too much or too little: {sorted((dirs ^ DIRS) | (set(files) ^ FILES))}')
    return files


def checked(root, digests, kind):
    return json.loads(run(sys.executable, '-IB', HERE / 'checker/check-uconsole-boot.py', '--pl011', '--config', root / 'config.txt', '--dtb-pa', '0x4000000', '--kernel', root / 'thylacine.bin',
                          '--kernel-pa', '0x80000', '--ramfs', root / 'diagnostic.cpio', '--ramfs-pa', '0x8000000', *PROFILE[kind][1](digests)))


def ours(img):
    """The disks that this very file is attached as."""
    return [sorted(e['dev-entry'] for e in i['system-entities'] if 'dev-entry' in e) for i in plistlib.loads(run('hdiutil', 'info', '-plist'))['images'] if os.path.realpath(i['image-path']) == str(img)]


@contextlib.contextmanager
def attached(img, *how):
    """Its one partition. What hdiutil says is held against its own list, so that nothing but this file is formatted, mounted or detached."""
    if ours(img):
        raise SystemExit('NO IMAGE: it is attached already')
    run('hdiutil', 'attach', '-nomount', *how, '-imagekey', 'diskimage-class=CRawDiskImage', img)
    mine = ours(img)
    whole = mine[0][0] if mine and mine[0] else None
    try:
        if len(mine) != 1 or not re.fullmatch(r'/dev/disk\d+', whole or '') or mine[0] != [whole, whole + 's1']:
            raise SystemExit(f'NO IMAGE: it is attached as {mine}')
        yield whole + 's1'
    finally:
        if whole:
            run('hdiutil', 'detach', whole)
        if ours(img):
            raise SystemExit('NO IMAGE: it is still attached')


@contextlib.contextmanager
def mounted(part, at, *how):
    at.mkdir()
    run('diskutil', 'mount', *how, 'nobrowse', '-mountPoint', at, part)
    try:
        if not any(line.startswith(f'{part} on {at} (') for line in run('mount').decode().splitlines()):
            raise SystemExit(f'NO IMAGE: {part} is not at {at}')
        yield at
    finally:
        run('diskutil', 'unmount', at)
    if at.exists():
        at.rmdir()


def make(stage, work, digests, kind):
    img, mnt = work / 'card.img', work / 'mnt'
    before = checked(stage, digests, kind)
    files = only_these(stage)
    with open(img, 'xb') as f:
        f.write(layout.MBR)
        f.truncate(layout.FRONT)
    with attached(img) as part:
        run('newfs_msdos', '-F', 32, '-S', layout.SECTOR, '-c', layout.PER_CLUSTER, '-o', layout.FIRST, '-s', layout.COUNT, '-v', 'THYLACINE', part.replace('/dev/', '/dev/r'))
        with mounted(part, mnt):
            for d in DIRS:
                (mnt / d).mkdir()
            for name, data in files.items():
                with open(mnt / name, 'xb') as f:
                    f.write(data)
                    f.flush()
                    os.fsync(f.fileno())
            # What macOS puts beside them: its marks of where a file came from, and its log of changes.
            for p in [*mnt.rglob('._*')]:
                p.unlink(missing_ok=True)
            if (mnt / '.fseventsd').exists():
                shutil.rmtree(mnt / '.fseventsd')
    why = layout.why_not(img.read_bytes())
    if why:
        raise SystemExit('NO IMAGE: ' + why)
    with attached(img, '-readonly') as part:
        run('fsck_msdos', '-n', part.replace('/dev/', '/dev/r'))
        with mounted(part, mnt, 'readOnly') as at:
            if only_these(at) != files:
                raise SystemExit('NO IMAGE: a file on it is another one')
            after = checked(at, digests, kind)
    if after != before or only_these(stage) != files or set(before[PROFILE[kind][0]]) != FILES:
        raise SystemExit('NO IMAGE: the checker says something else of the image than of the folder, or the folder changed')
    for name, data in (('stage.json', before), ('image.json', after)):
        (work / name).write_text(json.dumps(data, indent=1))
    sha = hashlib.sha256(img.read_bytes()).hexdigest()
    (work / 'SHA256').write_text(sha + '  card.img\n')
    img.chmod(0o400)
    return sha


def main(a):
    if len(a) != 5 or not all(re.fullmatch('[0-9a-f]{64}', x) for x in a[2:4]) or a[4] not in PROFILE:
        sys.exit(__doc__)
    stage, out = pathlib.Path(a[0]), pathlib.Path(a[1])
    if stage.is_symlink() or not stage.is_dir() or os.path.lexists(out) or not out.parent.is_dir():
        sys.exit('NO IMAGE: STAGE has to be a real folder and OUT a new one')
    stage, out = stage.resolve(), out.parent.resolve() / out.name
    if stage == out or stage in out.parents:
        sys.exit('NO IMAGE: OUT lies in STAGE')
    work = out.parent / (out.name + '.part')
    os.mkdir(work, 0o700)                       # one that is there already is somebody's to look at
    sha = make(stage, work, a[2:4], a[4])
    if os.path.lexists(out):
        sys.exit(f'NO IMAGE: {out} came to be meanwhile')
    os.rename(work, out)
    print(f'{out}/card.img: {layout.FRONT} bytes, sha256 {sha}')


if __name__ == '__main__':
    main(sys.argv[1:])
