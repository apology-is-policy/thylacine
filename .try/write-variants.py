"""write-variants.py TREE LINE OUTDIR: the archive of the rehearsal of BOARD-STORAGE-DESIGN 13 with the server as it is (right.cpio), with servers that are spoilt in one thing each, and the unit's own archive (cm4.cpio).
One target directory for all: a spoilt server is the only program that is built anew. The sources are put back. Prints a digest for each."""
import hashlib, importlib.util, pathlib, sys, tempfile
tree, line, out = (pathlib.Path(a).resolve() for a in sys.argv[1:4])
sys.path.insert(0, str(tree / "tools"))


def load(name):
    s = importlib.util.spec_from_file_location(name.replace("-", "_"), tree / "tools" / f"{name}.py"); m = importlib.util.module_from_spec(s); s.loader.exec_module(m); return m


CARD, DISK = tree / "usr/lib/sdhci/src/card.rs", tree / "usr/lib/sdhci/src/disk.rs"
READS = "    fn read_once(&mut self, at: u64, buf: &mut [u8]) -> Result<(), Error> {\n"
WRITES = "    fn write_once(&mut self, at: u64, buf: &[u8]) -> Result<(), Error> {\n"
COUNT = "        static N: core::sync::atomic::AtomicU32 = core::sync::atomic::AtomicU32::new(0);\n        let n = N.fetch_add(1, core::sync::atomic::Ordering::Relaxed);\n"
VARIANTS = {
    # The transfer number 50 fails once and is good at the second try: long before the half minute is over.
    "repeats": (CARD, READS, READS + COUNT + '        if n == 50 {\n            return Err(Error::Controller("made up: a transfer that fails once"));\n        }\n'),
    "loses-a-bit": (CARD, "        self.command(if several { 25 } else { 24 }, at as u32, Answer", "        self.command(if several { 25 } else { 24 }, (at & !(1 << 20)) as u32, Answer"),
    "first-lost": (CARD, WRITES, WRITES + COUNT + "        if n == 0 {\n            return self.ready(PROGRAM);\n        }\n"),
    "all-lost": (CARD, WRITES, WRITES + "        if at < u64::MAX {\n            return self.ready(PROGRAM);\n        }\n"),
    "zeroes": (DISK, "                one[skip..skip + part].copy_from_slice(&data[done..done + part]);\n", "                one = [0u8; SECTOR];\n                one[skip..skip + part].copy_from_slice(&data[done..done + part]);\n"),
}
p, reader = load("board-write-ramfs"), load("board-read-ramfs")
said, seen = p.written(line), {}
out.mkdir(exist_ok=True)


def put(name, data):
    (out / f"{name}.cpio").write_bytes(data); seen[name] = hashlib.sha256(data).hexdigest()
    print(f"ARCHIVE {name} {len(data)} {seen[name]}", flush=True)


(tree / "build").mkdir(exist_ok=True)
with tempfile.TemporaryDirectory(prefix="variants-", dir=tree / "build") as d:
    d = pathlib.Path(d)
    p.link(d, "cm4"); release = p.link(d, "qemu-owner")
    put("right", p.archive(release, "qemu-owner", said)); put("cm4", p.archive(release, "cm4", said))
    # The packer of the start that reads knows its programs too.
    reader.link(d, "cm4"); print("ARCHIVE the reader's packer takes", len(reader.archive(release, "cm4", b"salt=0123456789abcdef 2=196605 3=3862528\n")), "bytes", flush=True)
    for name, (path, old, new) in VARIANTS.items():
        text = path.read_text()
        if text.count(old) != 1: sys.exit(f"{name} does not find its text once")
        path.write_text(text.replace(old, new))
        try:
            p.ram.build(d, [["-p", "cardfs", "--bins"]]); put(name, p.archive(release, "qemu-owner", said))
        finally:
            path.write_text(text)
if len(set(seen.values())) != len(seen): sys.exit("two archives are the same")
