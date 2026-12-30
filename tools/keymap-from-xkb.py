#!/usr/bin/env python3
"""Make the keyboard layouts of usr/lib/keymap out of xkeyboard-config's symbol files.

    tools/keymap-from-xkb.py <dir of symbol files> <keysymdef.h> <out dir>

The symbol files are symbols/<name> of xkeyboard-config, saved as <name> or <name>.txt, and
keysymdef.h is X11's. The build does not run this: its results are in the tree, and
usr/lictor's tests read each of them. The form of a layout file is in usr/lictor/src/layout.rs.
"""
import pathlib
import re
import sys
import unicodedata

# file: (xkb file, variant, None for its default; the short name; the title)
SET = {
    "us": ("us", "basic", "US", "US"),
    "us-intl": ("us", "intl", "USI", "US, International"),
    "gb": ("gb", None, "GB", "British"),
    "de": ("de", None, "DE", "German"),
    "at": ("at", None, "AT", "Austrian"),
    "ch": ("ch", None, "CH", "Swiss, German"),
    "ch-fr": ("ch", "fr", "CHF", "Swiss, French"),
    "fr": ("fr", None, "FR", "French"),
    "be": ("be", None, "BE", "Belgian"),
    "nl": ("nl", None, "NL", "Dutch"),
    "es": ("es", None, "ES", "Spanish"),
    "pt": ("pt", None, "PT", "Portuguese"),
    "br": ("br", None, "BR", "Brazilian"),
    "it": ("it", None, "IT", "Italian"),
    "cz": ("cz", None, "CZ", "Czech"),
    "sk": ("sk", None, "SK", "Slovak"),
    "pl": ("pl", None, "PL", "Polish"),
    "hu": ("hu", None, "HU", "Hungarian"),
    "ro": ("ro", None, "RO", "Romanian"),
    "hr": ("hr", None, "HR", "Croatian"),
    "si": ("si", None, "SI", "Slovenian"),
    "dk": ("dk", None, "DK", "Danish"),
    "no": ("no", None, "NO", "Norwegian"),
    "se": ("se", None, "SE", "Swedish"),
    "fi": ("fi", None, "FI", "Finnish"),
    "is": ("is", None, "IS", "Icelandic"),
    "ee": ("ee", None, "EE", "Estonian"),
    "lv": ("lv", None, "LV", "Latvian"),
    "lt": ("lt", None, "LT", "Lithuanian"),
    "tr": ("tr", None, "TR", "Turkish"),
}

CODES = {"TLDE": 41, "BKSL": 43, "AC12": 43, "LSGT": 86, "SPCE": 57, "AB11": 89, "AE13": 124}
CODES.update({f"AE{i:02}": 1 + i for i in range(1, 13)})
CODES.update({f"AD{i:02}": 15 + i for i in range(1, 13)})
CODES.update({f"AC{i:02}": 29 + i for i in range(1, 12)})
CODES.update({f"AB{i:02}": 43 + i for i in range(1, 11)})

# The key beside an ISO keyboard's left Shift, where a layout says nothing of it: symbols/pc.
PC_LSGT = ["less", "greater", "bar", "brokenbar"]

# An accent that waits: the sign it is by itself, and Unicode's combining one.
DEAD = {
    "grave": ("`", 0x300), "acute": ("\u00b4", 0x301), "circumflex": ("^", 0x302), "tilde": ("~", 0x303),
    "macron": ("\u00af", 0x304), "breve": ("\u02d8", 0x306), "abovedot": ("\u02d9", 0x307),
    "diaeresis": ("\u00a8", 0x308), "abovering": ("\u00b0", 0x30A), "doubleacute": ("\u02dd", 0x30B),
    "caron": ("\u02c7", 0x30C), "cedilla": ("\u00b8", 0x327), "ogonek": ("\u02db", 0x328),
}
LETTERS = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"

# What an accent is with the space bar where it waits on the key of a US keyboard's quotes: the quote
# that is printed there, as X11's Compose has it.
BLANK = {"us-intl": {"\u00b4": "'", "\u00a8": '"'}}


def die(what):
    sys.exit(f"keymap-from-xkb: {what}")


class Xkb:
    def __init__(self, where, keysyms):
        self.where = where
        self.sections = {}
        self.names = {}
        for line in keysyms.read_text(encoding="utf-8").splitlines():
            m = re.match(r"#define XK_(\w+)\s+0x([0-9a-fA-F]+)\s*(?:/\*[ (<]*U\+([0-9A-Fa-f]{4,6}))?", line)
            if not m:
                continue
            name, value, code = m[1], int(m[2], 16), m[3]
            if code:
                self.names[name] = int(code, 16)
            elif 0x20 <= value <= 0x7E or 0xA0 <= value <= 0xFF:
                self.names[name] = value

    def file(self, name):
        if name not in self.sections:
            path = next((p for p in (self.where / name, self.where / f"{name}.txt") if p.is_file()), None)
            if path is None:
                die(f"no symbol file {name}")
            text = re.sub(r"//[^\n]*|/\*.*?\*/", "", path.read_text(encoding="utf-8"), flags=re.S)
            found = {}
            for m in re.finditer(r'((?:\w+\s+)*)xkb_symbols\s+"([^"]+)"\s*\{', text):
                depth, at = 1, m.end()
                while depth:
                    depth += {"{": 1, "}": -1}.get(text[at], 0)
                    at += 1
                found[m[2]] = text[m.end():at - 1]
                if "default" in m[1].split():
                    found[None] = found[m[2]]
            found.setdefault(None, next(iter(found.values()), ""))
            self.sections[name] = found
        return self.sections[name]

    def keys(self, name, variant):
        """key -> its signs, by level; the pad's decimal key as KPDL."""
        body = self.file(name).get(variant)
        if body is None:
            die(f"no section {variant} in {name}")
        out = {}
        for m in re.finditer(r'(include|augment|override)\s+"([^"]+)"|key\s*(?:\.\w+[^;]*;|<(\w+)>\s*\{(.*?)\}\s*;)', body, re.S):
            if m[2]:
                for part in re.split(r"[+|]", m[2]):
                    p = re.fullmatch(r"(\w+)(?:\(([^)]+)\))?(?::\d)?", part)
                    if not p:
                        die(f"{name}: include {part}")
                    if p[1] == "kpdl":
                        out["KPDL"] = [{"comma": ","}.get(p[2], ".")]
                    elif p[1] not in ("level3", "level5", "shift", "eurosign", "compose", "nbsp", "keypad", "capslock"):
                        for key, signs in self.keys(p[1], p[2]).items():
                            self.over(out, key, signs)
                    elif p[1] == "eurosign":
                        self.over(out, {"e": "AD03", "4": "AE04", "5": "AE05", "2": "AE02"}[p[2]], [None, None, "EuroSign"])
            elif m[3]:
                group = re.search(r"(?:symbols\s*\[\s*[Gg]roup1\s*\]\s*=\s*|^|,)\s*\[([^\]=]*)\]", m[4], re.S)
                if group and (m[3] in CODES or m[3] in ("AE00",)):
                    self.over(out, m[3], [s.strip() for s in group[1].split(",")])
        return out

    @staticmethod
    def over(out, key, signs):
        """A sign that is not said leaves the one that an include gave."""
        old = out.get(key, [])
        new = [s if s and s.lower() not in ("nosymbol", "any") else (old[i] if i < len(old) else None) for i, s in enumerate(signs)]
        out[key] = new + old[len(new):]

    def sign(self, word):
        if word is None or word.lower() in ("voidsymbol", "none"):
            return None
        if word.startswith("dead_"):
            accent = DEAD.get(word[5:])
            return ("dead", word[5:]) if accent else None
        m = re.fullmatch(r"U([0-9A-Fa-f]{4,6})", word) or re.fullmatch(r"0x100([0-9A-Fa-f]{4})", word)
        code = int(m[1], 16) if m else self.names.get(word)
        if code is None and len(word) == 1:
            code = ord(word)
        if code is None:
            die(f"no character for {word}")
        return None if unicodedata.category(chr(code)) == "Cc" else chr(code)


def written(sign):
    if sign is None:
        return "none"
    if isinstance(sign, tuple):
        return "dead:" + DEAD[sign[1]][0]
    plain = unicodedata.category(sign)[0] in "LNPS" and not unicodedata.combining(sign)
    return sign if plain else f"U+{ord(sign):04X}"


def layout(xkb, us, name):
    source, variant, short, title = SET[name]
    keys, dead = {}, set()
    found = {"LSGT": PC_LSGT, **xkb.keys(source, variant)} if name != "us" else xkb.keys(source, variant)
    for key, words in found.items():
        if key == "KPDL":
            if words != ["."]:
                keys[83] = words
            continue
        if key not in CODES:
            continue
        signs = ([xkb.sign(w) for w in words[:4]] + [None] * 4)[:4]
        while signs and signs[-1] is None:
            signs.pop()
        if signs and signs != us.get(CODES[key]) and set(signs) != {" "}:
            keys[CODES[key]] = signs
            dead |= {s[1] for s in signs if isinstance(s, tuple)}
    lines = [f'# The keys as xkeyboard-config\'s symbols/{source} has them; its licence is in COPYING here.',
             "keymap 1", f"name {short}", f"title {title}"]
    lines += [f"key {code} " + " ".join(written(s) for s in signs) for code, signs in sorted(keys.items())]
    for accent in sorted(dead):
        alone, combining = DEAD[accent]
        for letter in LETTERS:
            both = unicodedata.normalize("NFC", letter + chr(combining))
            if len(both) == 1:
                lines.append(f"pair {alone} {letter} {both}")
    lines += [f"pair {alone} U+0020 {quote}" for alone, quote in BLANK.get(name, {}).items()]
    return "\n".join(lines) + "\n"


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    xkb = Xkb(pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]))
    out = pathlib.Path(sys.argv[3])
    us = {}
    for key, words in xkb.keys("us", "basic").items():
        if key in CODES:
            us[CODES[key]] = [xkb.sign(w) for w in words[:2]]
    for name in SET:
        (out / name).write_text(layout(xkb, us if name != "us" else {}, name), encoding="utf-8")


main()
