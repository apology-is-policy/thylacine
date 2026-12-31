#!/usr/bin/env python3
"""Loom's drain, wait, fan-in, chain, re-arm and SQPOLL code, cut from kernel/loom.c and
kernel/poll.c, run by real threads against a 9P client double (tools/host-tests/loom-threads.c),
under ASan+UBSan and under ThreadSanitizer. A lost wake shows as a stall: the double's server
answers nothing while a driver of the ring could still take something, and a sleeper looks again
only when it is woken. Not an ARM memory model.

The clean leg runs a few seconds per sanitizer and has to have met every situation in MET.
Each mutant takes one wake, one re-check or one count out, and runs seed after seed until the
model refuses it; one that no seed refuses fails the driver. The unchanged code runs under each
mutant's own settings too: a model that stalls there by itself would refuse everything.
"""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import argparse,importlib.util,json,os,re,shlex,subprocess,sys,tempfile
ROOT=Path(__file__).resolve().parent.parent
def load(name,path):
    spec=importlib.util.spec_from_file_location(name,ROOT/path);m=importlib.util.module_from_spec(spec);spec.loader.exec_module(m);return m
helper=load('progress_fixture','tools/test-9p-client-progress.py')
sanitizer_cc=load('host_sanitizer_cc','tools/host-sanitizer-cc.py')
SANITIZERS={'address':sanitizer_cc.SANITIZE,'thread':['-fsanitize=thread','-fno-omit-frame-pointer','-g']}

LOOM=['with_ops','loom_free','loom_ref','loom_unref','loom_drive_moved_locked','loom_post_cqe_locked','loom_post_cqe',
 'loom_async_complete','loom_op_send','loom_complete_inline','loom_chain_done','loom_op_take_locked','loom_op_put_locked','loom_op_adopt',
 'loom_cq_ready','loom_cq_has','loom_cq_reserved','loom_admitted','loom_note_reaps','loom_reap_terminal','loom_rearm_pending',
 'chain_entry_done','chain_entry_failed','chain_pass','loom_chain_drain_admits','loom_reclaim_chain','loom_admit_chain',
 'loom_cqw_cond','loom_fanin_init','loom_fanin_has','loom_fanin_collect','loom_fanin_pump','loom_fanin_hook',
 'loom_sqpoll_held','loom_fanin_flagged','loom_fanin_release','loom_fanin_sleep','loom_fanin_cond','loom_fanin_turn','loom_wait_for_completions','loom_sq_release',
 'loom_drain_sq','loom_enter','loom_sqpoll_exited_cond','loom_sqpoll_main','loom_sqpoll_park_cond','loom_sqpoll_fanin_cond',
 'loom_sqpoll_fanin_park','loom_sqpoll_turn','loom_poll']
POLL=['poll_waiter_init','poll_waiter_list_init','poll_list_push','poll_register_check','poll_waiter_list_register','poll_list_unlink','poll_waiter_list_unregister',
 'poll_walk','poll_waiter_list_wake','poll_list_push_mark','poll_await_pause','poll_list_await_no_mark','poll_deferred_init',
 'poll_defer_enter','poll_defer_exit','poll_wake_deferred','poll_deferred_await']
TYPES=['enum loom_chain_state {','struct loom_chain_op {','struct chain_prior {','struct loom_fanin_ent {','struct loom_fanin {',
 'struct loom_fanin_wait {','struct loom_sqpoll_wait {']
DEFINES=['LOOM_REAP_BATCH','LOOM_FANIN_MAX','LOOM_FANIN_RESCAN_NS']

# The fixture's own hook, and what ThreadSanitizer cannot read said another way: a fence, and a
# flag whose reader looks at it under a lock its writer does not hold.
READY='__atomic_load_n(&%s, __ATOMIC_ACQUIRE)'
ADAPT=[
 ('int turn = loom_fanin_turn(','t_owed = owed; int turn = loom_fanin_turn('),
 ('__atomic_fetch_sub(&l->refcount, 1, __ATOMIC_RELEASE)','__atomic_fetch_sub(&l->refcount, 1, __ATOMIC_ACQ_REL)'),
 ('        __atomic_thread_fence(__ATOMIC_ACQUIRE);\n',''),
 ('pw->ready = true;','__atomic_store_n(&pw->ready, true, __ATOMIC_RELEASE);'),
 ('return pw->ready ? 1 : 0;','return '+READY%'pw->ready'+' ? 1 : 0;'),
 ('if (fs->ent[i].hook.pw.ready) return true;','if ('+READY%'fs->ent[i].hook.pw.ready'+') return true;'),
 ('return (w->cq->ready ||','return ('+READY%'w->cq->ready'+' ||'),
 ('if (w->cq->ready ||','if ('+READY%'w->cq->ready'+' ||'),
]

ANY,LINKED,STATS,SOLO,HELD=0,1,2,4,5
WAKE='    if (posted == 0) poll_wake_deferred(&l->cq_owed);\n    spin_unlock(&l->lock);\n'
KICK='        wakeup(&l->sqpoll_park);\n    } else {\n'
HELD_SQE=' || l->chain != NULL ||\n           __atomic_load_n(&h->sq_tail, __ATOMIC_ACQUIRE) != l->sq_head;\n'
# name, sanitizer, percent of polled rings, shape of ring and program, edits. Which of its symptoms
# a mutant shows first is chance, so a stall, a failed check and a sanitizer's report all count.
MUTANTS=[
 ('wake-after','address',40,ANY,[(WAKE,'    spin_unlock(&l->lock);\n    if (posted == 0) poll_wake_deferred(&l->cq_owed);\n')]),
 ('no-room-said','address',0,ANY,[('    if (status == -T_E_NOSPC && op->closes_owed) status = -T_E_AGAIN;\n','')]),
 ('owed-unasked','address',0,ANY,[('if (status == -T_E_NOSPC && op->closes_owed) status','if (status == -T_E_NOSPC) status')]),
 ('no-await','thread',40,ANY,[('    poll_deferred_await(&l->cq_owed);\n','')]),
 ('owed-forgotten','address',0,ANY,[('u32 more = loom_drain_sq(l, &owed);','u32 more = 0;')]),
 ('gen-not-moved','address',0,ANY,[('    l->op_free = op;\n    loom_drive_moved_locked(l);\n','    l->op_free = op;\n'),
   ('    if (l->admitting > 0) l->admitting--;\n    loom_drive_moved_locked(l);\n','    if (l->admitting > 0) l->admitting--;\n')]),
 ('gen-ignored','address',0,ANY,[('if (loom_cq_ready(l) >= min_complete || l->drive_gen != gen0) do_sleep','if (loom_cq_ready(l) >= min_complete) do_sleep')]),
 ('reaps-unseen','address',0,STATS,[('        loom_note_reaps(l);\n','')]),
 ('reaps-unwoken','address',0,STATS,[('    if (moved) poll_wake_deferred(&l->cq_owed);\n','')]),
 ('chain-end-unwoken','address',40,LINKED,[('    if (gave) poll_wake_deferred(&l->cq_owed);\n','')]),
 ('kick-once','address',100,ANY,[('            if (held) wakeup(&l->sqpoll_park);\n','')]),
 ('kick-no-sqe','address',100,ANY,[(HELD_SQE,' || l->chain != NULL;\n')]),
 ('kick-no-rearm','address',100,ANY,[('    return __atomic_load_n(&l->rearm_pending, __ATOMIC_ACQUIRE) != 0u || l->chain','    return l->chain')]),
 ('kick-no-chain','address',100,HELD,[(HELD_SQE,' ||\n           __atomic_load_n(&h->sq_tail, __ATOMIC_ACQUIRE) != l->sq_head;\n')]),
 ('sqe-uncounted','address',100,SOLO,[('            bool sq_more    = l->async_inflight > 0 || l->admitting > 0 || loom_sqpoll_held(l);\n',
   '            bool sq_more    = l->async_inflight > 0 || l->admitting > 0 || l->rearm_pending || l->chain;\n')]),
 ('dropped-unwoken','address',100,SOLO,[('            poll_wake_deferred(&l->cq_owed);                // a waiter counted','            // a waiter counted')]),
 ('poll-no-kick','address',100,SOLO,[('    if (kick) wakeup(&l->sqpoll_park);','    if (0) wakeup(&l->sqpoll_park);')]),
 ('min-unbounded','address',100,ANY,[('    if (min_complete > l->cq_entries) min_complete = l->cq_entries;\n','')]),
 ('flag-cleared','address',100,ANY,[(KICK,'        struct loom_ring_hdr *mh = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);\n'
   '        __atomic_fetch_and(&mh->flags, ~(u32)LOOM_RING_SQ_NEED_WAKEUP, __ATOMIC_RELEASE);\n'+KICK)]),
]
CLEAN_SECONDS,CLEAN_RINGS=3,100
MUTANT_SECONDS,MUTANT_RINGS,MUTANT_SEEDS,MUTANT_JOBS=5,300,24,3
# Watchdog turns of 20 ms without progress. A clean ring waits half a minute's worth before it is
# called a stall; a mutant's is called sooner, for there the stall is what we look for.
CLEAN_PATIENCE,MUTANT_PATIENCE=1500,150
# A run that never met these proves nothing about them.
MET=['rings','polled','one_waiter','links','kicks','ops','streams','more','pumped','by_another_reader','refused','withheld','sleeps','stats','solo_waits','solo_polls','solo_slept','bad_slots']

def cut(src,names):
    found=sorted((src.index(f),f) for f in (helper.function(src,n) for n in names))
    heads=[re.sub(r'//[^\n]*','',f[:f.index('{')]).strip()+';' for _,f in found]
    return '\n'.join(heads)+'\n\n'+'\n\n'.join(f for _,f in found)
def swap(name,src,pairs):
    for old,new in pairs:
        assert src.count(old)==1,(name,src.count(old),old)
        src=src.replace(old,new)
    return src
def source(name,edits):
    loom=(ROOT/'kernel/loom.c').read_text();poll=(ROOT/'kernel/poll.c').read_text()
    types=[re.search(r'^#define '+d+r'\b.*$',loom,re.M).group(0) for d in DEFINES]
    for t in TYPES:
        s=loom.index(t);types.append(loom[s:loom.index('};',s)+2])
    s=loom.index('#define LOOM_OPS_PER_PAGE');types.append(loom[s:loom.index('_Static_assert(sizeof(struct loom_op_page)',s)])
    code=swap(name,cut(poll,POLL)+'\n\n'+cut(loom,LOOM),edits)
    template=(ROOT/'tools/host-tests/loom-threads.c').read_text();assert template.count('/* ACTUAL_LOOM */')==1
    return template.replace('/* ACTUAL_LOOM */','\n'.join(types)+'\n'+swap(name+': adapting',code,ADAPT))

def main():
    p=argparse.ArgumentParser();p.add_argument('--logs',type=Path,required=True);p.add_argument('--mutants',action='store_true')
    p.add_argument('--seconds',type=int,default=CLEAN_SECONDS,help='length of each clean run');p.add_argument('--seed',type=int,default=1)
    p.add_argument('--only',help='run one mutant and nothing else');a=p.parse_args();a.logs.mkdir(parents=True,exist_ok=True)
    cc,cc_extra=sanitizer_cc.select(a.logs)
    def build(tmp,name,sanitizer,edits):
        f=Path(tmp)/f'{name}-{sanitizer}.c';f.write_text(source(name,edits));exe=f.with_suffix('')
        cmd=[cc,'-std=c11','-O1','-Wall','-Wextra',*([] if edits else ['-Werror']),'-Wno-unused-function','-Wno-unused-parameter','-pthread',*SANITIZERS[sanitizer],
             '-I',str(ROOT/'kernel/include'),str(f),'-o',str(exe)]+cc_extra+shlex.split(os.environ.get('CFLAGS',''))
        sanitizer_cc.build(cmd,a.logs/f'{name}-{sanitizer}-build.log');return exe
    def run(exe,label,*args):
        # A sanitizer that has reported stops at once: ThreadSanitizer can hang after a use after free.
        env={**os.environ,'TSAN_OPTIONS':'halt_on_error=1'}
        r=subprocess.run([str(exe),*map(str,args)],capture_output=True,text=True,timeout=600,env=env)
        (a.logs/(label+'.log')).write_text(r.stdout+r.stderr);return r
    with tempfile.TemporaryDirectory(prefix='loom-threads-') as tmp:
        if not a.only:
            def clean(sanitizer):
                exe=build(tmp,'clean',sanitizer,[])
                return sanitizer,run(exe,'clean-'+sanitizer,a.seconds,CLEAN_RINGS,a.seed,3,40,ANY,CLEAN_PATIENCE)
            with ThreadPoolExecutor(2) as ex:
                for sanitizer,r in ex.map(clean,SANITIZERS):
                    sanitizer_cc.check('clean '+sanitizer,r,None)
                    met=json.loads(r.stdout);missing=[k for k in MET if not met[k]]
                    assert not missing,('the clean run never met',missing,met)
                    print(f'PASS clean, {sanitizer} sanitizer: {met["rings"]} rings, {met["polled"]} of them polled, {met["ops"]} ops, {met["sleeps"]} sleeps',flush=True)
        def refuse(m):
            name,sanitizer,polled,shape,edits=m
            exe=build(tmp,name,sanitizer,edits)
            for seed in range(a.seed,a.seed+MUTANT_SEEDS):
                r=run(exe,name,MUTANT_SECONDS,MUTANT_RINGS,seed,3,polled,shape,MUTANT_PATIENCE)
                if r.returncode:break
            else:return False,f'{name}: {MUTANT_SEEDS} seeds of {MUTANT_SECONDS} s each and the model saw nothing'
            why=next((l for l in r.stderr.splitlines() if l.startswith('FAIL ') or sanitizer_cc.REPORT.search(l)),None)
            return bool(why),f'{name}: '+(f'refused at seed {seed}: {why[:150]}' if why else f'exit {r.returncode} and no verdict: {r.stderr[-1500:]}')
        chosen=[m for m in MUTANTS if m[0]==a.only] if a.only else MUTANTS if a.mutants else []
        assert chosen or not a.only,('no such mutant',a.only)
        bad=0
        settings=sorted({m[1:4] for m in chosen})
        def control(k):
            sanitizer,polled,shape=k;name=f'control-{sanitizer}-{polled}-{shape}'
            return k,run(controls[sanitizer],name,MUTANT_SECONDS,MUTANT_RINGS,a.seed,3,polled,shape,MUTANT_PATIENCE)
        controls={s:build(tmp,'control',s,[]) for s in sorted({k[0] for k in settings})}
        with ThreadPoolExecutor(MUTANT_JOBS) as ex:
            for k,r in ex.map(control,settings):
                sanitizer_cc.check(f'control {k}',r,None)
                print(f'PASS control: the unchanged code, {k[0]} sanitizer, {k[1]} percent polled, shape {k[2]}',flush=True)
            for ok,line in ex.map(refuse,chosen):
                bad+=not ok;print(('PASS ' if ok else 'FAIL ')+line,flush=True)
        if bad:sys.exit(1)
if __name__=='__main__':main()
