#!/usr/bin/env python3
# usrmut.py <crate: libutopia|halcyond|tapestryd|vt> <i> <n> [check]: planted faults in usr, the i-th of n parts; first the crate's control. Run at the tree's root. `check` only looks whether every place is there once.
import os,subprocess,sys,re,time
RE,VT='utopia/libutopia/src/repl.rs','lib/vt/src/lib.rs'; TL,MN='halcyond/src/tile.rs','halcyond/src/menu.rs'
U='libutopia'; H='halcyond'; C='tapestryd'; TR='halcyond/src/transcript.rs'; PT,OW='tapestryd/src/pointer.rs','tapestryd/src/owed.rs'; LY='halcyond/src/layout.rs'
F=[('no-function-keys','kaua-term/src/key.rs','        59..=68 => KeyCode::F((code - 58) as u8),\n','','kaua-term','a_key_without_a_rune'),
('f11-is-f12','kaua-term/src/key.rs','87 | 88 => KeyCode::F((code - 76) as u8)','87 | 88 => KeyCode::F(12)','kaua-term','a_key_without_a_rune'),
('modifiers-dropped','kaua-term/src/key.rs','Some(KeyEvent::with(kc, held))','Some(KeyEvent::new(kc))','kaua-term','a_key_without_a_rune'),
('ctrl-for-alt','kaua-term/src/key.rs','(MOD_CTRL, Mods::CTRL), (MOD_ALT, Mods::ALT)','(MOD_CTRL, Mods::ALT), (MOD_ALT, Mods::CTRL)','kaua-term','a_key_without_a_rune'),
('shift-tab-is-a-tab','kaua-term/src/key.rs','if code == KEY_TAB && mods & MOD_SHIFT != 0 {','if false {','kaua-term','a_key_without_a_rune'),
('f1-types-a-p','utopia/libutopia/src/line_editor.rs',"            b'O' => {\n                self.parser = ParserState::Ss3;\n                Action::Ignore\n            }\n",'',U,'a_key_without_a_meaning'),
('a-broken-sequence-eats-the-next','utopia/libutopia/src/line_editor.rs',"            0x1b => {\n                self.parser = ParserState::Escape;\n                Action::Ignore\n            }\n            b'A' => Action::HistoryPrev,",("            b'A' => Action::HistoryPrev,"),U,'a_key_without_a_meaning'),
]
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
