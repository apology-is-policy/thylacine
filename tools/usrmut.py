#!/usr/bin/env python3
# usrmut.py <crate: libutopia|halcyond|tapestryd> <i> <n> [check]: planted faults in usr, the i-th of n parts; first the crate's control. Run at the tree's root. `check` only looks whether every place is there once.
import os,subprocess,sys,re,time
RE,VT='utopia/libutopia/src/repl.rs','lib/vt/src/lib.rs'; TL,MN='halcyond/src/tile.rs','halcyond/src/menu.rs'
U='libutopia'; H='halcyond'; C='tapestryd'; TR='halcyond/src/transcript.rs'; PT,OW='tapestryd/src/pointer.rs','tapestryd/src/owed.rs'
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
('a-step-is-lost',TL,'(content_h - viewh - edge).saturating_add(scroll_up.saturating_sub(was.scroll_up));','content_h - viewh - edge;',H,'a_view_in_the_history'),
('gone-line-not-seen',TL,'Some(None) => *scroll_up = i32::MAX,','Some(None) => {}',H,'a_view_in_the_history'),
('a-row-is-not-followed',TL,'                    held.at = Place::Line(l);\n','                    let _ = l;\n',H,'the_first_line_of_a_view'),
('the-column-is-lost',TL,'piece_at(&open_lb, l.item, l.row, was.col)','piece_at(&open_lb, l.item, l.row, 0)',H,'the_first_line_of_a_view'),
('an-old-row-is-unknown',TR,'let i = if a < self.scroll_base { 0 } else {','let i = if a < self.scroll_base { return None } else {',H,'a_row_that_left'),
('a-forgotten-line-is-taken-again',TL,'            *at = Place::Line(LineAt::GONE);\n','            let _ = at;\n',H,'a_view_does_not_take'),
('the-tail-is-a-flow-of-its-own',TL,'let mut both = layout_flow(&[open_b, &live_b], lay_w, sheet, gs, media);','let mut both = alloc::vec![layout_block_media(open_b, lay_w, sheet, gs, media), layout_block_media(&live_b, lay_w, sheet, gs, media)];',H,'the_first_line_of_a_view'),
('a-click-at-the-full-width',TL,'            width: lay_w,\n            open:','            width: widthi,\n            open:',H,'a_block_is_laid_again'),
('a-click-in-the-open-block-alone',TL,'        if self.pinned {\n            return Some(layout_block_media(open,','        if true {\n            return Some(layout_block_media(open,',H,'a_block_is_laid_again'),
('a-click-forgets-rows-that-left',TL,'                let r = r.checked_sub(self.left_since()?)?;\n','',H,'a_click_finds_what'),
('a-run-forgets-rows-that-left',TL,'prov.get(r + self.left_since()?)?','prov.get(r)?',H,'a_click_finds_what'),
('a-click-in-the-block-open-now',TL,'if key == u64::MAX { self.painted.open } else { key }','if key == u64::MAX { self.scrollback.open_block().id } else { key }',H,'a_click_finds_what'),
('the-list-jumps',MN,'m.top.min(last).min(m.sel)','0usize.min(last).min(m.sel)',H,'a_list_stands_still'),
('no-room-for-a-separator',MN,'            y += sep_h(sheet);\n','            y += sep_h(sheet) - sheet.hairline;\n',H,'the_instrument_menu'),
('a-row-short-under-the-pointer',MN,'(top..top + rh).contains','(top + 1..top + rh).contains',H,'the_pointer_finds'),
('a-disabled-item-is-selected',MN,'Some(i) if i != self.sel && self.items.get(i).is_some_and(|it| it.enabled) => {','Some(i) if i != self.sel => {',H,'the_pointer_selects'),
('a-disabled-item-is-pressed',MN,'self.items.get(i).filter(|it| it.enabled)?;','self.items.get(i)?;',H,'the_pointer_selects'),
('held-but-selected',MN,'            Pointer::Held(..) => return false,\n','            Pointer::Held(..) => {}\n',H,'a_tremor_does_not'),
('held-but-chosen',MN,'if self.pointer != Pointer::Free {','if self.pointer == Pointer::Unseen {',H,'a_double_click_on'),
('a-slop-in-display-pixels',MN,'let slop = sheet.ipx(HOLD_SLOP);','let slop = HOLD_SLOP;',H,'a_double_click_on'),
('held-where-the-menu-was-asked-for',MN,'corner.min(all.saturating_sub(size))','corner.min(all)',H,'a_double_click_on'),
('the-first-place-frees',MN,'                self.pointer = Pointer::Held(x, y);\n                return false;\n','                self.pointer = Pointer::Free;\n',H,'a_tremor_does_not'),
('a-press-by-the-coming-window',MN,'let rows = item_rows(m, m.top, h, sheet, gs);','let rows = item_rows(m, item_window(m, h, sheet, gs).0, h, sheet, gs);',H,'a_list_stands_still'),
('never-above-its-object',MN,'if y.saturating_add(h) <= display_h {','if y.saturating_add(h) <= display_h || true {',H,'a_menu_that_does_not_fit'),
('steps-go-round-the-end',PT,'(unread.0 as i32).saturating_add(more.0 as i32)','(unread.0 as i32).wrapping_add(more.0 as i32)',C,'unread_steps'),
('steps-with-other-keys-sum',PT,'(unread.1 == more.1).then(','(unread.1 <= more.1).then(',C,'unread_steps'),
('a-flush-is-no-debt',OW,'self.push.iter().chain(&self.show).any','self.push.iter().any',C,'a_place_is_owed'),
('the-whole-screen-is-no-debt',OW,'self.whole || self.push.iter().chain','self.push.iter().chain',C,'a_place_is_owed'),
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
