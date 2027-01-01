#!/usr/bin/env python3
"""nomount.py SIZE [SECONDS [BEHIND]]: while this runs, the Mac mounts no part of an external disk of SIZE bytes. It says READY when it stands, and a line for each mount that it refused.

The Mac asks each program that has put itself down for it before it mounts a disk (DiskArbitration, DARegisterDiskMountApprovalCallback), and does not when one says no. That is before it looks a file system over,
so nothing is written to the disk. The disk can still be read and ejected. No rights are wanted for it.
It ends when its input is closed and no disk of SIZE was there for BEHIND seconds on end, ten minutes if that is not said. So whoever started it may be gone, for any reason, and a card that is still in the reader, or comes back into it, is not mounted.
After SECONDS it ends in any case. Both are counted while the Mac is awake."""
import ctypes as C, os, plistlib, select, subprocess, sys, time

CF = C.CDLL("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation")
DA = C.CDLL("/System/Library/Frameworks/DiskArbitration.framework/DiskArbitration")
P = C.c_void_p
ASKED = C.CFUNCTYPE(P, P, P)
for lib, name, back, takes in (
        (CF, "CFRunLoopGetCurrent", P, []), (CF, "CFRunLoopRunInMode", C.c_int32, [P, C.c_double, C.c_bool]), (CF, "CFRelease", None, [P]), (CF, "CFDictionaryGetValue", P, [P, P]),
        (CF, "CFNumberGetValue", C.c_bool, [P, C.c_long, P]), (CF, "CFBooleanGetValue", C.c_bool, [P]), (CF, "CFStringCreateWithCString", P, [P, C.c_char_p, C.c_uint32]),
        (DA, "DASessionCreate", P, [P]), (DA, "DASessionScheduleWithRunLoop", None, [P, P, P]), (DA, "DARegisterDiskMountApprovalCallback", None, [P, P, ASKED, P]),
        (DA, "DADiskCopyWholeDisk", P, [P]), (DA, "DADiskCopyDescription", P, [P]), (DA, "DADiskGetBSDName", C.c_char_p, [P]), (DA, "DADissenterCreate", P, [P, C.c_int32, P])):
    f = getattr(lib, name); f.restype, f.argtypes = back, takes
SIZE_KEY, INTERNAL_KEY, MODE = (P.in_dll(lib, name) for lib, name in ((DA, "kDADiskDescriptionMediaSizeKey"), (DA, "kDADiskDescriptionDeviceInternalKey"), (CF, "kCFRunLoopDefaultMode")))
NOT_PERMITTED = C.c_int32(0xF8DA0008).value
WHY = CF.CFStringCreateWithCString(None, b"a card that has to stay as it is", 0x08000100)


def ours(disk, size):
    """Of this size, or one that says nothing of itself: then rather too few are mounted than ours."""
    whole = DA.DADiskCopyWholeDisk(disk)
    said = DA.DADiskCopyDescription(whole) if whole else None
    try:
        if not said: return True
        internal, n, got = CF.CFDictionaryGetValue(said, INTERNAL_KEY), C.c_int64(), CF.CFDictionaryGetValue(said, SIZE_KEY)
        if internal and CF.CFBooleanGetValue(internal): return False
        return not got or not CF.CFNumberGetValue(got, 4, C.byref(n)) or n.value == size          # kCFNumberSInt64Type
    finally:
        for it in (said, whole):
            if it: CF.CFRelease(it)


def there(size):
    """Whether such a disk is there. Where nobody can tell, it is."""
    try:
        raw = subprocess.run(["/usr/sbin/ioreg", "-a", "-r", "-c", "IOMedia", "-d", "1", "-w0"], stdin=subprocess.DEVNULL, capture_output=True, check=True, timeout=10).stdout
        have = [m for m in plistlib.loads(raw) if m["Whole"]]
        return any(m["Size"] == size for m in have) or all(m["Removable"] for m in have)         # an answer without this Mac's own disk is none
    except Exception: return True


def say(what):
    try: os.write(1, (what + "\n").encode())
    except OSError: pass          # nobody listens any more, and that is no reason to let it be mounted


def main(a):
    if len(a) not in (1, 2, 3) or not all(x.isdigit() for x in a): sys.exit(__doc__)
    size, until, behind = int(a[0]), time.monotonic() + int(a[1] if a[1:] else 3600), int(a[2] if a[2:] else 600)
    left = since = None           # whether nobody holds its input, and since when no such disk was seen behind that

    def asked(disk, _):
        try: mine = ours(disk, size)
        except BaseException as e: say(f"it could not be looked at, so it is not mounted: {e}"); mine = True
        if not mine: return None
        say(f"REFUSED {(DA.DADiskGetBSDName(disk) or b'?').decode()} at {time.strftime('%H:%M:%SZ', time.gmtime())}")
        return DA.DADissenterCreate(None, NOT_PERMITTED, WHY)

    session, keep = DA.DASessionCreate(None), ASKED(asked)
    if not session: sys.exit("NO: the Mac gives no session")
    DA.DARegisterDiskMountApprovalCallback(session, None, keep, None)
    DA.DASessionScheduleWithRunLoop(session, CF.CFRunLoopGetCurrent(), MODE)
    CF.CFRunLoopRunInMode(MODE, 1.0, False)
    say("READY")
    while time.monotonic() < until:
        if CF.CFRunLoopRunInMode(MODE, 2.0 if left else 0.5, False) == 1: sys.exit("NO: nothing is waited for")       # kCFRunLoopRunFinished
        left = left or bool(select.select([0], [], [], 0)[0]) and not os.read(0, 64)
        if not left: continue
        if there(size): since = None
        elif since is None: since = time.monotonic()
        elif time.monotonic() - since >= behind: break
    say("OVER")


if __name__ == "__main__":
    main(sys.argv[1:])
