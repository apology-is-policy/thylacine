#!/usr/bin/env python3
# What release.sh asks of a feed, the file that tells an app of a newer version of itself. It is read here the
# way an app reads it, with the public key that the app has: neither Sparkle's tools nor the private key.
#
# usage: feed.py newest <feed>                             the highest version that it names, 0 without one
#        feed.py check <feed> <archive> <Info.plist> <address of the archive>
#                                                          whether an app with this Info.plist takes the archive
#        feed.py self-test
import base64, hashlib, plistlib, re, sys
import xml.etree.ElementTree as xml

SPARKLE = "{http://www.andymatuschak.org/xml-namespaces/sparkle}"
SIGNED = re.compile(rb"<!-- sparkle-signatures:\n(.*?)-->", re.S)

# Ed25519 as RFC 8032 has it, 5.1.7, for looking at signatures: nothing here is secret.
P = 2**255 - 19
L = 2**252 + 27742317777372353535851937790883648493
D = -121665 * pow(121666, P - 2, P) % P


def add(p, q):
    a, b = (p[1] - p[0]) * (q[1] - q[0]) % P, (p[1] + p[0]) * (q[1] + q[0]) % P
    c, d = 2 * p[3] * q[3] * D % P, 2 * p[2] * q[2] % P
    e, f, g, h = b - a, d - c, d + c, b + a
    return e * f % P, g * h % P, f * g % P, e * h % P


def times(n, p):
    q = (0, 1, 1, 0)
    while n:
        if n & 1:
            q = add(q, p)
        p, n = add(p, p), n >> 1
    return q


def point(b):
    y = int.from_bytes(b, "little")
    sign, y = y >> 255, y & (1 << 255) - 1
    if y >= P:
        return None
    xx = (y * y - 1) * pow(D * y * y + 1, P - 2, P) % P
    x = pow(xx, (P + 3) // 8, P)
    if (x * x - xx) % P:
        x = x * pow(2, (P - 1) // 4, P) % P
    if (x * x - xx) % P or (x == 0 and sign):
        return None
    x = P - x if x & 1 != sign else x
    return x, y, 1, x * y % P


BASE = point((4 * pow(5, P - 2, P) % P).to_bytes(32, "little"))


def signed(key, signature, pieces):
    """Whether `signature` is one of the bytes in `pieces` by the holder of the private half of `key`."""
    if len(key) != 32 or len(signature) != 64:
        return False
    a, r, s = point(key), point(signature[:32]), int.from_bytes(signature[32:], "little")
    if a is None or r is None or s >= L:
        return False
    h = hashlib.sha512(signature[:32] + key)
    for piece in pieces:
        h.update(piece)
    one, two = times(s, BASE), add(r, times(int.from_bytes(h.digest(), "little") % L, a))
    return (one[0] * two[2] - two[0] * one[2]) % P == 0 and (one[1] * two[2] - two[1] * one[2]) % P == 0


def pieces_of(path):
    with open(path, "rb") as f:
        while piece := f.read(1 << 20):
            yield piece


def items(feed):
    return xml.fromstring(feed).findall("./channel/item")


def version_of(item):
    v = item.findtext(SPARKLE + "version") or item.find("enclosure").get(SPARKLE + "version")
    if not re.fullmatch(r"[1-9][0-9]*", v or ""):
        sys.exit(f"feed.py: the feed names a version {v!r}, which is no number")
    return int(v)


def check(feed, archive, info, address):
    """What is wrong, or nothing."""
    text = open(feed, "rb").read()
    app = plistlib.load(open(info, "rb"))
    key = base64.b64decode(app["SUPublicEDKey"], validate=True)
    blocks = list(SIGNED.finditer(text))
    if len(blocks) != 1:
        return "the feed is not signed"
    lines = dict(l.split(": ", 1) for l in blocks[0][1].decode().splitlines() if ": " in l)
    content = text[: blocks[0].start()]
    if lines.get("length") != str(len(content)):
        return "the feed's signature is of another length"
    if not signed(key, base64.b64decode(lines.get("edSignature", "")), [content]):
        return "the feed is signed with another key than the app has"
    # All that an app believes is what was signed.
    if text[blocks[0].end() :].strip():
        return "the feed goes on behind its signature"
    all_ = items(content)
    if len(all_) != 1:
        return f"the feed names {len(all_)} versions, not one"
    item, there = all_[0], all_[0].find("enclosure")
    size = sum(map(len, pieces_of(archive)))
    for what, has, wants in (
        ("version", str(version_of(item)), app["CFBundleVersion"]),
        ("version for a person", item.findtext(SPARKLE + "shortVersionString"), app["CFBundleShortVersionString"]),
        ("oldest macOS", item.findtext(SPARKLE + "minimumSystemVersion"), app["LSMinimumSystemVersion"]),
        ("address", there.get("url"), address),
        ("length", there.get("length"), str(size)),
    ):
        if has != wants:
            return f"the feed's {what} is {has}, and not {wants}"
    if not signed(key, base64.b64decode(there.get(SPARKLE + "edSignature") or ""), pieces_of(archive)):
        return "the archive is signed with another key than the app has, or changed since"
    return None


def self_test():
    # RFC 8032, 7.1: tests 1 to 3.
    for key, message, signature in (
        ("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", b"",
         "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"),
        ("3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c", b"\x72",
         "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"),
        ("fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025", b"\xaf\x82",
         "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a"),
    ):
        key, signature = bytes.fromhex(key), bytes.fromhex(signature)
        assert signed(key, signature, [message]), message
        assert not signed(key, signature, [message, b"x"]), "another message"
        for i in (0, 31, 32, 63):
            other = bytearray(signature)
            other[i] ^= 1
            assert not signed(key, bytes(other), [message]), f"byte {i} of the signature"
        assert not signed(BASE[1].to_bytes(32, "little"), signature, [message]), "another key"
        # The same number once more round: a signature has one form.
        s = int.from_bytes(signature[32:], "little") + L
        assert not signed(key, signature[:32] + s.to_bytes(32, "little"), [message])
    print("feed.py: the self-test is done")


if __name__ == "__main__":
    how, rest = (sys.argv[1] if len(sys.argv) > 1 else ""), sys.argv[2:]
    if how == "newest" and len(rest) == 1:
        print(max(map(version_of, items(open(rest[0], "rb").read())), default=0))
    elif how == "check" and len(rest) == 4:
        why = check(*rest)
        if why:
            sys.exit(f"feed.py: {why}")
    elif how == "self-test" and not rest:
        self_test()
    else:
        sys.exit(__doc__ or "usage: feed.py newest <feed> | check <feed> <archive> <Info.plist> <address> | self-test")
