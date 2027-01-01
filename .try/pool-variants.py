"""pool-variants.py TREE SERVER OUTDIR: the card of the rehearsal of BOARD-STORAGE-DESIGN 14 (4096 MiB, with the old bytes of section 13 under the pool), its key, the lines of both starts, and the archives:
right-1.cpio and right-2.cpio for the emulator, cm4-1.cpio and cm4-2.cpio as the unit's would be, all with the key of this pool, which opens no other. Prints a digest for each."""
import hashlib, importlib.util, os, pathlib, subprocess, sys, tempfile
tree, server, out = (pathlib.Path(a).resolve() for a in sys.argv[1:4])
sys.path.insert(0, str(tree / "tools"))


def load(name):
    s = importlib.util.spec_from_file_location(name.replace("-", "_"), tree / "tools" / f"{name}.py"); m = importlib.util.module_from_spec(s); s.loader.exec_module(m); return m


p, old, maker = load("board-pool-ramfs"), load("board-write-card"), load("board-pool-card")
out.mkdir(exist_ok=True); os.umask(0o077)
line = old.make(out / "card.img", out / "old.card", 0x0123456789abcdef, 0xfedcba9876543210, 4096, None, 64, 96)
_, _, system, pool = old.told(line.encode())
maker.make(out / "made", system, pool, int.from_bytes(os.urandom(8), "big")); print("LAID", maker.lay(out / "made", out / "card.img"), flush=True)
for name in ("system.key", "start-1.card", "start-2.card"): os.rename(out / "made" / name, out / name)
(out / "made/pool.img").unlink(); (out / "made/made.log").unlink(); (out / "made").rmdir()
digest = hashlib.sha256(server.read_bytes()).hexdigest(); daemon, key = p.server(server, digest), p.key(out / "system.key"); print("SERVER", digest, flush=True)
(tree / "build").mkdir(exist_ok=True)
with tempfile.TemporaryDirectory(prefix="variants-", dir=tree / "build") as d:
    d = pathlib.Path(d); p.writer.link(d, "cm4", "board-pool"); release = p.writer.link(d, "qemu-owner", "board-pool")
    for start in (1, 2):
        card = p.told(out / f"start-{start}.card")
        for name, profile in (("right", "qemu-owner"), ("cm4", "cm4")):
            data = p.archive(release, profile, card, key, daemon); path = out / f"{name}-{start}.cpio"; path.write_bytes(data); p.verify(path, data, profile)
            print(f"ARCHIVE {name}-{start} {len(data)} {hashlib.sha256(data).hexdigest()}", flush=True)
