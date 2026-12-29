#!/usr/bin/env python3
# usrmut.py <crate: libutopia|halcyond|tapestryd|vt|kaua-term> <i> <n> [check]: planted faults in usr, the i-th of n parts; first the crate's control. Run at the tree's root. `check` only looks whether every place is there once.
import os,subprocess,sys,re,time
RE,VT='utopia/libutopia/src/repl.rs','lib/vt/src/lib.rs'; LE='utopia/libutopia/src/line_editor.rs'; TL,MN='halcyond/src/tile.rs','halcyond/src/menu.rs'
U='libutopia'; H='halcyond'; C='tapestryd'; TR='halcyond/src/transcript.rs'; PT,OW='tapestryd/src/pointer.rs','tapestryd/src/owed.rs'; LY='halcyond/src/layout.rs'; DG,PK,GR='halcyond/src/dialog.rs','halcyond/src/picker.rs','halcyond/src/grid.rs'
F=[]
K='halcyond/src/'
T='a_command_goes_by_the_key'
F+=[('caps-command-not-folded',K+'input.rs','0x41..=0x5a if !shift => rune + 0x20,','0x41..=0x5a if false && !shift => rune + 0x20,','halcyond',T),
('caps-command-shift-too',K+'input.rs','0x41..=0x5a if !shift => rune + 0x20,','0x41..=0x5a => rune + 0x20,','halcyond',T),
('caps-command-z',K+'input.rs','0x41..=0x5a if !shift','0x41..=0x59 if !shift','halcyond',T),
('caps-command-signs',K+'input.rs','0x41..=0x5a if !shift','0x40..=0x5b if !shift','halcyond',T),
('caps-normal-raw',K+'input.rs','    match command_rune(rune, shift) {','    let _ = shift; match rune {','halcyond',T),
('caps-menu-raw',K+'menu.rs','match crate::input::command_rune(rune, shift) {','let _ = shift; match rune {','halcyond',T),
('caps-picker-raw',K+'picker.rs','match crate::input::command_rune(rune, shift) {','let _ = shift; match rune {','halcyond',T),
('caps-help-raw',K+'help.rs','match crate::input::command_rune(rune, shift) {','let _ = shift; match rune {','halcyond',T)]

crate,i,n=sys.argv[1],int(sys.argv[2]),int(sys.argv[3]); rows=[r for r in F if r[4]==crate]
bad=0
for r in rows:
    c=open('usr/'+r[1]).read().count(r[2])
    if c!=1: bad+=1; print('BAD place',r[0],c)
if bad or sys.argv[4:]==['check']: print(len(rows),'places looked at, bad',bad); sys.exit(bad!=0)
host=re.search(r'host: (\S+)',subprocess.run(['rustc','-vV'],stdout=subprocess.PIPE,text=True).stdout).group(1)
E=dict(os.environ,CARGO_INCREMENTAL='0',CARGO_PROFILE_TEST_DEBUG='0',CARGO_PROFILE_DEV_DEBUG='0')
for name,f,a,b,_,t in [('control',None,'','',crate,None)]+rows[i::n]:
    if f:
        s=open('usr/'+f).read(); open('usr/'+f,'w').write(s.replace(a,b))
    t0=time.time()
    try: o=subprocess.run(['cargo','test','--offline','--locked','--target',host,'--no-default-features','--lib',*(['--features','host-test'] if crate=='libutopia' else []),'-p',crate],cwd='usr',env=E,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=900).stdout.decode('utf8','replace')
    except subprocess.TimeoutExpired as e: o=(e.stdout or b'').decode('utf8','replace')+'\nTIMED OUT\n'
    finally:
        if f: open('usr/'+f,'w').write(s)
    red=re.findall(r'^test (\S+) \.\.\. FAILED',o,re.M); ran=re.findall(r'^test result: \w+\. (\d+) passed; (\d+) failed',o,re.M)
    ok=bool(ran) and (not red if t is None else any(t in x for x in red)); bad+=not ok
    print('ok ' if ok else 'BAD',name,ran,[x.split('::')[-1] for x in red],f'{time.time()-t0:.0f} s',flush=True)
    if not ok: print(o[-6000:],flush=True)
    if name=='control' and not ok: break
print('END bad',bad); sys.exit(bad!=0)
