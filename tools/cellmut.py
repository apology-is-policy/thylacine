#!/usr/bin/env python3
# cellmut.py <nora|kaua> <i> <n> [check]: made by tmp/cols/mk_cellmut.py out of nm.py and km.py; not to land
F=[('wide-is-one', 'nora/src/cells.rs', 'vt::char_width(ch) }', '1 }', 'nora'),
 ('mark-has-a-cell', 'nora/src/cells.rs', '!ch.is_control() && textnav::joins(ch)', 'false && textnav::joins(ch)', 'nora'),
 ('nul-joins', 'nora/src/cells.rs', '!ch.is_control() && textnav::joins(ch)', 'textnav::joins(ch)', 'nora'),
 ('before-is-by-column', 'nora/src/cells.rs', '            return l.cell;\n', '            return col;\n', 'nora'),
 ('at-is-first-cell', 'nora/src/cells.rs', 'if cell < l.cell + l.width {', 'if cell <= l.cell {', 'nora'),
 ('row-parts-a-letter', 'nora/src/cells.rs', 'l.cell + l.width > self.width {', 'l.cell >= self.width {', 'nora'),
 ('row-may-stand', 'nora/src/cells.rs', 'if l.cell > 0 && l.cell', 'if l.cell', 'nora'),
 ('width-of-the-cursor', 'nora/src/cells.rs', '.map_or(1, |l| l.width)', '.map_or(1, |_| 1)', 'nora'),
 ('sub-is-by-column', 'nora/src/wrap.rs', '        if col < row.end {\n            return (sub,', '        if sub == col / width {\n            return (sub,', 'nora'),
 ('rows-by-letters', 'nora/src/wrap.rs', 'cells::rows(line, tw.max(1) as usize).count()', 'line_rows(line.chars().count(), tw)', 'nora'),
 ('cursor-on-a-mark', 'nora/src/text.rs', '        (_, self.col) = textnav::group_start(self, self.cursor());\n', '', 'nora'),
 ('right-into-the-marks', 'nora/src/text.rs', 'textnav::group_end(self, self.cursor()).1 + 1;\n        } else', 'self.col + 1;\n        } else', 'nora'),
 ('up-down-by-column', 'nora/src/text.rs', 'let cell = cells::before(self.line(self.row), self.col);\n        self.col = cells::at(self.line(row), cell);', 'self.col = self.col.min(self.char_len(row));', 'nora'),
 ('backspace-one', 'nora/src/text.rs', 'let from = textnav::group_start(self, (self.row, self.col - 1)).1;', 'let from = self.col - 1;', 'nora'),
 ('delete-one', 'nora/src/text.rs', 'let to = textnav::group_end(self, self.cursor()).1 + 1;', 'let to = self.col + 1;', 'nora'),
 ('range-leaves-marks', 'nora/src/text.rs', 'textnav::group_end(self, hi))', 'hi)', 'nora'),
 ('nul-is-rest', 'nora/src/text.rs', ".map(|ch| if ch == textnav::REST { '\\u{1}' } else { ch })", '', 'nora'),
 ('carets-cut-short', 'nora/src/editor.rs', '            let (lo, hi) = self.text.whole(lo, hi);\n', '', 'nora'),
 ('scroll-by-column', 'nora/src/editor.rs', 'let cell = cells::before(line, col);\n            let wide', 'let cell = col;\n            let wide', 'nora'),
 ('scroll-half-a-letter', 'nora/src/editor.rs', 'let wide = cells::width_at(line, col);', 'let wide = 1;', 'nora'),
 ('row-forgets-its-place', 'nora/src/cells.rs', '        self.col += before;\n', '        self.col += 0;\n', 'nora'),
 ('row-behind-the-last', 'nora/src/cells.rs', 'if n > 0 && before >= self.rest.len()', 'if n > 0 && before > self.rest.len()', 'nora'),
 ('plain-is-walked', 'nora/src/cells.rs', 'plain: line.is_ascii(),', 'plain: false,', 'nora'),
 ('end-of-a-row-is-its-start', 'nora/src/wrap.rs', 'last = (sub, cells::count(row.text));', 'last = (sub, 0);', 'nora'),
 ('up-counts-lines', 'nora/src/wrap.rs', 'left -= sub + 1;', 'left -= 1;', 'nora'),
 ('between-from-the-top', 'nora/src/wrap.rs', 'saturating_sub(sub).max(1);', 'max(1);', 'nora'),
 ('scroll-one-too-late', 'nora/src/editor.rs', 'cur, height, tw) < height {', 'cur, height + 1, tw) <= height {', 'nora'),
 ('top-behind-the-line', 'nora/src/editor.rs', '        self.top_sub = self.top_sub.min(wrap::row_rows(&self.text, self.top, tw) - 1);\n', '', 'nora'),
 ('each-row-from-the-start', 'nora/src/view.rs', '(next, first) = (rows.next(), false);', '(next, first) = (cells::rows(ed.text.line(row), tw as usize).find(|r| r.col >= shown.end.max(1)), false);', 'nora'),
 ('each-row-coloured', 'nora/src/view.rs', '        let part = Part { text: shown.text,', '        let classes = lang.line_classes(ed.text.line(row));\n        let part = Part { text: shown.text,', 'nora'),
 ('take-back-letters', 'nora/src/editor.rs', 'self.text.take_back(prefix_len);', 'for _ in 0..prefix_len { self.text.backspace(); }', 'nora'),
 ('take-back-one-more', 'nora/src/text.rs', 'let from = self.col.saturating_sub(n);\n        let line', 'let from = self.col.saturating_sub(n + 1);\n        let line', 'nora'),
 ('match-as-it-is', 'nora/src/editor.rs', 'self.text.find_letters(pat);', 'self.text.find_all(pat);', 'nora'),
 ('match-shares-a-letter', 'nora/src/text.rs', 'Some((_, end)) if end.0 == row && from <= end.1', 'Some((_, end)) if end.0 == row && from < end.1.min(0)', 'nora'),
 ('match-without-its-marks', 'nora/src/text.rs', 'letters.peek().map_or(hi.1, |l| l.end - 1);', 'hi.1;', 'nora'),
 ('delete-line-keeps-the-column', 'nora/src/text.rs', 'self.set_cursor(self.row, self.col);\n    }\n\n    /// The text spanning', 'self.col = self.col.min(self.char_len(self.row));\n    }\n\n    /// The text spanning', 'nora'),
 ('no-settling', 'nora/src/text.rs', '        if self.col > 0 {\n            self.col = textnav::group_end(self, (self.row, self.col - 1))', '        if false {\n            self.col = textnav::group_end(self, (self.row, self.col - 1))', 'nora'),
 ('no-settling-of-a-join', 'nora/src/text.rs', '            self.lines[self.row].push_str(&next);\n            self.settle();', '            self.lines[self.row].push_str(&next);', 'nora'),
 ('back-till-parts-a-letter', 'nora/src/editor.rs', 'textnav::group_end(&self.text, (row, i)).1 + 1', 'i + 1', 'nora'),
 ('edge-by-at',
  'nora/src/text.rs',
  'last: bool) -> usize {\n        let line = self.line(row);',
  'last: bool) -> usize {\n        let mut c = col;\n        while last && self.at(row, c + 1).is_some_and(textnav::joins) { c += 1; }\n        while !last && c > 0 && self.at(row, c).is_some_and(textnav::joins) { c -= 1; }\n        if row < usize::MAX { return c; }\n        let line = self.line(row);',
  'nora'),
 ('edge-joins-a-nul', 'nora/src/text.rs', 'let joined = |ch: char| ch != textnav::REST && textnav::joins(ch);', 'let joined = |ch: char| textnav::joins(ch);', 'nora'),
 ('tabs-stay', 'nora/src/cells.rs', 's.replace(\'\\t\', "    ")', 'String::from(s)', 'nora'),
 ('hover-keeps-tabs', 'nora/src/editor.rs', 'Some(cells::untabbed(&text));', 'Some(text.clone());', 'nora'),
 ('left-is-by-column', 'nora/src/view.rs', '.find(|l| l.cell + l.width > left)', '.find(|l| l.col >= left)', 'nora'),
 ('cut-half-is-drawn', 'nora/src/view.rs', 'None => (self.x, cells::Letter { text: " ", ..l }),', 'None => (self.x, l),', 'nora'),
 ('cursor-by-column', 'nora/src/view.rs', 'let cell = cells::before(ed.text.line(row), col);', 'let cell = col;', 'nora'),
 ('wrapped-cursor-by-column', 'nora/src/view.rs', 'let (sub, cell) = wrap::place(ed.text.line(row), col, tw);', 'let (sub, _) = wrap::place(ed.text.line(row), col, tw); let cell = col % tw.max(1) as usize;', 'nora'),
 ('cursor-on-a-half', 'nora/src/view.rs', 'Some(c) if c.is_rest() => (cur.0 - 1, cur.1),', '', 'nora'),
 ('box-by-letters', 'nora/src/view.rs', '.map(|s| cells::count(s))', '.map(|s| s.chars().count())', 'nora'),
 ('dots-behind-the-box', 'nora/src/view.rs', 'let keep = content_w.saturating_sub(3);', 'let keep = content_w;', 'nora'),
 ('b-short-row-runs-on', 'nora/src/cells.rs', 'usize::from(!self.last)', '0', 'nora'),
 ('b-short-wide-row-runs-on', 'nora/src/cells.rs', '        if self.last {\n            (self.end, behind)\n        } else {\n            on\n        }', '        (self.end, behind)', 'nora'),
 ('b-down-keeps-its-cell', 'nora/src/wrap.rs', '            (at, cell) = (Some((line, col)), over);\n            left -= 1;', '            let _ = over;\n            at = Some((line, col));\n            left -= 1;', 'nora'),
 ('b-up-keeps-its-cell', 'nora/src/wrap.rs', '            (at, cell) = (Some((line, col)), over);\n        }\n        left -= some;', '            let _ = over;\n            at = Some((line, col));\n        }\n        left -= some;', 'nora'),
 ('b-up-from-the-top', 'nora/src/wrap.rs', 'passed.iter().rev()', 'passed.iter()', 'nora'),
 ('b-down-skips-rows', 'nora/src/wrap.rs', '        skip = 0;\n', '', 'nora'),
 ('b-up-one-too-far', 'nora/src/wrap.rs', '.skip(above - some)', '.skip((above - some).saturating_sub(1))', 'nora'),
 ('b-append-over-the-end', 'nora/src/editor.rs', 'if col < self.text.char_len(row) {', 'if true {', 'nora'),
 ('b-lines-stay-where-they-were', 'nora/src/editor.rs', '(s.head.0 + is.0 - was.0, s.head.1)', 's.head', 'nora'),
 ('b-columns-stay-where-they-were', 'nora/src/editor.rs', '(is.0, is.1 + s.head.1 - was.1)', '(is.0, s.head.1)', 'nora'),
 ('b-carets-below-a-join-stay', 'nora/src/editor.rs', '            (was, is) = (s.head, self.text.cursor());', '            let at = (row, col);\n            (was, is) = (s.head, self.text.cursor());\n            if matches!(edit, MultiEdit::Backspace) && at.1 == 0 { *s = Sel { anchor: is, head: is }; (was, is) = ((0, 0), (0, 0)); continue; }', 'nora'),
 ('b-caret-too-far-right', 'nora/src/editor.rs', 'let mut head = s.head.min(next);', 'let mut head = s.head;', 'nora'),
 ('b-caret-inside-a-letter', 'nora/src/editor.rs', 'if textnav::group_start(&self.text, head) != head {', 'if false {', 'nora'),
 ('b-selection-by-first', 'nora/src/view.rs', 's.0 < (row, l.end)', 's.0 <= (row, l.col)', 'nora'),
 ('b-selection-stays-at-the-first', 'nora/src/view.rs', '        while spans.next_if(|s| s.1 < (row, l.col)).is_some() {}\n', '', 'nora'),
 ('b-caret-by-first', 'nora/src/view.rs', 'cols.peek().is_some_and(|c| *c < l.end)', 'cols.peek().is_some_and(|c| *c == l.col && l.width == 1)', 'nora'),
 ('b-caret-on-half-a-letter', 'nora/src/view.rs', 'if l.cell >= ed.left && cols', 'if cols', 'nora'),
 ('b-caret-behind-the-line', 'nora/src/view.rs', 'if here[here.len() - 1].head.1 >= ed.text.char_len(row) {', 'if false {', 'nora'),
 ('b-caret-walks-the-line', 'nora/src/view.rs', '            while cols.next_if(|c| *c < l.col).is_some() {}\n', '            while cols.next_if(|c| *c < l.col).is_some() { let _ = cells::before(line, l.col); let _ = cells::letters(line).count(); }\n', 'nora'),
 ('b-status-keeps-its-lines', 'nora/src/view.rs', '(Some(m), _) => (cells::one_line(m), ', '(Some(m), _) => (m.clone(), ', 'nora'),
 ('b-diagnostic-keeps-its-lines', 'nora/src/view.rs', '(cells::one_line(&d.message), style)', '(d.message.clone(), style)', 'nora'),
 ('b-box-keeps-its-tabs', 'nora/src/view.rs', '&cells::untabbed(words)', 'words', 'nora'),
 ('b-one-line-has-gaps', 'nora/src/cells.rs', '        .filter(|p| !p.is_empty())\n', '', 'nora'),
 ('command-by-letters', 'nora/src/view.rs', 'cells::count(cmd) as u16', 'cmd.chars().count() as u16', 'nora'),
 ('pen-goes-one', 'lib/kaua/src/encode.rs', 'vt::char_width(cell.symbol).max(1) as u16', '1', 'kaua'),
 ('rest-is-sent', 'lib/kaua/src/encode.rs', '        if cell.is_rest() {\n            continue;\n        }\n', '', 'kaua'),
 ('control-is-sent', 'lib/kaua/src/encode.rs', "let c = if c.is_control() { '?' } else { c };", 'let c = c;', 'kaua'),
 ('left-half-stays', 'lib/kaua/src/buffer.rs', "            self.content[i - 1].symbol = ' ';", '            let _ = i;', 'kaua'),
 ('right-half-stays', 'lib/kaua/src/buffer.rs', '        } else if self.content[next].is_rest() {', '        } else if false {', 'kaua'),
 ('second-right-half-stays', 'lib/kaua/src/buffer.rs', "                self.content[after].symbol = ' ';", '                let _ = after;', 'kaua'),
 ('half-at-the-edge', 'lib/kaua/src/buffer.rs', '            if w > max_x - cx {', '            if false {', 'kaua'),
 ('mark-is-a-cell', 'lib/kaua/src/buffer.rs', '            if w == 0 {\n', '            if w == 9 {\n', 'kaua'),
 ('mark-is-lost', 'lib/kaua/src/buffer.rs', 'one.unwrap_or(self.content[i].symbol)', 'self.content[i].symbol; let _ = one', 'kaua'),
 ('c1-is-sent', 'lib/kaua/src/encode.rs', "if c.is_control() { '?' }", "if c.is_ascii_control() { '?' }", 'kaua'),
 ('lone-mark-is-kept', 'lib/kaua/src/buffer.rs', 'if vt::char_width(self.content[i].symbol) == 0 {', 'if false {', 'kaua'),
 ('list-to-the-screens-edge', 'lib/kaua/src/widget.rs', 'buf.set_run(area.x, y, area.right(), self.items[idx], style);', 'buf.set_str(area.x, y, self.items[idx], style);', 'kaua'),
 ('words-to-the-screens-edge', 'lib/kaua/src/widget.rs', 'buf.set_run(area.x, area.y + row, area.right(), s, self.style);', 'buf.set_str(area.x, area.y + row, s, self.style);', 'kaua'),
 ('column-to-the-screens-edge', 'lib/kaua/src/widget.rs', 'buf.set_run(cx, y, colend, cell, style);', 'buf.set_str(cx, y, cell, style);', 'kaua'),
 ('label-to-the-screens-edge', 'lib/kaua/src/widget.rs', 'buf.set_run(lx, y, area.right(), tr.label, style);', 'buf.set_str(lx, y, tr.label, style);', 'kaua'),
 ('title-to-the-screens-edge', 'lib/kaua/src/widget.rs', 'buf.set_run(tx, area.y, tx.saturating_add(max), t, self.title_style);', 'buf.set_str(tx, area.y, t, self.title_style);', 'kaua'),
 ('bar-to-the-screens-edge', 'lib/kaua/src/widget.rs', 'buf.set_run(x, y, max_x, span.text, st);', 'buf.set_str(x, y, span.text, st);', 'kaua'),
 ('wrap-counts-letters', 'lib/kaua/src/widget.rs', 'let cells = vt::char_width(ch).min(w);', 'let cells = 1;', 'kaua'),
 ('right-counts-letters', 'lib/kaua/src/widget.rs', 'vt::str_width(self.right.text)', 'self.right.text.chars().count()', 'kaua'),
 ('center-counts-letters', 'lib/kaua/src/widget.rs', 'vt::str_width(self.center.text)', 'self.center.text.chars().count()', 'kaua')]

import os,subprocess,sys,re,time
crate,i,n=sys.argv[1],int(sys.argv[2]),int(sys.argv[3]); rows=[r for r in F if r[4]==crate]; bad=0
for r in rows:
    c=open('usr/'+r[1],encoding='utf-8').read().count(r[2])
    if c!=1: bad+=1; print('BAD place',r[0],c)
if bad or 'check' in sys.argv[4:]: print(len(rows),'places looked at, bad',bad); sys.exit(bad!=0)
host=re.search(r'host: (\S+)',subprocess.run(['rustc','-vV'],stdout=subprocess.PIPE,text=True).stdout).group(1)
E=dict(os.environ,CARGO_INCREMENTAL='0',CARGO_PROFILE_TEST_DEBUG='0',CARGO_PROFILE_DEV_DEBUG='0')
for name,f,a,b,_ in [('control',None,'','',crate)]+rows[i::n]:
    if f: s=open('usr/'+f,encoding='utf-8').read(); open('usr/'+f,'w',encoding='utf-8').write(s.replace(a,b))
    t0=time.time()
    try: o=subprocess.run(['cargo','test','--offline','--locked','--target',host,'--no-default-features','--lib','-p',crate],cwd='usr',env=E,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=420).stdout.decode('utf8','replace')
    except subprocess.TimeoutExpired as e: o=(e.stdout or b'').decode('utf8','replace')+'\nTIMED OUT\n'
    finally:
        if f: open('usr/'+f,'w',encoding='utf-8').write(s)
    red=re.findall(r'^test (\S+) \.\.\. FAILED',o,re.M); ran=re.findall(r'^test result: \w+\. (\d+) passed; (\d+) failed',o,re.M)
    ok=bool(ran) and bool(red)==bool(f); bad+=not ok
    print('ok ' if ok else 'BAD',name,ran,[x.split('::')[-1] for x in red][:6],f'{time.time()-t0:.0f} s',flush=True)
    if not ok: print(o[-5000:],flush=True)
    if name=='control' and not ok: break
print('END bad',bad); sys.exit(bad!=0)
