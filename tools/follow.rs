    #[test]
    fn dbg_x() {
        use core::cmp::Ordering;
        let env = |k: &str, d: u32| std::env::var(k).ok().and_then(|s| s.parse::<u32>().ok()).unwrap_or(d);
        let inst = libhalcyon::instrument::Bundle::builtin(libhalcyon::instrument::Profile::Instrument);
        for seed in env("FROM", 1)..env("FROM", 1) + env("MANY", 1) {
            let mut rng = seed.wrapping_mul(0x9E37_79B9) | 1;
            let mut next = |k: u32| { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; (rng >> 7) % k };
            let scale = [100, 100, 150, 200][next(4) as usize];
            let sheet = if next(2) == 0 { crate::layout::daylight_sheet(scale) } else { crate::layout::sheet_for(&inst, scale, 1280) };
            let mut gs = GlyphSource::new_vendored(1024);
            let mut cart = Cartoon::new();
            let (cols, rows) = (8 + next(60) as usize, 2 + next(30) as usize);
            let mut v = vt::Vt::with_palette(cols, rows, sheet.theme.terminal);
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            let mut t = Tile::new(cols, rows, sheet.theme.terminal);
            if next(4) == 0 { t.set_content_budget(400_000 + next(400_000) as usize); }
            let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
            let mut said = z("zone;k=prompt") + "$ ";
            let mut pics = 0u32;
            for c in 0..1 + next(5) {
                let mut o = String::new();
                for k in 0..next(12) {
                    let l = alloc::format!("c{c}l{k}");
                    o += &match next(20) {
                        0..=3 => alloc::format!("{l} x\r\n"),
                        4 => "\r\n".repeat(1 + next(5) as usize),
                        5 => alloc::format!("{l} {}\r\n", "long ".repeat(6 + next(90) as usize)),
                        6 => alloc::format!("{}{l} head{}\r\n", z("hdr;level=1"), z("/hdr")),
                        7 => z("pre") + &(0..1 + next(40)).map(|j| if next(5) == 0 { String::from("\r\n") } else { alloc::format!("{l} p{j}\r\n") }).collect::<String>() + &z("/pre"),
                        8 | 9 => {
                            let (cs, hdr) = ([ "ll", "lr", "l", "lrlr", "rcl"][next(5) as usize], next(2));
                            let mut s = z(&alloc::format!("table;cols={cs};hdr={hdr}"));
                            for r in 0..1 + next(30) {
                                s += &z("row");
                                for q in 0..cs.len() { s += &(z("cell") + &(if next(4) == 0 { String::new() } else { alloc::format!("{r}.{q}") }) + &z("/cell") + " "); }
                                s += &(z("/row") + "\r\n");
                            }
                            s + &z("/table")
                        }
                        10 | 11 | 12 => { pics += 1; z(&alloc::format!("obj;type=inline-image;ref={pics:032x}")) + ["caption", "a caption of many words that is long enough to wrap in a narrow tile", " "][next(3) as usize] + &z("/obj") + "\r\n" }
                        13 => z("aside") + &alloc::format!("{l} aside\r\n\r\nmore\r\n") + &z("/aside"),
                        14 => z("rule"),
                        15 => z("/zone") + &z("zone;k=output"),
                        16 => String::from("\x1b[H\x1b[2J"),
                        17 => alloc::format!("{l} tail\r\n\r\n\r\n\r\n\x1b[{}A", 1 + next(3)),
                        18 => alloc::format!("\x1b[{};{}H", 1 + next(rows as u32), 1 + next(cols as u32)),
                        _ => (0..next(60)).map(|j| alloc::format!("{l} m{j}\r\n")).collect(),
                    };
                }
                let part = seam_command(&alloc::format!("c{c}p"), &o).replace("code=0", &alloc::format!("code={}", next(2)));
                said += &part;
            }
            let end = if next(3) == 0 { said.len() * (50 + next(50) as usize) / 100 } else { said.len() };
            seam_step(&mut t, &mut p, &mut v, &said.as_bytes()[..end]);
            if t.mode == ScreenMode::AltScreen { continue; }
            for i in 1..=pics {
                let (w, h) = (1 + next(40), [1, 5, 44, 59, 60, 61, 90, 300, 900, 1500][next(10) as usize]);
                if next(6) > 0 { t.place_image(i as u128, w, h, vec![0xFF33_6699; (w * h) as usize]); }
            }
            let fate = next(6);
            t.fate = match fate { 0 => crate::chrome::Fate::Ended(3), 1 => crate::chrome::Fate::Disconnected, _ => crate::chrome::Fate::Live };
            let w = 40 + next(700) as usize;
            let h = [1, 20, 33, 45, 60, 60, 90, 120, 200, 400, 700][next(11) as usize] as usize;
            let flat = Rows::of(&t.scrollback, t.grid.dims().1);
            let what = alloc::format!("seed {seed} scale {scale} {:?} grid {cols}x{rows} view {w}x{h} fate {fate} pinned {} rows {} blocks {}", sheet.profile, t.pinned, flat.len(), t.scrollback.frozen_blocks().len());
            // (1) against every row's place, as the paint takes it
            let (mut su0, mut unplaced) = (0, 0);
            let content = t.render(&mut cart, w, h, &mut gs, &sheet, &mut su0, None);
            let (strip, ended) = t.ends(&sheet, &mut gs);
            let viewh = h as i32 - strip;
            if viewh < 1 { continue; }
            let _ = content;
            let mut spans: Vec<Option<(i32, i32)>> = Vec::new();
            let height;
            {
                let flow = t.flow(w, viewh, ended.map_or(0, |(_, lh)| lh), &sheet, &mut gs);
                height = flow.height;
                for i in 0..flat.len() {
                    let m = selection_mark(&t.scrollback, &flat, &crate::select::Sel::at(i, crate::select::Stamp::default()));
                    let s = m.as_ref().and_then(|m| t.span_of(m, &flow, &sheet, &mut gs));
                    if s.is_none() && !m.is_some_and(|m| m.block == GRID_KEY) { unplaced += 1; }
                    spans.push(s);
                }
            }
            let (mut held, mut between, mut edges) = (0, 0, 0);
            for _ in 0..24 {
                let top = (height - viewh).max(0);
                let at = match next(5) { 0 => 0, 1 => top, 2 => top + 77, _ => next(top.max(1) as u32) as i32 };
                let su = at.clamp(0, top);
                let near = |s: (i32, i32)| bring_into_view(su, height - s.0 - s.1, s.1, viewh);
                let pull: Vec<Option<Ordering>> = spans.iter().map(|s| s.map(|s| near(s).cmp(&su))).collect();
                // the order of the rows
                for win in spans.iter().flatten().collect::<Vec<_>>().windows(2) {
                    assert!(win[0].0 <= win[1].0 && win[0].0 + win[0].1 <= win[1].0 + win[1].1, "ORDER {:?} {what}", win);
                }
                for _ in 0..12 {
                    let c = next(flat.len() as u32) as usize;
                    let mut got = at;
                    // Any view that has the cursor's row in it, or for one that shows nothing any at all.
                    let any = if next(2) == 0 { su } else { next(top.max(1) as u32) as i32 };
                    let was = spans[c].map_or(any, |(y, sh)| bring_into_view(any, height - y - sh, sh, viewh).clamp(0, top));
                    if was == at { continue; }
                    let to = t.follow(w, h, &mut gs, &sheet, was, &mut got, &flat, c, None).unwrap_or(c);
                    let what = alloc::format!("{what} at {at} (su {su}, top {top}) from {c} {:?} to {to} {:?}, view now {got}, was {was}", spans[c], spans[to]);
                    let Some(from) = pull[c] else { continue };
                    if from == Ordering::Equal { assert!(to == c && got == su, "STAYS {what}"); continue; }
                    let mut i = c as i64; let step = if from == Ordering::Less { -1 } else { 1 };
                    let mut want = None;
                    loop { i += step; if i < 0 || i >= flat.len() as i64 { break; } match pull[i as usize] { Some(o) if o != from => { want = Some(i as usize); break; } _ => {} } }
                    let edge = near(spans[c].unwrap());
                    let on_the_way = |at: i32| was.min(su) < at && at < was.max(su);
                    let far = want.map(|n| near(spans[n].unwrap()));
                    let leap = |f: i32| f.abs_diff(was) > viewh.max(0) as u32;
                    // at the row before the next one
                    if want.is_some_and(|n| n != to) && pull[to] == Some(from) {
                        let n = want.unwrap() as i64;
                        let mut b = n - step;
                        while pull[b as usize].is_none() { b -= step; }
                        if to == c { held += 1; } else { between += 1; }
                        assert!(b == to as i64 && got == near(spans[to].unwrap()), "BETWEEN {what} want {b}");
                        assert!(on_the_way(got) && !leap(su) && far.is_some_and(leap), "TOO SOON {what} want {want:?} {far:?}");
                        continue;
                    }
                    if !leap(su) && far.is_some_and(leap) {
                        let b = want.unwrap() as i64 - step;
                        if let (Some(o), Some(s)) = (pull[b as usize], spans[b as usize]) { assert!(o != from || !on_the_way(near(s)), "PASSED {what} want {want:?} {far:?}, {b} is before it"); }
                    }
                    let last = if from == Ordering::Less { 0 } else { flat.len() - 1 };
                    let want = want.unwrap_or(last);
                    let flat_at_the_edge = (want.min(to)..=want.max(to)).all(|i| i == to || spans[i].is_none_or(|(y, h)| h == 0 && (y == height - su - viewh || y == height - su)));
                    if to != want && flat_at_the_edge { edges += 1; } else if to != want {
                        assert!(pull[to].is_none(), "ROW {what} want {want} {:?}", spans[want]);
                        let (a, b) = (to.min(want), to.max(want));
                        assert!((a + 1..b).all(|i| pull[i].is_none()), "FAR {what} want {want}");
                    } else if let Some(s) = spans[to] { assert_eq!(got, near(s), "VIEW {what}"); }
                    // the paint leaves it
                    let mark = selection_mark(&t.scrollback, &flat, &crate::select::Sel::at(to, crate::select::Stamp::default()));
                    let mut after = got;
                    t.render(&mut cart, w, h, &mut gs, &sheet, &mut after, mark);
                    assert_eq!(after, got, "PAINT {what}");
                }
            }
            if unplaced > 0 { std::eprintln!("UNPLACED {unplaced} {what}"); }
            std::eprintln!("STOPS {held} {between} {edges}");
            // (2) the whole way up and down
            let step = 3 * gs.mono_cell().1;
            let mut sel = crate::select::Sel::at((flat.len() - t.grid.dims().1 + t.grid.cursor().0).min(flat.len() - 1), crate::select::Stamp::of(&t.scrollback, &flat));
            let mut su = 0;
            let mark = selection_mark(&t.scrollback, &flat, &sel);
            let mut content = t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, mark);
            for up in [true, false] {
                let top = (content - viewh).max(0);
                if viewh < step || top / step > 250 { break; }
                let mut seen = vec![false; (top + viewh) as usize + 1];
                let mut n = 0;
                let start = (top - su).max(0) as usize;
                if up { seen[start + viewh as usize..].fill(true); } else { seen[..start].fill(true); }
                let mut stuck = None;
                let mut way: Vec<(i32, i32, i32, usize, usize)> = Vec::new();
                loop {
                    seen[(top - su).max(0) as usize..][..viewh as usize].fill(true);
                    if su == if up { top } else { 0 } { break; }
                    let was = su;
                    su = (su + if up { step } else { -step }).max(0);
                    let ask = su;
                    let to = t.follow(w, h, &mut gs, &sheet, was, &mut su, &flat, sel.cursor(), None).unwrap_or(sel.cursor());
                    way.push((was, ask, su, sel.cursor(), to));
                    sel.go(to);
                    let mark = selection_mark(&t.scrollback, &flat, &sel);
                    content = t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, mark);
                    assert_eq!(top, (content - viewh).max(0), "HEIGHT {what}");
                    if if up { su <= was } else { su >= was } { stuck = Some((was, to)); seen[(top - su).max(0) as usize..][..viewh as usize].fill(true); break; }
                    n += 1; assert!(n < 100_000);
                }
                let flow = whole_flow(&t, t.painted.width, &sheet, &mut gs);
                for ((_, laid), &(_, y, _)) in flow.iter().zip(t.frame.iter()) {
                    let y = y - strip + top - su;
                    if top == 0 { break; }
                    for (py, ph) in laid.lines.iter().filter(|l| l.src_item != usize::MAX).map(|l| (l.y, l.h)).chain(laid.pictures.iter().map(|p| (p.y, p.h))) {
                        let of = (y + py).max(0) as usize..((y + py + ph).max(0) as usize).min(seen.len());
                        assert!(of.start >= of.end || seen[of.clone()].iter().all(|&s| s), "UNSEEN {what} up {up}: {of:?} step {step} top {top} stuck {stuck:?} near {:?}", way.iter().filter(|x| { let v = top - x.2; v < of.end as i32 + 200 && v + viewh > of.start as i32 - 200 }).map(|x| alloc::format!("{}+{}->{} view {}..{} row {}{:?}->{}{:?}", x.0, x.1 - x.0, x.2, top - x.2, top - x.2 + viewh, x.3, spans[x.3], x.4, spans[x.4])).collect::<Vec<_>>());
                    }
                }
            }
        }
    }

