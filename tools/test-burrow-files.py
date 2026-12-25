#!/usr/bin/env python3
"""Mapped files and the 9P sessions they are of (kernel/image.c, burrow.c, vma.c, pagemap.c, addrspace.c,
compiled whole): random maps, cuts, forks, pins, exits and ends of sessions, and more of them at every gap
of an unmap. tools/host-tests/burrow-files.c says what is asked. --mutants plants each fault below in one of
the files, and the run must then stop with that fault's own words.
"""
from pathlib import Path
import argparse,importlib.util
ROOT=Path(__file__).resolve().parent.parent
spec=importlib.util.spec_from_file_location('burrow_host',ROOT/'tools/burrow-host.py');burrow_host=importlib.util.module_from_spec(spec);spec.loader.exec_module(burrow_host)
# (name, file, old, new, how it is run, what must stop it)
MUTANTS=[
 ('image-let-go-of-by-nobody','burrow','    if (let_go) v->handle_count++;\n','    let_go = false;\n','sessions','stays open'),
 ('handle-drop-asks-nobody','burrow','    bool let_go = !should_free && burrow_only_cached_locked(v);\n    int  dc','    bool let_go = false;\n    int  dc','sessions','stays open'),
 ('live-one-freed-as-dead','burrow','        if (burrow_handle_count(v) > 0) burrow_unref(v);\n        else                            burrow_free_counted','        burrow_free_counted','sessions','extinction'),
 ('handle-for-the-cache-kept','burrow','        if (burrow_handle_count(v) > 0) burrow_unref(v);\n        else ','        if (burrow_handle_count(v) > 0) (void)v;\n        else ','sessions','stays open'),
 ('dead-freed-under-the-lock','burrow','    spin_unlock(&as->lock);\n    burrow_free_deferred(dead);\n    piece_gap(as, 0);\n','    burrow_free_deferred(dead);\n    spin_unlock(&as->lock);\n    piece_gap(as, 0);\n','sessions','under a lock'),
 ('cache-forgets-one','image','                victims[nv++]     = b;\n','                if (nv || i % 7) victims[nv++] = b;\n','sessions','stays open|are left'),
]
if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--logs',type=Path,required=True);p.add_argument('--sanitize',action='store_true');p.add_argument('--mutants',action='store_true')
    p.add_argument('--only',default='',help='of the faults, those whose name matches');p.add_argument('--seeds',type=int,help='this many random runs of each kind, for a longer look')
    burrow_host.main(p.parse_args(),'burrow-files',['burrow','vma','pagemap','addrspace','image'],{'sessions':['2500']},12,MUTANTS)
