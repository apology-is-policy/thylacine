#!/usr/bin/env python3
# usrmut.py <crate: libutopia|halcyond> <i> <n> [check]: planted faults in usr, the i-th of n parts; first the crate's control. Run at the tree's root. `check` only looks whether every place is there once.
import os,subprocess,sys,re,time
RE,VT='utopia/libutopia/src/repl.rs','lib/vt/src/lib.rs'; TL,MN='halcyond/src/tile.rs','halcyond/src/menu.rs'
U='libutopia'; H='halcyond'
F=[('no-blanks-after-a-command',RE,'                    self.fresh_row(out);\n                    self.mark_exit','                    self.mark_exit',U,'the_fresh_row_belongs'),
('no-blanks-at-the-first-prompt',RE,'        self.fresh_row(out);\n        self.zone_open(out, beacon::sink::Zone::Prompt);','        self.zone_open(out, beacon::sink::Zone::Prompt);',U,'the_fresh_row_belongs'),
('blanks-inside-the-prompt',RE,"""                    self.fresh_row(out);
                    self.mark_exit(out, self.env.status() as i64);
                    self.zone_close(out);
""","""                    self.mark_exit(out, self.env.status() as i64);
                    self.zone_close(out);
                    self.fresh_row(out);
""",U,'the_fresh_row_belongs'),
('colours-stay',RE,'b"\\x1b[m\\x1b[?7h"','b"\\x1b[1m\\x1b[?7h"',U,'colours_that'),
('margins-stay-off',RE,'b"\\x1b[m\\x1b[?7h"','b"\\x1b[m\\x1b[?6l"',U,'a_last_line'),
('one-blank-less',RE,"v.resize(v.len() + cols, b' ');","v.resize(v.len() + cols - 1, b' ');",U,'a_last_line'),
('one-blank-more',RE,"v.resize(v.len() + cols, b' ');","v.resize(v.len() + cols + 1, b' ');",U,'a_last_line'),
('no-widest',RE,'.filter(|c| *c <= WIDEST)','.filter(|c| *c <= WIDEST * 2)',U,'an_unknown_width'),
('blanks-in-a-file',RE,'if !self.on_terminal || (','if (',U,'only_a_screen'),
('blanks-in-a-transcript',RE,'if !self.on_terminal || (self.beacon_rich && self.env.job_control.is_none()) {','if !self.on_terminal {',U,'only_a_screen'),
('no-blanks-in-a-tile',RE,'(self.beacon_rich && self.env.job_control.is_none())','self.beacon_rich',U,'only_a_screen'),
('report-behind-the-line',RE,'                        if self.fresh_row(out) {\n','                        if false {\n',U,'a_job_that_is_done'),
('the-blanks-before-a-report-stay',RE,'                            let _ = out.write_all(b"\\x1b[J");\n','',U,'a_job_that_is_done'),
('a-report-erases-in-a-file',RE,'                        if self.fresh_row(out) {\n','                        if self.fresh_row(out) || true {\n',U,'a_job_that_is_done'),
('nothing-after-a-notes-handler',RE,'        self.fresh_row(out);\n        self.editor.reset_render_position();\n','        self.editor.reset_render_position();\n',U,'what_a_notes_handler'),
('join-not-ended',VT,'        self.wrapped[above] = false;\n','',H,'a_last_line'),
('blanks-stay-text',VT,'            row[i] = blank;','            break;',H,'a_last_line'),
('blanks-end-a-rule',TL," && c.ch != ' ') {",') {',H,'a_rule_at_the_end'),
('view-not-held',TL,'self.held.take().filter(|_| mark.is_none() && *scroll_up > 0)','self.held.take().filter(|_| false)',H,'a_view_in_the_history'),
('held-by-the-open-block',TL,'self.frame[..self.frame.len() - 1].iter().rev().find','self.frame[..].iter().rev().find',H,'a_view_above'),
('a-step-is-lost',TL,'                    .saturating_add(scroll_up.saturating_sub(was.scroll_up)),','                    ,',H,'a_view_in_the_history'),
('gone-block-not-seen',TL,'                None => i32::MAX,\n','                None => was.scroll_up,\n',H,'a_view_in_the_history'),
('the-list-jumps',MN,'m.top.min(last).min(m.sel)','0usize.min(last).min(m.sel)',H,'a_list_stands_still'),
('no-room-for-a-separator',MN,'            y += sep_h(sheet);\n','            y += sep_h(sheet) - sheet.hairline;\n',H,'the_instrument_menu'),
('a-row-short-under-the-pointer',MN,'(top..top + rh).contains','(top + 1..top + rh).contains',H,'the_pointer_finds'),
('a-disabled-item-is-selected',MN,'Some(i) if i != self.sel && self.items.get(i).is_some_and(|it| it.enabled) => {','Some(i) if i != self.sel => {',H,'the_pointer_selects'),
('a-disabled-item-is-pressed',MN,'self.items.get(i).filter(|it| it.enabled)?;','self.items.get(i)?;',H,'the_pointer_selects'),
('held-but-selected',MN,'if self.held.is_some() && self.held == i {','if false {',H,'an_item_that_opened'),
('held-but-chosen',MN,'let i = i.filter(|_| self.held != i)?;','let i = i?;',H,'an_item_that_opened'),
('never-above-its-object',MN,'if y.saturating_add(h) <= display_h {','if y.saturating_add(h) <= display_h || true {',H,'a_menu_that_does_not_fit'),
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
