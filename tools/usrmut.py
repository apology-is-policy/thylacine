#!/usr/bin/env python3
# usrmut.py <crate: libutopia|halcyond|tapestryd|vt> <i> <n> [check]: planted faults in usr, the i-th of n parts; first the crate's control. Run at the tree's root. `check` only looks whether every place is there once.
import os,subprocess,sys,re,time
RE,VT='utopia/libutopia/src/repl.rs','lib/vt/src/lib.rs'; TL,MN='halcyond/src/tile.rs','halcyond/src/menu.rs'
U='libutopia'; H='halcyond'; C='tapestryd'; TR='halcyond/src/transcript.rs'; PT,OW='tapestryd/src/pointer.rs','tapestryd/src/owed.rs'; LY='halcyond/src/layout.rs'; DG,PK,GR='halcyond/src/dialog.rs','halcyond/src/picker.rs','halcyond/src/grid.rs'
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
('blanks-end-a-rule',TL,"c.span != 0 && c.ch != ' ');",'c.span != 0);',H,'a_rule_at_the_end'),
('view-not-held',TL,'self.held.take().filter(|_| mark.is_none() && *scroll_up > 0)','self.held.take().filter(|_| false)',H,'a_view_in_the_history'),
('a-step-is-lost',TL,'(content_h - viewh - edge).saturating_add(scroll_up.saturating_sub(was.scroll_up));','content_h - viewh - edge;',H,'a_view_in_the_history'),
('gone-line-not-seen',TL,'Some(None) => *scroll_up = i32::MAX,','Some(None) => {}',H,'a_view_in_the_history'),
('a-row-is-not-followed',TL,'                    held.at = Place::Line(l);\n','                    let _ = l;\n',H,'the_first_line_of_a_view'),
('an-old-row-is-unknown',TR,'let i = if a < self.scroll_base { 0 } else {','let i = if a < self.scroll_base { return None } else {',H,'a_row_that_left'),
('a-forgotten-line-is-taken-again',TL,'            *at = Place::Line(LineAt::GONE);\n','            let _ = at;\n',H,'a_view_does_not_take'),
('a-click-at-the-full-width',TL,'            width: lay_w,\n            open:','            width: widthi,\n            open:',H,'a_block_is_laid_again'),
('a-click-reads-the-grid-of-now',TL,'        let serial = *p.spans.get(r * p.cols..)?.get(..p.cols)?.get(c)?;\n','        let _ = p; let serial = self.grid.row(r).get(c)?.span;\n',H,'a_click_is_on_the_picture'),
('a-run-forgets-rows-that-left',TL,'self.painted_rect(r + left, c0, n, cw, ch)','{ let _ = left; self.painted_rect(r, c0, n, cw, ch) }',H,'a_click_finds_what'),
('the-other-screens-picture-is-kept',TL,'            self.live_laid = None;\n            self.note_painted_grid();\n','            self.live_laid = None;\n',H,'a_click_is_on_the_picture'),
('a-click-in-the-block-open-now',TL,'if key == u64::MAX { self.painted.open } else { key }','if key == u64::MAX { self.scrollback.open_block().id } else { key }',H,'a_click_finds_what'),
('the-column-is-lost',TL,'piece_at(&lb, l.item, l.row, was.col)','piece_at(&lb, l.item, l.row, 0)',H,'the_first_line_of_a_view'),
('the-tail-is-a-flow-of-its-own',TL,'Some(at) if !self.pinned => at.to.clone(),','Some(at) if self.pinned => at.to.clone(),',H,'the_flow_is_the_same'),
('a-click-lays-a-block-alone',TL,'Some(self.lay_at(b, at, self.painted.width, sheet, gs))','{ let _ = at; Some(crate::layout::layout_block_media(b, self.painted.width, sheet, gs, None)) }',H,'a_block_is_laid_again'),
('a-row-lands-in-the-open-block',TR,'let mut at = self.frozen.iter().rposition(|b| !b.items.is_empty()).unwrap_or(0);','let mut at = n;',H,'a_line_lands_with_its_own_zone'),
('a-full-block-takes-rows',TR,'\n                || self.block_at(at + 1).continuation','',H,'a_long_zone_has_one_class'),
('anothers-structure-votes',TR,'(!self.from_cells && self.items','(true && self.items',H,'a_forgotten_commands_table'),
('anothers-row-annotates',TR,'            annotated |= own && st.annotated();','            annotated |= st.annotated();',H,'a_forgotten_commands'),
('its-own-rule-says-nothing',TR,'            self.open.annotated_own = self.rule_pending;\n','',H,'a_rule_from_before_a_zone'),
('a-long-zone-is-one-block',TR,'            self.cut_tile_block();\n','',H,'a_key_behind_a_long_output'),
('a-blank-line-is-of-no-zone',TR,'lines.first().map(|l| l.src.unwrap_or(self.above))','lines.iter().find_map(|l| l.src)',H,'a_failed_commands_exit_stands'),
('an-erase-begins-no-page',TL,'                    self.scrollback.note_screen_erased();\n','',H,'a_badge_from_before_an_erase'),
('a-rule-says-nothing-of-its-zone',TR,'                    self.rule_serial = self.cur_serial;\n                    self.annotate_open();\n','                    self.rule_serial = self.cur_serial;\n',H,'the_flow_is_the_same'),
('a-rule-waits-for-a-repaint',TL,'                self.note_written(rows.iter().flatten());\n','',H,'a_rule_whose_line_has_left'),
('an-exit-goes-to-the-inner-command',TR,' || self.open.has_content() || self.open_written {',' || self.open.has_content() {',H,'the_exit_of_a_command_that_held'),
('text-before-a-zone-less-block-counts',TR,'            self.open_serial = self.cur_serial;\n','',H,'the_exit_of_a_command_that_held'),
('a-cut-keeps-the-exit',TR,'            self.open.exit = b.exit.take();\n            if self.open.exit.is_none() {','            if b.exit.is_none() {',H,'a_zone_of_several_blocks'),
('a-part-counts-as-a-command',TR,'        while self.frozen.len() - self.parts > self.max_blocks\n','        while self.frozen.len() > self.max_blocks\n',H,'a_long_output_pushes_out'),
('one-part-has-the-class',TR,'if !mark(self.block_at_mut(at)) || !self.cells_mode {','if !mark(self.block_at_mut(at)) || self.cells_mode {',H,'a_long_zone_has_one_class'),
('a-landed-row-changes-nothing',TR,'        b.rev = b.rev.wrapping_add(1);\n        let landed','        let landed',H,'the_flow_is_the_same'),
('a-badge-in-the-history-too-soon',TL,"names the oldest zone that has one.\n        let badge = |b: &Block| b.failed().filter(|_| live.first_zone.is_none_or(|z| b.id < z));","names the oldest zone that has one.\n        let badge = |b: &Block| b.failed();",H,'the_flow_is_the_same'),
('a-forgotten-badge-is-lost',TR,'        self.settle_badges(self.above, at);\n','        self.loose.retain(|b| b.0 >= self.above);\n',H,'a_failed_commands_exit_stands'),
('a-badge-stays-when-its-rows-are-forgotten',TR,'        self.loose.retain(|&(id, _)| id >= first);\n','        let _ = first;\n',H,'a_badge_from_before_an_erase'),
('an-erase-leaves-a-badge',TR,'        self.settle_badges(self.open.id, self.landing(None));\n','',H,'a_badge_from_before_an_erase'),
('empty-rows-are-walked',TL,'Lead::rows(block(shows)).next()).flatten();','Lead::rows(block(shows))).into_iter().flatten();',H,'a_history_of_empty_lines'),
('a-run-of-empty-rows-is-not-looked-past',TL,'            if badged || !was.map_or_else(|| b.items.iter().all(blank_line), |at| at.empty) {','            if badged || !b.items.is_empty() {',H,'a_box_goes_on_over_a_block'),
('an-eviction-lays-all-again',TL,'Some(at) if at.id == block(0).id => at.from.clone(),','Some(at) if at.id < block(0).id => at.from.clone(),',H,'an_eviction_lays_nothing_again'),
('a-column-for-each-part',LY,'                    columns.join(lead.table.as_ref());\n','',H,'the_flow_is_the_same_whatever'),
('columns-not-handed-down',LY,'                    columns.join(from.table.as_ref());\n','',H,'a_table_that_is_cut'),
('a-header-is-forgotten',LY,'        self.headed |= part.headed;\n','',H,'a_table_that_is_cut'),
('the-fraction-is-lost',LY,'    lb.y_q = from.frac;\n','',H,'the_blocks_of_a_flow'),
('a-margin-is-lost',LY,'let mut prev_bottom: Option<i32> = from.bottom;','let mut prev_bottom: Option<i32> = None;',H,'the_blocks_of_a_flow'),
('a-code-box-ends-at-the-edge',LY,'let goes_on = on.frame == Some(Framed::Pre(e));','let goes_on = on.frame == Some(Framed::Aside(e));',H,'the_blocks_of_a_flow'),
('a-deck-ends-at-the-edge',LY,'if i + 1 >= n { !lead.deck }','if i + 1 >= n { true }',H,'the_blocks_of_a_flow'),
('empty-rows-hide-what-follows',LY,'            if !blank_line(item) {\n','            {\n',H,'the_blocks_of_a_flow'),
('a-badge-ends-nothing',LY,'            let _ = close!(&Lead::default());\n','',H,'a_badge_on_the_screen'),
('no-room-below-a-badge',LY,'            prev_bottom = Some(sheet.block_gap);\n','            prev_bottom = None;\n',H,'a_failed_commands_badge_ends'),
('a-caption-is-a-deck',LY,'            Item::Line(_) if media.and_then(|m| m.resolve(b, item)).is_some() => Role::Image,\n            // A row','            // A row',H,'the_blocks_of_a_flow'),
('a-forgotten-badge-comes-back',TR,'        self.open.badges.clear();\n','',H,'a_badge_goes_with_the_rows'),
('a-page-goes-on-from-the-history',TL,'Some(live).filter(|_| !self.pinned)','Some(live)',H,'a_page_leaves_the_history'),
('a-cut-inside-a-span',TR,'            && self.em_stack.is_empty()\n            && self.obj_stack.is_empty()\n','',H,'a_long_zone_is_not_cut'),
('late-colours-are-free',TR,'        if at < self.frozen.len() {\n            cost += (','        if false {\n            cost += (',H,'what_lands_in_a_finished'),
('a-rect-from-another-cut',TL,'(cut == p.cut && (n == 0 || cut % 2 == 0)).then_some(n as usize)','{ let _ = cut; Some(n as usize) }',H,'a_click_finds_what'),
('only-the-first-part-has-rows-of-its-own',TR,'while self.block_at(at).id > id && self.block_at(at).continuation && at > 0 {','while false && self.block_at(at).id > id && self.block_at(at).continuation && at > 0 {',H,'a_long_zone_has_one_class'),
('an-erased-page-is-of-the-zone-before',TR,'        self.above = self.open.id;\n','',H,'a_badge_from_before_an_erase'),
('a-settled-badge-changes-nothing',TR,'            b.badges.push((b.items.len(), code));\n            b.rev = b.rev.wrapping_add(1);\n','            b.badges.push((b.items.len(), code));\n',H,'a_badge_from_before_an_erase'),
('the-list-jumps',MN,'m.top.min(last).min(m.sel)','0usize.min(last).min(m.sel)',H,'a_list_stands_still'),
('no-room-for-a-separator',MN,'            y += sep_h(sheet);\n','            y += sep_h(sheet) - sheet.hairline;\n',H,'the_instrument_menu'),
('a-row-short-under-the-pointer',MN,'(top..top + rh).contains','(top + 1..top + rh).contains',H,'the_pointer_finds'),
('a-disabled-item-is-selected',MN,'Some(i) if i != self.sel && self.items.get(i).is_some_and(|it| it.enabled) => {','Some(i) if i != self.sel => {',H,'the_pointer_selects'),
('a-disabled-item-is-pressed',MN,'self.items.get(i).filter(|it| it.enabled)?;','self.items.get(i)?;',H,'the_pointer_selects'),
('held-but-selected',MN,'        if !self.pointer.moved_to((x, y), sheet) {\n            return false;\n        }\n','        self.pointer.moved_to((x, y), sheet);\n',H,'a_tremor_does_not'),
('held-but-chosen',MN,'if self.pointer != Pointer::Free {','if self.pointer == Pointer::Unseen {',H,'a_double_click_on'),
('a-slop-in-display-pixels',MN,'let slop = sheet.ipx(HOLD_SLOP);','let slop = HOLD_SLOP;',H,'a_double_click_on'),
('held-where-the-menu-was-asked-for',MN,'corner.min(all.saturating_sub(size))','corner.min(all)',H,'a_double_click_on'),
('the-first-place-frees',MN,'Pointer::Unseen | Pointer::Opener => *self = Pointer::Held(x, y),','Pointer::Unseen | Pointer::Opener => *self = Pointer::Free,',H,'a_tremor_does_not'),
('a-press-by-the-coming-window',MN,'let rows = item_rows(m, m.top, h, sheet, gs);','let rows = item_rows(m, item_window(m, h, sheet, gs).0, h, sheet, gs);',H,'a_list_stands_still'),
('never-above-its-object',MN,'if y.saturating_add(h) <= display_h {','if y.saturating_add(h) <= display_h || true {',H,'a_menu_that_does_not_fit'),
('steps-go-round-the-end',PT,'(*sum as i32).saturating_add(more as i32)','(*sum as i32).wrapping_add(more as i32)',C,'unread_steps'),
('steps-with-other-keys-sum',PT,'if held == mods =>','if held <= mods =>',C,'unread_steps'),
('steps-part-at-a-move',PT,'.find(|e| !matches!(e, Unread::Passing))','.next()',C,'unread_steps'),
('steps-go-past-a-press',PT,'.find(|e| !matches!(e, Unread::Passing))','.find(|e| matches!(e, Unread::Steps(..)))',C,'unread_steps'),
('a-dialog-hears-a-held-pointer',DG,'        if self.pointer != Pointer::Free {\n            return None;\n        }\n','',H,'a_double_click_answers'),
('a-dialog-follows-a-tremor',DG,'        if !self.pointer.moved_to(at, sheet) {\n            return false;\n        }\n','        self.pointer.moved_to(at, sheet);\n',H,'a_double_click_answers'),
('a-picker-hears-a-held-pointer',PK,'        if self.pointer != Pointer::Free {\n            return None;\n        }\n','',H,'a_double_click_picks'),
('a-picker-follows-a-tremor',PK,'        if !self.pointer.moved_to(at, sheet) {\n            return false;\n        }\n','        self.pointer.moved_to(at, sheet);\n',H,'a_double_click_picks'),
('the-themes-jump',PK,'top.min(lead).max(end - h).clamp','(end - h).clamp',H,'a_long_list_stands'),
('a-theme-by-the-coming-view',PK,'    let top = p.top;\n    let pad','    let top = scroll_top(&rl, p.sel, p.top, 300, rows(p, sheet).1);\n    let pad',H,'a_long_list_stands'),
('the-heading-stays-hidden',PK,'            PRow::Option(_) => lead = y + rh,\n            _ => {}\n','            PRow::Option(_) => lead = y + rh,\n            _ => lead = y + rh,\n',H,'scroll_keeps_the_selection'),
('a-mirror-that-stops-at-the-edge',GR,'let cc = (self.cursor.1 as usize).min(self.cols);','let cc = (self.cursor.1 as usize).min(self.cols - 1);',H,'the_mirror_slides'),
('a-mirror-forgets-the-wrap',GR,'self.cursor = (rf.cursor.1 as u16, rf.cursor.0 as u16, cv);','self.cursor = (rf.cursor.1 as u16, rf.cursor.0.min(cols - 1) as u16, cv);',H,'the_mirror_slides'),
('the-same-size-cuts',GR,'        if (cols, rows) == (self.cols, self.rows) {','        if false {',H,'the_mirror_slides'),
('a-flush-is-no-debt',OW,'self.push.iter().chain(&self.show).any','self.push.iter().any',C,'a_place_is_owed'),
('the-whole-screen-is-no-debt',OW,'self.whole || self.push.iter().chain','self.push.iter().chain',C,'a_place_is_owed'),
('empty-lines-fill-a-block',TR,'\n                || self.at_its_caps(&self.frozen[at]))','\n                )',H,'a_command_that_says_only'),
('no-budget-where-a-frozen-block-grows',TR,'        } else {\n            self.enforce_budget();\n        }\n','        }\n',H,'a_command_that_says_only'),
('only-the-cursors-row',VT,'(cur_end + 1).saturating_sub(nrows).min(cr)','(cr + 1).saturating_sub(nrows)','vt','a_shrink_keeps_the_end'),
('past-the-cursor',VT,'(cur_end + 1).saturating_sub(nrows).min(cr)','(cur_end + 1).saturating_sub(nrows)','vt','a_shrink_keeps_the_end'),
('lines-below-count',VT,'(cur_end + 1).saturating_sub(nrows).min(cr)','out_wrapped.len().saturating_sub(nrows).min(cr)','vt','a_shrink_keeps_the_end'),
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
