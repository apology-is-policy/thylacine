"""pool-variants.py TREE SERVER OUTDIR: the card of the rehearsal of BOARD-STORAGE-DESIGN 14 (4096 MiB, with the old bytes of section 13 under the pool), its key, the lines of both starts, and the archives:
right-1.cpio and right-2.cpio for the emulator, cm4-1.cpio and cm4-2.cpio as the unit's would be, all with the key of this pool, which opens no other. Then start 1 with one thing spoilt in each: another salt,
another pool's key, the servers stratumd-NAME that lie beside SERVER, and a card's server that is built anew with a fault. The sources are put back. Prints a digest for each."""
import hashlib, importlib.util, os, pathlib, subprocess, sys, tempfile
tree, server, out = (pathlib.Path(a).resolve() for a in sys.argv[1:4])
sys.path.insert(0, str(tree / "tools"))


def load(name):
    s = importlib.util.spec_from_file_location(name.replace("-", "_"), tree / "tools" / f"{name}.py"); m = importlib.util.module_from_spec(s); s.loader.exec_module(m); return m


CARD, DISK, FILES, COURSE = (tree / "usr" / f for f in ("lib/sdhci/src/card.rs", "lib/sdhci/src/disk.rs", "cardfs/src/lib.rs", "board-read/src/pool/course.rs"))
READS = "    fn read_once(&mut self, at: u64, buf: &mut [u8]) -> Result<(), Error> {\n"
WRITES = "    fn write_once(&mut self, at: u64, buf: &[u8]) -> Result<(), Error> {\n"
COUNT = "        static N: core::sync::atomic::AtomicU32 = core::sync::atomic::AtomicU32::new(0);\n        let n = N.fetch_add(1, core::sync::atomic::Ordering::Relaxed);\n"
OPENS = "                    Node::Health => self.health = Numbers::of(self.disks.health()),\n"
DROPS = "        if matches!(f.take(), Some(Fid { open: Some(1..), .. })) {\n"
SIZE = "/// The message size for a client that takes `most`"
VARIANTS = {
    # The transfer number 50 fails once and is good at the second try: long before the half minute is over.
    "repeats": [(CARD, READS, READS + COUNT + '        if n == 50 {\n            return Err(Error::Controller("made up: a transfer that fails once"));\n        }\n')],
    "loses-a-bit": [(CARD, "        self.command(if several { 25 } else { 24 }, at as u32, Answer", "        self.command(if several { 25 } else { 24 }, (at & !(1 << 20)) as u32, Answer")],
    "first-lost": [(CARD, WRITES, WRITES + COUNT + "        if n == 0 {\n            return self.ready(PROGRAM);\n        }\n")],
    "some-lost": [(CARD, WRITES, WRITES + COUNT + "        if n % 50 == 49 {\n            return self.ready(PROGRAM);\n        }\n")],
    "all-lost": [(CARD, WRITES, WRITES + "        if at < u64::MAX {\n            return self.ready(PROGRAM);\n        }\n")],
    "zeroes": [(DISK, "                one[skip..skip + part].copy_from_slice(&data[done..done + part]);\n", "                one = [0u8; SECTOR];\n                one[skip..skip + part].copy_from_slice(&data[done..done + part]);\n")],
    # The hundredth write has no answer, and the steps have a minute and a half instead of half an hour.
    "hangs": [(CARD, WRITES, WRITES + COUNT + "        while n == 100 {\n            core::hint::spin_loop();\n        }\n"), (COURSE, "pub const WRITING: u64 = 1800 * SECOND;", "pub const WRITING: u64 = 90 * SECOND;")],
    # Partition 3 is free again only when it was asked for three times more.
    "lingers": [(FILES, SIZE, "static LEFT: core::sync::atomic::AtomicU32 = core::sync::atomic::AtomicU32::new(0);\n\n" + SIZE),
                (FILES, OPENS, "                    Node::Disk(Which::Pool) if LEFT.load(core::sync::atomic::Ordering::Relaxed) > 0 => {\n                        LEFT.fetch_sub(1, core::sync::atomic::Ordering::Relaxed);\n                        return Err(E_BUSY);\n                    }\n" + OPENS),
                (FILES, DROPS, "        let gone = f.take();\n        if matches!(gone, Some(Fid { node: Node::Disk(Which::Pool), open: Some(_), .. })) {\n            LEFT.store(3, core::sync::atomic::Ordering::Relaxed);\n        }\n" + DROPS.replace("f.take()", "gone"))],
    # Somebody has it, and nobody ever gets it for writing.
    "kept": [(FILES, OPENS, "                    Node::Disk(Which::Pool) if access != 0 => return Err(E_BUSY),\n" + OPENS)],
}
p, old, maker = load("board-pool-ramfs"), load("board-write-card"), load("board-pool-card")
out.mkdir(exist_ok=True); os.umask(0o077)
line = old.make(out / "card.img", out / "old.card", 0x0123456789abcdef, 0xfedcba9876543210, 4096, None, 64, 96)
_, _, system, pool = old.told(line.encode())
salt = int.from_bytes(os.urandom(8), "big"); maker.make(out / "made", system, pool, salt); print("LAID", maker.lay(out / "made", out / "card.img"), flush=True)
for name in ("system.key", "start-1.card", "start-2.card"): os.rename(out / "made" / name, out / name)
maker.make(out / "other", system, pool, salt ^ 1)
daemon_of = lambda path: p.server(path, hashlib.sha256(path.read_bytes()).hexdigest())
daemon, key = daemon_of(server), p.key(out / "system.key"); print("SERVER", hashlib.sha256(daemon).hexdigest(), flush=True)
other = [("salt", p.told(out / "other/start-1.card"), key, daemon), ("key", p.told(out / "start-1.card"), p.key(out / "other/system.key"), daemon)]
for path in sorted(server.parent.glob(server.name + "-*")): other.append((path.name[len(server.name) + 1:], p.told(out / "start-1.card"), key, daemon_of(path)))
for d in ("made", "other"):
    for f in (out / d).iterdir(): f.unlink()
    (out / d).rmdir()
seen = {}


def put(name, profile, line, key, daemon):
    data = p.archive(release, profile, line, key, daemon); path = out / f"{name}.cpio"; path.write_bytes(data); p.verify(path, data, profile); seen[name] = hashlib.sha256(data).hexdigest()
    print(f"ARCHIVE {name} {len(data)} {seen[name]}", flush=True)


(tree / "build").mkdir(exist_ok=True)
with tempfile.TemporaryDirectory(prefix="variants-", dir=tree / "build") as d:
    d = pathlib.Path(d); p.writer.link(d, "cm4", "board-pool"); release = p.writer.link(d, "qemu-owner", "board-pool")
    for start in (1, 2):
        card = p.told(out / f"start-{start}.card")
        for name, profile in (("right", "qemu-owner"), ("cm4", "cm4")): put(f"{name}-{start}", profile, card, key, daemon)
    for name, *what in other: put(f"{name}-1", "qemu-owner", *what)
    for name, edits in VARIANTS.items():
        was = {}
        try:
            for path, a, b in edits:
                text = path.read_text(); was.setdefault(path, text)
                if text.count(a) != 1: sys.exit(f"{name} does not find its text once: {a!r}")
                path.write_text(text.replace(a, b))
            p.writer.link(d, "qemu-owner", "board-pool"); put(f"{name}-1", "qemu-owner", p.told(out / "start-1.card"), key, daemon)
        finally:
            for path, text in was.items(): path.write_text(text)
if len(set(seen.values())) != len(seen): sys.exit("two archives are the same")
