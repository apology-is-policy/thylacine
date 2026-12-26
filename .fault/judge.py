import re, sys
m, log, want = sys.argv[1], open(sys.argv[2], errors="replace").read().replace("\r", ""), [w for w in sys.argv[3].split() if w[0] != "~"]
red, ran = {}, 0
for n, rest in re.findall(r"\[test\] (\S+) \.\.\. ((?:(?!\[test\]).)*)", log, re.S):
    ran += 1; f = re.search(r"FAIL: ([^\n]*)", rest)
    if f: red[n] = f[1]
done = re.search(r"tests: [^\n]*", log); ok = bool(done) and ran > 0 and (set(want) <= set(red) if want else not red)
if want and want[0][0] == "!":    # the machine stops at the fault itself
    done = re.search(r"EXTINCTION: [^\n]*", log); ok = bool(done) and want[0][1:].replace("_", " ") in done[0]
print("ok " if ok else "BAD", m + ":", done[0].strip() if done else "the suite did not end", f"ran {ran}", "red:", "; ".join(f"{n} ({w[:60]})" for n, w in red.items()) or "nothing",
      "[also: " + " ".join(sorted(set(red) - set(want))) + "]" if set(red) - set(want) else ""); sys.exit(not ok)
