#!/usr/bin/env python3
"""Run the Venus driver's functions that make memory anew after a stall over a recorded host, and look at the order."""
if not __debug__:raise SystemExit(__file__+': run without -O or PYTHONOPTIMIZE: its verdicts are asserts')
import argparse
import re
import subprocess
from pathlib import Path

CUT = {
    'vn_device_memory.c': ['vn_device_memory_free_simple', 'vn_device_memory_free_exported', 'vn_device_memory_export_spent', 'vn_device_memory_bo_init',
                           'vn_device_memory_alloc_export', 'vn_FreeMemory'],
    'vn_device.c': ['vn_DestroyDevice'],
    'vn_instance.c': ['vn_DestroyInstance'],
    'vn_wsi_thylacine.c': ['vn_thylacine_wsi_finish_create', 'vn_thylacine_wsi_finish_create_blit'],
}
SPENT = '   if (result == VN_THYLACINE_MEMORY_SPENT)\n      return vn_device_memory_export_spent(dev, mem);\n'
MUTANTS = {
    'free-at-once': [('vn_device_memory_alloc_export', 'vn_device_memory_free_exported(dev, mem);\n      mem->', 'vn_device_memory_free_simple(dev, mem);\n      mem->')],
    'no-signal': [('vn_device_memory_bo_init', SPENT, '')],
    'same-object': [('vn_device_memory_alloc_export', 'vn_get_next_obj_id()', 'mem->base.id')],
    'no-bound': [('vn_device_memory_alloc_export', '>= VN_THYLACINE_MEMORY_SPENT_BOUND_NS', '< 0')],
    'bound-from-the-refusal': [('vn_device_memory_alloc_export', '   while (result == VN_', '   *(int64_t *)&since = os_time_get_nano();\n   while (result == VN_')],
    'lost-and-freed': [('vn_device_memory_free_simple', 'if (mem->bo_roundtrip_lost)', 'if (0)')],
    'lost-untold': [('vn_device_memory_export_spent', 'p_atomic_set(&dev->instance->bo_roundtrip_lost, true);', '')],
    'device-destroyed': [('vn_DestroyDevice', 'if (!p_atomic_read(&dev->instance->bo_roundtrip_lost))', 'if (1)')],
    'instance-destroyed': [('vn_DestroyInstance', 'if (!p_atomic_read(&instance->bo_roundtrip_lost))', 'if (1)')],
    'device-kept': [('vn_DestroyDevice', 'if (!p_atomic_read(&dev->instance->bo_roundtrip_lost))', 'if (0)')],
    'instance-kept': [('vn_DestroyInstance', 'if (!p_atomic_read(&instance->bo_roundtrip_lost))', 'if (0)')],
    'old-signal-kept': [('vn_device_memory_export_spent', 'mem->bo_roundtrip_seqno_valid = true', 'mem->bo_roundtrip_seqno_valid = false')],
    'image-forgets': [('vn_thylacine_wsi_finish_create', SPENT, '')],
    'blit-image-forgets': [('vn_thylacine_wsi_finish_create_blit', SPENT, '')],
    'free-without-a-wait': [('vn_device_memory_free_exported', 'if (mem->bo_roundtrip_seqno_valid)', 'if (0)')],
}
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('mesa', type=Path, help='Mesa with the patches beside this applied')
p.add_argument('output', type=Path, help='a new directory')
p.add_argument('--cc', default='/opt/homebrew/opt/llvm/bin/clang')
p.add_argument('--mutant', choices=sorted(MUTANTS), help='take this one out, and want the harness to see it')
a = p.parse_args()
a.output.mkdir(parents=True, exist_ok=False)
parts, done = [], 0
for file, names in CUT.items():
    src = (a.mesa/'src/virtio/vulkan'/file).read_text()
    for name in names:
        # A definition: its type on the lines before, the name at the margin or behind the type, and the brace at the margin.
        m = re.findall(r'(?ms)^(?:static (?:inline )?)?(?:void|VkResult|VKAPI_ATTR void VKAPI_CALL)\n'+name+r'\([^;{]*\)\n\{\n.*?^\}\n', src)
        assert len(m) == 1, (name, len(m))
        s = m[0]
        for where, old, new in MUTANTS.get(a.mutant, []):
            if where == name:
                assert s.count(old) == 1, (a.mutant, s.count(old), old)
                s, done = s.replace(old, new), done + 1
        parts.append(s)
assert done == len(MUTANTS.get(a.mutant, [])), a.mutant
(a.output/'spent.inc').write_text('\n'.join(parts))
exe = a.output/'memory-spent'
subprocess.run([a.cc, '-std=gnu11', '-Wall', '-Wextra', '-Wno-cast-qual', '-g', '-fsanitize=address,undefined', '-I', str(a.output),
                str(Path(__file__).resolve().with_suffix('.c')), '-o', str(exe)], check=True)
run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
print(run.stdout + run.stderr[-600:], end='')
if a.mutant:
    seen = run.returncode == 1 and run.stdout.startswith('FAIL ')
    print(f'{a.mutant}: '+('seen' if seen else 'NOT SEEN'))
    raise SystemExit(not seen)
assert run.returncode == 0 and run.stdout == 'ALL OK\n', run.returncode
