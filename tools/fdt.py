"""Device trees for the host tests, without dtc: a text, a blob, and back.

A tree here is the list of its tokens, so that a test can build what no compiler
would: ("node", name), ("prop", name, value), ("end",), ("nop",), ("stop",), and
("word", n) for any other. The text is the part of the dts language that the
tests use: nodes, properties of strings, <cells> and [bytes], /memreserve/ and
comments. Labels, references and includes are refused. The blob is version 17
(devicetree-specification v0.4, chapter 5).
"""
from __future__ import annotations

import pathlib
import re
import struct
import subprocess

MAGIC = 0xD00DFEED
WORDS = {"node": 1, "end": 2, "prop": 3, "nop": 4, "stop": 9}
_VALUE = r'"[^"]*"|<[^<>]*>|\[[0-9a-fA-F\s]*\]'
_TEXT = re.compile(r"""\s*(?:
    (?P<version>/dts-v1/\s*;)
  | /memreserve/\s+(?P<at>\w+)\s+(?P<size>\w+)\s*;
  | (?P<node>/|[\w,.+-]+(?:@[\w,.+-]+)?)\s*\{
  | (?P<end>\}\s*;)
  | (?P<prop>[\w,.+?\#-]+)\s*(?:=\s*(?P<value>(?:%s)(?:\s*,\s*(?:%s))*)\s*)?;
)""" % (_VALUE, _VALUE), re.X)


def _bytes(value: str | None) -> bytes:
    out = b""
    for part in re.findall(_VALUE, value or ""):
        inside = part[1:-1]
        if part[0] == '"':
            out += inside.encode() + b"\0"
        elif part[0] == "[":
            out += bytes.fromhex(inside)
        else:
            out += b"".join(struct.pack(">I", int(cell, 0)) for cell in inside.split())
    return out


def parse(text: str) -> tuple[list[tuple], list[tuple[int, int]]]:
    """The tokens of a dts text, and the entries of its table of reserved memory."""
    text = re.sub(r"/\*.*?\*/|//[^\n]*", "", text, flags=re.S).strip()
    tokens: list[tuple] = []
    reserve, at, depth = [], 0, 0
    while at < len(text):
        m = _TEXT.match(text, at)
        if not m:
            raise ValueError(f"not in the part of dts that is read here: {text[at:at + 60]!r}")
        at = m.end()
        if m["at"]:
            reserve.append((int(m["at"], 0), int(m["size"], 0)))
        elif m["node"]:
            tokens.append(("node", "" if m["node"] == "/" else m["node"]))
            depth += 1
        elif m["end"]:
            tokens.append(("end",))
            depth -= 1
        elif m["prop"]:
            tokens.append(("prop", m["prop"], _bytes(m["value"])))
    if depth != 0:
        raise ValueError("a node is not closed")
    return tokens + [("stop",)], reserve


def _padded(data: bytes) -> bytes:
    return data + bytes(-len(data) % 4)


def encode(tokens, reserve=(), *, strings_first=False, gap=0, pad=0) -> bytes:
    """The blob. `gap` bytes lie between its blocks and `pad` behind the last."""
    names: dict[str, int] = {}
    strings, tree = b"", b""
    for kind, *rest in tokens:
        if kind == "word":
            tree += struct.pack(">I", rest[0])
            continue
        tree += struct.pack(">I", WORDS[kind])
        if kind == "node":
            tree += _padded(rest[0].encode() + b"\0")
        elif kind == "prop":
            name, value = rest
            if name not in names:
                names[name] = len(strings)
                strings += name.encode() + b"\0"
            tree += struct.pack(">2I", len(value), names[name]) + _padded(value)
    table = b"".join(struct.pack(">2Q", *entry) for entry in (*reserve, (0, 0)))
    body, where = table + bytes(gap), {}
    blocks = [("strings", _padded(strings)), ("tree", tree)]
    for what, block in blocks if strings_first else reversed(blocks):
        where[what] = 40 + len(body)
        body += block + bytes(gap)
    body += bytes(pad)
    return struct.pack(">10I", MAGIC, 40 + len(body), where["tree"], where["strings"], 40, 17, 16, 0,
                       len(strings), len(tree)) + body


def decode(blob: bytes) -> tuple[list[tuple], list[tuple[int, int]]]:
    """What a blob says, its NOPs left out. One that is not whole is a ValueError: one root
    at the start of the structure block, all of it closed, the end token its last word."""
    magic, total, tree, strings, table, version, _, _, nstrings, size = struct.unpack(">10I", blob[:40])
    if magic != MAGIC or version != 17 or total > len(blob) or max(tree + size, strings + nstrings) > total:
        raise ValueError("not a version 17 blob")
    names = blob[strings:strings + nstrings]
    reserve, tokens, at, depth = [], [], tree, 0
    while (entry := struct.unpack(">2Q", blob[table:table + 16])) != (0, 0):
        reserve.append(entry)
        table += 16
    kinds = {number: kind for kind, number in WORDS.items()}
    while at < tree + size:
        kind = kinds.get(struct.unpack(">I", blob[at:at + 4])[0])
        at += 4
        if kind == "node":
            if depth == 0 and at != tree + 4:
                raise ValueError("a root that does not start the structure block")
            end = blob.index(b"\0", at)
            tokens.append((kind, blob[at:end].decode()))
            at = tree + (end + 1 - tree + 3) // 4 * 4
            depth += 1
        elif kind == "prop":
            length, name = struct.unpack(">2I", blob[at:at + 8])
            tokens.append((kind, names[name:names.index(b"\0", name)].decode(), blob[at + 8:at + 8 + length]))
            at += 8 + (length + 3) // 4 * 4
        elif kind == "end":
            tokens.append((kind,))
            depth -= 1
        elif kind == "stop":
            tokens.append((kind,))
            break
        elif kind != "nop":
            raise ValueError(f"an unknown token at {at - 4}")
    if at != tree + size or depth != 0 or tokens[-2:] != [("end",), ("stop",)]:
        raise ValueError("the structure block is not one whole tree")
    return tokens, reserve


def same_tree(one: bytes, other: bytes) -> bool:
    """Both are read here, `other` being sound, and finds one tree."""
    try:
        return decode(one) == decode(other)
    except (ValueError, IndexError, struct.error):
        return False


def dtc_agrees(blobs: list[pathlib.Path]) -> bool:
    """dtc reads each blob, and what it writes is for us the same tree."""
    odd = []
    for blob in blobs:
        # Not with this check: it ends dtc where a cell has two words.
        run = subprocess.run(["dtc", "-q", "-f", "-W", "no-interrupts_property",
                              "-I", "dtb", "-O", "dtb", str(blob)], capture_output=True)
        if run.returncode != 0 or not same_tree(run.stdout, blob.read_bytes()):
            odd.append(blob.name)
    if odd:
        print(f"FAIL: dtc and tools/fdt.py read these differently: {odd}")
    return not odd
