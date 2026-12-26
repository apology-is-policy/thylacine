#!/usr/bin/env python3
"""Compile the kernel C, libt C and Rust account mirrors against one byte record."""
from pathlib import Path
import os
import re
import shlex
import struct
import subprocess
import tempfile

root = Path(__file__).resolve().parent.parent
cc = shlex.split(os.environ.get('CC', '/opt/homebrew/opt/llvm/bin/clang --target=aarch64-none-elf'))
objcopy = os.environ.get('OBJCOPY', '/opt/homebrew/opt/llvm/bin/llvm-objcopy')

# The oracle is independent of every declaration: packed here by hand, field by field.
hdr = struct.pack('<IIIIQ', 1, 168, 0x0a, 0x0b, 0x0102030405060708)
classes = b''.join(struct.pack('<QQQ', 0x10 + i, 0x20 + i, 0x30 + i) for i in range(4))
query = hdr + struct.pack('<QIIQQQQ', 0x1112131415161718, 2, 3, 0x2122232425262728,
                          0x3132333435363738, 0x4142434445464748, 0x5152535455565758) + classes
outcome = struct.pack('<QIIQQQ', 0x6162636465666768, 1, 9, 0x7172737475767778,
                      0x8182838485868788, 0x9192939495969798)
child = struct.pack('<IIIIQ', 1, 32, 0x0c, 0x0d, 0x1112131415161718) + struct.pack('<Q', 0xa1a2a3a4a5a6a7a8)
limits = struct.pack('<IIIIQ', 1, 56, 0x0e, 0x0f, 0x2122232425262728) + struct.pack('<QQQQ', 0xb1, 0xb2, 0xb3, 0xb4)
none = struct.pack('<Q', 0xffffffffffffffff)
# Version 2 of the query: version 1's layout with values of its own, then the fid triple.
hdr2 = struct.pack('<IIIIQ', 2, 192, 0x1a, 0x1b, 0xc1c2c3c4c5c6c7c8)
classes2 = b''.join(struct.pack('<QQQ', 0x40 + i, 0x50 + i, 0x60 + i) for i in range(4))
fids = struct.pack('<QQQ', 0x70, 0x71, 0x72)
query2 = hdr2 + struct.pack('<QIIQQQQ', 0xd1d2d3d4d5d6d7d8, 1, 2, 0xe1e2e3e4e5e6e7e8,
                            0xf1f2f3f4f5f6f7f8, 0x0a0b0c0d0e0f0a0b, 0x1a1b1c1d1e1f1a1b) + classes2 + fids
voucher = struct.pack('<IIIIQ', 1, 48, 0x2a, 0x2b, 0x3132333435363738) + struct.pack('<iIQQ', -5, 0x2c, 0x4142434445464748, 0x5152535455565758)
fund = struct.pack('<IIIIQ', 1, 96, 0x3a, 0x3b, 0x6162636465666768) + struct.pack('<iIIIQQ', -6, 0x3c, 0x3d, 0x3e, 0x7172737475767778,
                   0x8182838485868788) + struct.pack('<QIIQQQ', 0x91, 0x92, 0x93, 0x94, 0x95, 0x96)
assert len(voucher) == 48 and len(fund) == 96
assert len(query) == 168 and len(outcome) == 40 and len(child) == 32 and len(limits) == 56
assert len(query2) == 192
# Version 3: version 2's layout, then the room of each class. A watch's record is the header.
query3 = struct.pack('<IIIIQ', 3, 224, 0x4a, 0x4b, 0x0203040506070809) + query2[24:] + struct.pack('<QQQQ', 0xc1, 0xc2, 0xc3, 0xc4)
watch = struct.pack('<IIIIQ', 1, 24, 0x5a, 0x5b, 0x0304050607080900)
assert len(query3) == 224 and len(watch) == 24
# Thirty ints after the number keep the records eight-aligned with every byte defined.
constants = struct.pack('<Q30i', 140, 1, -1, 1, 2, 3, 4, 5, 6, 0, 1, 2, 3, 4, 0, 1, 2, 1, 2, 3, 4, 5, 6, 7, 8, 9, 2, 1, 2, 7, 3)
EXPECTED = constants + query + outcome + child + limits + none + query2 + voucher + fund + query3 + watch


def values(p):
    """The C spelling of the fixture. Designated, so a swap of two fields shows."""
    return f'''{{ {p}SYS_ACCOUNT, {{ (int){p}ACCOUNT_VERSION, {p}ACCOUNT_SELF,
  {p}ACCOUNT_QUERY, {p}ACCOUNT_CHILD, {p}ACCOUNT_SET_LIMITS, {p}VOUCHER_CREATE, {p}VOUCHER_CLOSE, {p}ALLOCATE_FUNDED,
  {p}CLASS_ALLOC, {p}CLASS_RETAIN, {p}CLASS_META, {p}CLASS_DEVICE, {p}ACCOUNT_CLASSES,
  {p}ACCOUNT_NORMAL, {p}ACCOUNT_WARNING, {p}ACCOUNT_CRITICAL,
  {p}REASON_ACCOUNT_LIMIT, {p}REASON_RETENTION_LIMIT, {p}REASON_PHYSICAL_PRESSURE,
  {p}REASON_CONTIGUOUS_UNAVAILABLE, {p}REASON_DEVICE_BUDGET, {p}REASON_METADATA_LIMIT,
  {p}REASON_UNSUPPORTED_LAYOUT, {p}REASON_PERMISSION_DENIED, {p}REASON_STALE_GRANT,
  (int){p}ACCOUNT_QUERY_VERSION2, {p}FUND_WEAVE, {p}FUND_GPU_BO, {p}ACCOUNT_WATCH, (int){p}ACCOUNT_QUERY_VERSION3 }},
 {{ .h = {{ .version = 1, .size = 168, .flags = 0x0a, .pad = 0x0b, .incarnation = 0x0102030405060708ull }},
   .generation = 0x1112131415161718ull, .level = 2, .limiting = 3, .headroom = 0x2122232425262728ull,
   .reclaim_target = 0x3132333435363738ull, .retained_after_exit = 0x4142434445464748ull,
   .awaiting_device = 0x5152535455565758ull,
   .c = {{ {{.used = 0x10, .reserved = 0x20, .limit = 0x30}}, {{.used = 0x11, .reserved = 0x21, .limit = 0x31}},
          {{.used = 0x12, .reserved = 0x22, .limit = 0x32}}, {{.used = 0x13, .reserved = 0x23, .limit = 0x33}} }} }},
 {{ .request_id = 0x6162636465666768ull, .cls = 1, .reason = 9, .requested = 0x7172737475767778ull,
   .available = 0x8182838485868788ull, .limiting_account = 0x9192939495969798ull }},
 {{ .h = {{ .version = 1, .size = 32, .flags = 0x0c, .pad = 0x0d, .incarnation = 0x1112131415161718ull }},
   .created = 0xa1a2a3a4a5a6a7a8ull }},
 {{ .h = {{ .version = 1, .size = 56, .flags = 0x0e, .pad = 0x0f, .incarnation = 0x2122232425262728ull }},
   .limit = {{ 0xb1, 0xb2, 0xb3, 0xb4 }} }},
 {p}ACCOUNT_LIMIT_NONE,
 {{ .q = {{ .h = {{ .version = 2, .size = 192, .flags = 0x1a, .pad = 0x1b, .incarnation = 0xc1c2c3c4c5c6c7c8ull }},
          .generation = 0xd1d2d3d4d5d6d7d8ull, .level = 1, .limiting = 2, .headroom = 0xe1e2e3e4e5e6e7e8ull,
          .reclaim_target = 0xf1f2f3f4f5f6f7f8ull, .retained_after_exit = 0x0a0b0c0d0e0f0a0bull,
          .awaiting_device = 0x1a1b1c1d1e1f1a1bull,
          .c = {{ {{.used = 0x40, .reserved = 0x50, .limit = 0x60}}, {{.used = 0x41, .reserved = 0x51, .limit = 0x61}},
                 {{.used = 0x42, .reserved = 0x52, .limit = 0x62}}, {{.used = 0x43, .reserved = 0x53, .limit = 0x63}} }} }},
   .fids = {{ .used = 0x70, .reserved = 0x71, .limit = 0x72 }} }},
 {{ .h = {{ .version = 1, .size = 48, .flags = 0x2a, .pad = 0x2b, .incarnation = 0x3132333435363738ull }},
   .conn = -5, .cls = 0x2c, .bytes = 0x4142434445464748ull, .id = 0x5152535455565758ull }},
 {{ .h = {{ .version = 1, .size = 96, .flags = 0x3a, .pad = 0x3b, .incarnation = 0x6162636465666768ull }},
   .conn = -6, .kind = 0x3c, .rights = 0x3d, .pad = 0x3e, .id = 0x7172737475767778ull, .size = 0x8182838485868788ull,
   .out = {{ .request_id = 0x91, .cls = 0x92, .reason = 0x93, .requested = 0x94, .available = 0x95, .limiting_account = 0x96 }} }},
 {{ .q = {{ .q = {{ .h = {{ .version = 3, .size = 224, .flags = 0x4a, .pad = 0x4b, .incarnation = 0x0203040506070809ull }},
          .generation = 0xd1d2d3d4d5d6d7d8ull, .level = 1, .limiting = 2, .headroom = 0xe1e2e3e4e5e6e7e8ull,
          .reclaim_target = 0xf1f2f3f4f5f6f7f8ull, .retained_after_exit = 0x0a0b0c0d0e0f0a0bull,
          .awaiting_device = 0x1a1b1c1d1e1f1a1bull,
          .c = {{ {{.used = 0x40, .reserved = 0x50, .limit = 0x60}}, {{.used = 0x41, .reserved = 0x51, .limit = 0x61}},
                 {{.used = 0x42, .reserved = 0x52, .limit = 0x62}}, {{.used = 0x43, .reserved = 0x53, .limit = 0x63}} }} }},
          .fids = {{ .used = 0x70, .reserved = 0x71, .limit = 0x72 }} }}, .room = {{ 0xc1, 0xc2, 0xc3, 0xc4 }} }},
 {{ .h = {{ .version = 1, .size = 24, .flags = 0x5a, .pad = 0x5b, .incarnation = 0x0304050607080900ull }} }} }}'''


with tempfile.TemporaryDirectory(prefix='account-abi-') as tmp:
    tmp = Path(tmp)
    for name, include, headers, sprefix, p in [
        ('kernel', 'kernel/include', '#include <thylacine/syscall.h>\n#include <thylacine/account.h>', '', ''),
        ('libt', 'usr/lib/libt/include', '#include <thyla/syscall.h>\n#include <thyla/account.h>', 't_', 'T_'),
    ]:
        (tmp / 'fixture.c').write_text(f'''{headers}
struct fixture {{ unsigned long long sysno; int constants[30];
  struct {sprefix}account_query query; struct {sprefix}account_outcome outcome;
  struct {sprefix}account_child_rec child; struct {sprefix}account_limits_rec limits;
  unsigned long long none; struct {sprefix}account_query2 query2;
  struct {sprefix}account_voucher_rec voucher; struct {sprefix}account_fund_rec fund;
  struct {sprefix}account_query3 query3; struct {sprefix}account_watch_rec watch; }};
__attribute__((used, section(".account_abi"))) const struct fixture fixture = {values(p)};
''')
        subprocess.run(cc + ['-std=c11', '-ffreestanding', '-Werror', '-I', str(root / include), '-I',
                             str(root / 'arch/arm64'), '-c', str(tmp / 'fixture.c'), '-o', str(tmp / 'fixture.o')],
                       check=True)
        subprocess.run([objcopy, '--dump-section', f'.account_abi={tmp}/bytes', str(tmp / 'fixture.o')], check=True)
        got = (tmp / 'bytes').read_bytes()
        assert got == EXPECTED, f'{name}: {got.hex()} != {EXPECTED.hex()}'
        print(f'{name}: number, constants and record bytes PASS', flush=True)

    lib = (root / 'usr/lib/libthyla-rs/src/lib.rs').read_text()
    sysno = re.search(r'pub const T_SYS_ACCOUNT: [^;]+;', lib)[0]
    (tmp / 'fixture.rs').write_text(f'''{sysno}
#[path = "{root}/usr/lib/libthyla-rs/src/account.rs"]
mod account;
use account::*;
fn main() {{
 use std::io::Write;
 let mut o = std::io::stdout();
 o.write_all(&T_SYS_ACCOUNT.to_le_bytes()).unwrap();
 let constants: [i32; 30] = [ACCOUNT_VERSION as i32, ACCOUNT_SELF,
  ACCOUNT_QUERY as i32, ACCOUNT_CHILD as i32, ACCOUNT_SET_LIMITS as i32, VOUCHER_CREATE as i32, VOUCHER_CLOSE as i32, ALLOCATE_FUNDED as i32,
  CLASS_ALLOC as i32, CLASS_RETAIN as i32, CLASS_META as i32, CLASS_DEVICE as i32, ACCOUNT_CLASSES as i32,
  ACCOUNT_NORMAL as i32, ACCOUNT_WARNING as i32, ACCOUNT_CRITICAL as i32,
  REASON_ACCOUNT_LIMIT as i32, REASON_RETENTION_LIMIT as i32, REASON_PHYSICAL_PRESSURE as i32,
  REASON_CONTIGUOUS_UNAVAILABLE as i32, REASON_DEVICE_BUDGET as i32, REASON_METADATA_LIMIT as i32,
  REASON_UNSUPPORTED_LAYOUT as i32, REASON_PERMISSION_DENIED as i32, REASON_STALE_GRANT as i32,
  ACCOUNT_QUERY_VERSION2 as i32, FUND_WEAVE as i32, FUND_GPU_BO as i32, ACCOUNT_WATCH as i32, ACCOUNT_QUERY_VERSION3 as i32];
 for c in constants {{ o.write_all(&c.to_le_bytes()).unwrap(); }}
 let c = |i: u64| AccountClass {{ used: 0x10 + i, reserved: 0x20 + i, limit: 0x30 + i }};
 let q = AccountQuery {{
  h: AccountRecHdr {{ version: 1, size: 168, flags: 0x0a, pad: 0x0b, incarnation: 0x0102030405060708 }},
  generation: 0x1112131415161718, level: 2, limiting: 3, headroom: 0x2122232425262728,
  reclaim_target: 0x3132333435363738, retained_after_exit: 0x4142434445464748, awaiting_device: 0x5152535455565758,
  c: [c(0), c(1), c(2), c(3)] }};
 let r = AccountOutcome {{ request_id: 0x6162636465666768, cls: 1, reason: 9, requested: 0x7172737475767778,
  available: 0x8182838485868788, limiting_account: 0x9192939495969798 }};
 o.write_all(unsafe {{ core::slice::from_raw_parts((&q as *const AccountQuery).cast::<u8>(), 168) }}).unwrap();
 o.write_all(unsafe {{ core::slice::from_raw_parts((&r as *const AccountOutcome).cast::<u8>(), 40) }}).unwrap();
 let k = AccountChildRec {{ h: AccountRecHdr {{ version: 1, size: 32, flags: 0x0c, pad: 0x0d, incarnation: 0x1112131415161718 }},
  created: 0xa1a2a3a4a5a6a7a8 }};
 let l = AccountLimitsRec {{ h: AccountRecHdr {{ version: 1, size: 56, flags: 0x0e, pad: 0x0f, incarnation: 0x2122232425262728 }},
  limit: [0xb1, 0xb2, 0xb3, 0xb4] }};
 o.write_all(unsafe {{ core::slice::from_raw_parts((&k as *const AccountChildRec).cast::<u8>(), 32) }}).unwrap();
 o.write_all(unsafe {{ core::slice::from_raw_parts((&l as *const AccountLimitsRec).cast::<u8>(), 56) }}).unwrap();
 o.write_all(&ACCOUNT_LIMIT_NONE.to_le_bytes()).unwrap();
 let c2 = |i: u64| AccountClass {{ used: 0x40 + i, reserved: 0x50 + i, limit: 0x60 + i }};
 let q2 = AccountQuery2 {{
  q: AccountQuery {{
   h: AccountRecHdr {{ version: 2, size: 192, flags: 0x1a, pad: 0x1b, incarnation: 0xc1c2c3c4c5c6c7c8 }},
   generation: 0xd1d2d3d4d5d6d7d8, level: 1, limiting: 2, headroom: 0xe1e2e3e4e5e6e7e8,
   reclaim_target: 0xf1f2f3f4f5f6f7f8, retained_after_exit: 0x0a0b0c0d0e0f0a0b, awaiting_device: 0x1a1b1c1d1e1f1a1b,
   c: [c2(0), c2(1), c2(2), c2(3)] }},
  fids: AccountClass {{ used: 0x70, reserved: 0x71, limit: 0x72 }} }};
 o.write_all(unsafe {{ core::slice::from_raw_parts((&q2 as *const AccountQuery2).cast::<u8>(), 192) }}).unwrap();
 let v = AccountVoucherRec {{ h: AccountRecHdr {{ version: 1, size: 48, flags: 0x2a, pad: 0x2b, incarnation: 0x3132333435363738 }},
  conn: -5, cls: 0x2c, bytes: 0x4142434445464748, id: 0x5152535455565758 }};
 let f = AccountFundRec {{ h: AccountRecHdr {{ version: 1, size: 96, flags: 0x3a, pad: 0x3b, incarnation: 0x6162636465666768 }},
  conn: -6, kind: 0x3c, rights: 0x3d, pad: 0x3e, id: 0x7172737475767778, size: 0x8182838485868788,
  out: AccountOutcome {{ request_id: 0x91, cls: 0x92, reason: 0x93, requested: 0x94, available: 0x95, limiting_account: 0x96 }} }};
 o.write_all(unsafe {{ core::slice::from_raw_parts((&v as *const AccountVoucherRec).cast::<u8>(), 48) }}).unwrap();
 o.write_all(unsafe {{ core::slice::from_raw_parts((&f as *const AccountFundRec).cast::<u8>(), 96) }}).unwrap();
 let q3 = AccountQuery3 {{
  q: AccountQuery2 {{ q: AccountQuery {{
    h: AccountRecHdr {{ version: 3, size: 224, flags: 0x4a, pad: 0x4b, incarnation: 0x0203040506070809 }}, ..q2.q }}, ..q2 }},
  room: [0xc1, 0xc2, 0xc3, 0xc4] }};
 let w = AccountWatchRec {{ h: AccountRecHdr {{ version: 1, size: 24, flags: 0x5a, pad: 0x5b, incarnation: 0x0304050607080900 }} }};
 o.write_all(unsafe {{ core::slice::from_raw_parts((&q3 as *const AccountQuery3).cast::<u8>(), 224) }}).unwrap();
 o.write_all(unsafe {{ core::slice::from_raw_parts((&w as *const AccountWatchRec).cast::<u8>(), 24) }}).unwrap();
}}
''')
    subprocess.run(['rustc', '--edition=2021', '-A', 'dead_code', str(tmp / 'fixture.rs'), '-o', str(tmp / 'fixture')],
                   check=True)
    got = subprocess.check_output([str(tmp / 'fixture')])
    assert got == EXPECTED, f'Rust: {got.hex()} != {EXPECTED.hex()}'
    print('Rust: number, constants and record bytes PASS', flush=True)
