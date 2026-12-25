#!/usr/bin/env python3
"""Loom's op pool, drain, LINK/DRAIN chain, re-arm and reap, cut from kernel/loom.c, driven by one
driver against a random program and server (tools/host-tests/loom-ops.c). Every op is held to the
order rules and the ring's books are counted after every step. Threads: tools/test-loom-threads.py.
"""
from pathlib import Path
import argparse,importlib.util,json,os,re,shlex,subprocess,sys,tempfile
ROOT=Path(__file__).resolve().parent.parent
def load(name,path):
    spec=importlib.util.spec_from_file_location(name,ROOT/path);m=importlib.util.module_from_spec(spec);spec.loader.exec_module(m);return m
helper=load('progress_fixture','tools/test-9p-client-progress.py')
sanitizer_cc=load('host_sanitizer_cc','tools/host-sanitizer-cc.py')

POST=['chain_order','with_chain','with_ops','loom_cq_ready','loom_post_cqe_locked','loom_post_cqe']
REST=['loom_op_take_locked','loom_op_put_locked','loom_op_adopt','loom_complete_inline','loom_chain_done','loom_sq_release',
 'chain_entry_done','chain_entry_failed','chain_pass','loom_chain_drain_admits','loom_cq_reserved','loom_admitted',
 'loom_reap_terminal','loom_op_send','loom_rearm_pending','loom_reclaim_chain','loom_admit_chain','loom_drain_sq']
TYPES=['enum loom_chain_state {','struct loom_chain_op {','struct chain_prior {']
FAILED_TAIL='if (!e->chain_next && e->link && chain_entry_failed(e)) l->link_failed = true;'
MUTANTS=[
 ('spare-lost','    if (spare) loom_op_put_locked(l, spare);\n','','ops of'),
 ('reap-loses','            loom_op_put_locked(l, op);\n        }\n        room','        }\n        room','ops of'),
 ('pin-twice','            *pp = op->next;\n','            *pp = op->next; if (n && n % 7 == 0) pins[n - 1].fid2 = op->pinned;\n','references left'),
 ('claim-of-another','loom_drop_pin_settling(l, pins[i].buf, pins[i].hold)','loom_drop_pin_settling(l, pins[i].buf, pins[0].hold)','without its own claim'),
 ('stream-gives-back','            if (!op->terminal) {','            if (!op->terminal && !op->rearm) {','stuck'),
 ('says-terminal','        room = l->op_free != NULL;\n','        room = n != 0;\n','with room for it'),
 ('no-reap','            if (loom_reap_terminal(l)) goto again;\n','            if (0) goto again;\n','with room for it'),
 ('link-forgotten',FAILED_TAIL,'','had not ended well'),
 ('link-overwritten',FAILED_TAIL,'if (!e->chain_next) l->link_failed = e->link && chain_entry_failed(e);','had not ended well'),
 ('link-unread','            ce->broken     = l->link_failed;\n','            ce->broken     = false;\n','had not ended well'),
 ('link-kept','            l->link_failed = false;\n','','nothing it is linked to had failed'),
 ('gate-barrier','    if (e->drain) before->barrier = true;\n','','started past the DRAIN'),
 ('chain-exempt','alloc_user_pages(chain_order(n), KP_ZERO, exempt)','alloc_user_pages(chain_order(n), KP_ZERO, true)','past the pool'),
 ('ops-exempt','alloc_user_pages(0, KP_ZERO, exempt)','alloc_user_pages(0, KP_ZERO, true)','past the pool'),
]
# A gate that says DrainAdmits of specs/loom_order.tla directly and that the counts cover today: an op of the
# chain that is not done is in async_inflight or admitting, or waits behind a barrier, or the same walk starts
# or cancels it before it comes to the DRAIN. The code without it must stay clean; a report means the counts no
# longer cover it, and then it belongs above, with a test in the kernel.
COVERED=[('gate-undone','    before->undone = true;\n','')]
RINGS,SEEDS=250,8

def source(edit):
    loom=(ROOT/'kernel/loom.c').read_text()
    types=[re.search(r'^#define LOOM_REAP_BATCH\b.*$',loom,re.M).group(0)]
    for t in TYPES:
        s=loom.index(t);types.append(loom[s:loom.index('};',s)+2])
    s=loom.index('#define LOOM_OPS_PER_PAGE');types.append(loom[s:loom.index('_Static_assert(sizeof(struct loom_op_page)',s)])
    fns=lambda names:'\n\n'.join(helper.function(loom,n) for n in names)
    code=fns(POST)+'\n#define loom_post_cqe checked_post\n'+fns(REST)+'\n#undef loom_post_cqe\n'
    if edit:
        assert code.count(edit[0])==1,(code.count(edit[0]),edit[0]);code=code.replace(*edit)
    template=(ROOT/'tools/host-tests/loom-ops.c').read_text();assert template.count('/* ACTUAL_LOOM */')==1
    return template.replace('/* ACTUAL_LOOM */','\n'.join(types)+'\n'+code)

def main():
    p=argparse.ArgumentParser();p.add_argument('--logs',type=Path,required=True);p.add_argument('--mutants',action='store_true')
    p.add_argument('--rings',type=int,default=RINGS);p.add_argument('--seed',type=int,default=1);a=p.parse_args();a.logs.mkdir(parents=True,exist_ok=True)
    cc,cc_extra=sanitizer_cc.select(a.logs);bad=0
    with tempfile.TemporaryDirectory(prefix='loom-ops-') as tmp:
        for name,old,new,want in [('clean',None,None,None)]+([*MUTANTS,*((*c,None) for c in COVERED)] if a.mutants else []):
            f=Path(tmp)/(name+'.c');f.write_text(source((old,new) if old else None));exe=f.with_suffix('')
            cmd=[cc,'-std=c11','-O1','-Wall','-Wextra',*([] if old else ['-Werror']),'-Wno-unused-function',*sanitizer_cc.SANITIZE,
                 '-I',str(ROOT/'kernel/include'),str(f),'-o',str(exe)]+cc_extra+shlex.split(os.environ.get('CFLAGS',''))
            sanitizer_cc.build(cmd,a.logs/(name+'-build.log'))
            for seed in range(a.seed,a.seed+(SEEDS if old else 1)):
                r=subprocess.run([str(exe),str(seed),str(a.rings)],capture_output=True,text=True,timeout=300)
                (a.logs/(name+'.log')).write_text(r.stdout+r.stderr)
                if r.returncode:break
            if not old:
                sanitizer_cc.check(name,r,None);met=json.loads(r.stdout);assert all(met.values()),('the clean run never met',met)
                print(f'PASS clean: {met["ops"]} ops, {met["cancelled"]} cancelled, a batch met no free op {met["no_free_op"]} times',flush=True);continue
            said=next((l for l in r.stderr.splitlines() if l.startswith('FAIL ') or sanitizer_cc.REPORT.search(l)),'')
            if want is None:
                bad+=r.returncode!=0;print(('PASS ' if r.returncode==0 else 'FAIL ')+f'{name}: '+(said[:150] or f'clean without it, {SEEDS} seeds'),flush=True);continue
            ok=r.returncode!=0 and said and want in said;bad+=not ok
            print(('PASS ' if ok else 'FAIL ')+f'{name}: '+(said[:150] or f'exit {r.returncode}, {SEEDS} seeds, and the model saw nothing'),flush=True)
    if bad:sys.exit(1)
if __name__=='__main__':main()
