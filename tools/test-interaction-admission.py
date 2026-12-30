#!/usr/bin/env python3
"""Test the actual compositor admission body with controlled boundary adapters.

Also compile the actual connection-ID method and surface-incarnation advance,
and require named assertion failures for deliberate admission mutations.
No syscall/runtime or graphical success is inferred from this host fixture.
"""
from pathlib import Path
import argparse
import json
import shutil
import subprocess
import tempfile
ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--out', type=Path)
args = parser.parse_args()
out = (args.out or Path(tempfile.mkdtemp(prefix='hi-admission-'))).resolve()
out.mkdir(parents=True, exist_ok=True)
fixture = (ROOT/'tools/host-tests/interaction-admission.rs').read_text()
fixture = fixture.replace('../../usr/', str(ROOT/'usr')+'/')
source = (ROOT/'usr/tapestryd/src/interaction.rs').read_text()
results = []
unstated = []     # faults that no assertion of their test names
def run(name, body, selected=None, negative=False, beside=()):
    src = out/(name+'.rs'); src.write_text(body)
    binary = out/(name+'-test')
    r = subprocess.run(['rustc','--edition=2021','--test',str(src),'-o',str(binary),*beside], capture_output=True, text=True)
    (out/(name+'-compile.log')).write_text(r.stdout+r.stderr)
    assert r.returncode == 0, f'{name}: compilation failed'
    r = subprocess.run([str(binary)]+([selected,'--exact'] if selected else []), capture_output=True, text=True)
    (out/(name+'.log')).write_text(r.stdout+r.stderr)
    if negative:
        if not (r.returncode != 0 and selected+' ... FAILED' in r.stdout and '1 failed' in r.stdout and 'assertion' in r.stdout):
            unstated.append(name+': '+r.stdout[-600:])
    else:
        assert r.returncode == 0, name+': '+r.stdout[-1500:]
    results.append(dict(name=name, exit=r.returncode, intended_failure=negative))
run('admission', fixture)
server = (ROOT/'usr/tapestryd/src/server.rs').read_text()
# The one place that every change of the layout comes by; what follows it can return early.
after = server[server.index('    fn reconcile(&mut self) {\n'):].split('\n')[1]
assert after.strip() == 'self.interaction_sweep();', 'the focus is not followed where the layout changes'
body = server[server.index('    fn reconcile(&mut self) {\n'):]; body = body[:body.index('\n    }\n')]
# A press counts where it is handed to a surface, and nothing else does: the two functions that
# hand one over, as they are, with the keymap's own list of modifiers.
def method_of(text, head):
    body = text[text.index(head):]
    return body[:body.index('\n    }\n')+7]
given = method_of(server, '    fn push_key(')+method_of(server, '    fn push_btn(')
assert server.count('self.interaction_touched(') == 2 and given.count('self.interaction_touched(') == 2, 'something else counts as a press'
assert server.count('self.push_key(') == server.count('self.push_key(n, code, value, rune, mods);') == 2, 'a key is handed on as another event'
PRESS = '''#![allow(dead_code)]
mod tapestryd { pub use lictor::keymap; }
const TEV_KEY: u16 = 1;
const TEV_PTR_BTN: u16 = 2;
struct Tevent { kind: u16, code: u16, value: u32, rune: u32, mods: u16, flags: u16, tick: u64 }
#[derive(Default)]
struct Comp { tick: u64, touched: Vec<usize>, given: usize }
impl Comp {
    fn interaction_touched(&mut self, n: usize) { self.touched.push(n); }
    fn push_event(&mut self, _: usize, e: Tevent) -> bool { let _ = (e.kind, e.code, e.value, e.rune, e.mods, e.flags, e.tick); self.given += 1; true }
    fn retire(&mut self, _: usize) {}
GIVEN}
#[test]
fn a_press_of_a_key_or_a_button_counts_and_nothing_else() {
    // Shift, Control, Alt and Super, left and right, by their numbers.
    let held = [42, 54, 29, 97, 56, 100, 125, 126];
    for code in 0..768u16 {
        for value in 0..3 {
            let mut c = Comp::default();
            c.push_key(7, code, value, 0, 0);
            let want: &[usize] = if value == 1 && !held.contains(&code) { &[7] } else { &[] };
            assert_eq!((c.touched.as_slice(), c.given), (want, 1), "key {code}, value {value}");
        }
    }
    for pressed in [false, true] {
        let mut c = Comp::default();
        c.push_btn(7, 0x110, pressed, 0);
        assert_eq!((c.touched.len(), c.given), (pressed as usize, 1), "a button, {pressed}");
    }
}
'''
# The keymap reads the layouts, and the layouts the keymap: the two as the crate that they are of.
keys = out/'keys.rs'
keys.write_text('#![allow(dead_code)]\nextern crate alloc;\n'+''.join(f'#[path = "{ROOT}/usr/lictor/src/{m}.rs"] pub mod {m};\n' for m in ('keymap', 'layout')))
r = subprocess.run(['rustc','--edition=2021','--crate-type=rlib','--crate-name=lictor',str(keys),'-o',str(out/'liblictor.rlib')], capture_output=True, text=True)
(out/'keys-compile.log').write_text(r.stdout+r.stderr)
assert r.returncode == 0, 'the keymap and the layouts: compilation failed'
KEYS = ('--extern', f'lictor={out}/liblictor.rlib')
counts = 'a_press_of_a_key_or_a_button_counts_and_nothing_else'
run('press', PRESS.replace('GIVEN', given), beside=KEYS)
for name, old, new in (
 ('press-chord', ' && !tapestryd::keymap::is_modifier(code)', ''),
 ('press-repeat', 'if value == 1 &&', 'if value != 0 &&'),
 ('press-release', 'if pressed {', 'if true {'),
):
    assert given.count(old) == 1, (name, given.count(old))
    run(name, PRESS.replace('GIVEN', given.replace(old, new)), counts, True, KEYS)
main = (ROOT/'usr/tapestryd/src/main.rs').read_text()
seat = main[main.index('    fn seat_read('):]; seat = seat[:seat.index('\n    }\n')]
assert seat.count('self.comp.interaction_on_seat(seat.0);') == 2, 'a key can come before its seat is known'
# Either of these covers for the other in most orders, so nobody would miss one.
assert 'Reading::Resumed => {\n                self.comp.interaction_suspend();' in seat, 'a seat that is back keeps what was before'
assert 'if epoch.away() {\n                self.comp.interaction_suspend();' in main, 'a trusted screen begins and nothing ends'
# A virtual keyboard says "down" again for a key that is held; a repeat is none of a press.
drain = (ROOT/'usr/lictor/src/backend/seat.rs').read_text()
assert 'if input.keyboard { event.value = keymap::key_value(event.value, *held); }\n            *held = event.value != 0;' in drain, 'a held key is pressed again and again'
places = (ROOT/'usr/halcyond/src/paneplace.rs').read_text()
assert 'a.may_register(place);\n        }\n        let result = self.protocol.dispatch_with(' in places, 'a registration is taken without a place for it'
assert 'self.refocus(' in body and 'self.layout.focus(' not in body, 'reconcile moves the focus and tells nobody'
a = server.index('    pub fn next_conn_id(')
b = server.index('\n    }',a)+6
method = server[a:b]
a = server.index('    fn mint(')
b = server.index('        self.surfaces[n] = ',a)
advance = next(line.strip() for line in server[a:b].splitlines() if 'self.gen_seq =' in line)
run('identity', 'struct Comp {conn_seq:u64,gen_seq:u32}\nimpl Comp {\n'+method+'\nfn next_gen(&mut self)->Option<()> {\n'+advance+'\nSome(())}}\n'+'''
#[test] fn exhaustion_never_reuses_identity() {
 let mut c=Comp{conn_seq:u64::MAX-1,gen_seq:u32::MAX-1};
 assert_eq!(c.next_conn_id(),Some(u64::MAX));
 assert_eq!(c.next_conn_id(),None);assert_eq!(c.next_conn_id(),None);
 assert_eq!(c.next_gen(),Some(()));assert_eq!(c.gen_seq,u32::MAX);
 assert_eq!(c.next_gen(),None);assert_eq!(c.next_gen(),None);
 assert_eq!(c.gen_seq,u32::MAX);
}
''')
for name,old,new,selected in [
 ('host','if s.binder_pid != r.binder_pid {','if false {','only_declared_exact_surface_and_real_host'),
 ('focus','if self.layout.focused_surface() != Some(surface) {','if false {','background_and_wrong_context_never_reach_kernel_check'),
 ('failed-ack','b.context = None;\n            b.id.acknowledge','b.id.acknowledge','failed_replacement_revokes_old_context'),
 ('seat','if self.interaction_seat != Some(generation) {','if false {','seat_generation_change_between_loop_and_request_revokes_context'),
 ('surface','!= Some((b.surface, b.generation))','!= Some((b.surface, self.surface.gen))','surface_reuse_retires_watch_and_binding'),
 ('context','c.subject == r.subject && c.epoch < r.epoch','c.subject == r.subject','publish_generation_and_context_replay_refused'),
 ('owner-session','if conn == 0 || !self.session_declared(conn) {\n            return Err','if false {\n            return Err','an_owner_binds_only_with_a_tile_it_made_itself'),
 ('owner-tile','if !self.owner_has_tile(conn, r.subject) {','if false {','an_owner_binds_only_with_a_tile_it_made_itself'),
 ('owner-terminal',' && s.owner_conn != conn','','an_owner_binds_only_with_a_tile_it_made_itself'),
 ('owner-scope','if same != r || ','if ','an_owner_is_admitted_on_any_of_its_tiles_and_on_no_other'),
 ('owner-focus','|| !focused || ','|| ','a_press_in_a_terminal_of_the_session_is_no_owner_s'),
 ('owner-untouched',' || self.touched != r.subject','','an_owner_is_admitted_only_after_a_press_since_it_got_the_focus'),
 ('owner-touched-by-any','if focused != 0 && made_by(n) == focused {','if focused != 0 {','an_owner_is_admitted_only_after_a_press_since_it_got_the_focus'),
 ('owner-touched-in-one-tile','if focused != 0 && made_by(n) == focused {','if self.layout.focused_surface() == Some(n) {','an_owner_is_admitted_only_after_a_press_since_it_got_the_focus'),
 ('owner-touched-for-good','.map(|s| s.owner_peer) != Some(self.touched) {','.map(|s| s.owner_peer).is_none() && false {','an_owner_is_admitted_only_after_a_press_since_it_got_the_focus'),
 ('owner-seat-each-time','if self.interaction_seat != Some(generation) {','if true {','a_press_does_not_outlive_the_seat'),
 ('owner-touched-over-the-seat','self.touched = 0;\n        for b in','for b in','a_press_does_not_outlive_the_seat'),
 ('owner-generation','o.bound.controller >= r.controller','o.bound.controller > r.controller','a_later_registration_replaces_an_owner_s_and_an_earlier_one_is_refused'),
 ('owner-second','held(o) && o.bound.subject == r.subject','false','a_later_registration_replaces_an_owner_s_and_an_earlier_one_is_refused'),
 ('owner-forever','|| !self.owner_has_tile(o.conn, o.bound.subject)','','an_owner_ends_with_its_last_tile_and_with_its_session'),
 ('owner-orphan','!self.session_declared(o.conn) || ','','an_owner_ends_with_its_last_tile_and_with_its_session'),
 ('owner-each-tile','if had && !has {','if had {','an_owner_loses_the_focus_when_the_last_of_its_tiles_does'),
 ('owner-stale-focus','            o.focused = has;','            o.focused |= has;','an_owner_loses_the_focus_when_the_last_of_its_tiles_does'),
 ('terminal-focus','if core::mem::replace(&mut b.focused, has) && !has {','if false {','ordered_producer_replays_decision_without_repeating_kernel_authority'),
 ('terminal-unfocused','focused: self.layout.focused_surface() == Some(surface),','focused: false,','a_terminal_that_is_bound_with_the_focus_is_told_of_its_first_loss'),
 ('silent-refocus','self.layout.focus(slot);\n        self.interaction_focus();','self.layout.focus(slot);','a_focus_that_the_layout_moves_itself_and_gives_back_is_told'),
 ('press-outlives-a-moved-focus','self.layout.focus(slot);\n        self.interaction_focus();','self.layout.focus(slot);\n        let t = self.touched; self.interaction_focus(); self.touched = t;','a_focus_that_the_layout_moves_itself_and_gives_back_is_told'),
 ('owner-gain-untold','} else if gained {','} else if false {','the_session_hears_which_tile_of_a_program_has_the_focus'),
 ('owner-gain-each-time','core::mem::replace(&mut o.told, leaf) != leaf && has','has','the_session_hears_which_tile_of_a_program_has_the_focus'),
 ('owner-gain-at-the-next-change','        comp.interaction_focus();\n        Ok(())','        Ok(())','the_session_hears_which_tile_of_a_program_has_the_focus'),
 ('owner-seat','self.owners.fill_with(|| None);','','an_owner_does_not_outlive_the_seat_or_its_stream'),
 ('owner-stream','if o.as_ref().is_some_and(|o| o.conn == conn) {\n                *o','if false {\n                *o','an_owner_does_not_outlive_the_seat_or_its_stream'),
]:
    assert source.count(old) == 1, (name, source.count(old))
    mutated = out/(name+'-body.rs'); mutated.write_text(source.replace(old,new,1))
    run(name, fixture.replace(str(ROOT/'usr/tapestryd/src/interaction.rs'),str(mutated)),selected,True)
assert not unstated, '\n'.join(unstated)
(out/'results.json').write_text(json.dumps(results,indent=2)+'\n')
print('PASS: admission and identity tests;', sum(r['intended_failure'] for r in results), 'named counterexamples. Evidence:',
      out if args.out else 'discarded (--out DIR keeps it)')
if not args.out:
    shutil.rmtree(out, ignore_errors=True)   # a failure asserts above and leaves it
