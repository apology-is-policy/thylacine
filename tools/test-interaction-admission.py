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
def run(name, body, selected=None, negative=False):
    src = out/(name+'.rs'); src.write_text(body)
    binary = out/(name+'-test')
    r = subprocess.run(['rustc','--edition=2021','--test',str(src),'-o',str(binary)], capture_output=True, text=True)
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
 ('seat','if self.interaction_seat != Some(seat) {','if false {','seat_generation_change_between_loop_and_request_revokes_context'),
 ('surface','!= Some((b.surface, b.generation))','!= Some((b.surface, self.surface.gen))','surface_reuse_retires_watch_and_binding'),
 ('context','c.subject == r.subject && c.epoch < r.epoch','c.subject == r.subject','publish_generation_and_context_replay_refused'),
 ('owner-session','if conn == 0 || !self.session_declared(conn) {\n            return Err','if false {\n            return Err','an_owner_binds_only_with_a_tile_it_made_itself'),
 ('owner-tile','if !self.owner_has_tile(conn, r.subject) {','if false {','an_owner_binds_only_with_a_tile_it_made_itself'),
 ('owner-terminal',' && s.owner_conn != conn','','an_owner_binds_only_with_a_tile_it_made_itself'),
 ('owner-focus','if same != r || !focused {','if same != r {','an_owner_is_admitted_on_any_of_its_tiles_and_on_no_other'),
 ('owner-scope','if same != r || !focused {','if !focused {','an_owner_is_admitted_on_any_of_its_tiles_and_on_no_other'),
 ('owner-generation','o.bound.controller >= r.controller','o.bound.controller > r.controller','a_later_registration_replaces_an_owner_s_and_an_earlier_one_is_refused'),
 ('owner-second','held(o) && o.bound.subject == r.subject','false','a_later_registration_replaces_an_owner_s_and_an_earlier_one_is_refused'),
 ('owner-forever','|| !self.owner_has_tile(o.conn, o.bound.subject)','','an_owner_ends_with_its_last_tile_and_with_its_session'),
 ('owner-orphan','!self.session_declared(o.conn) || ','','an_owner_ends_with_its_last_tile_and_with_its_session'),
 ('owner-each-tile','if had && !has {','if had {','an_owner_loses_the_focus_when_the_last_of_its_tiles_does'),
 ('owner-stale-focus','.unwrap().focused = has;','.unwrap().focused |= has;','an_owner_loses_the_focus_when_the_last_of_its_tiles_does'),
 ('terminal-focus','if core::mem::replace(&mut b.focused, has) && !has {','if false {','ordered_producer_replays_decision_without_repeating_kernel_authority'),
 ('terminal-unfocused','focused: self.layout.focused_surface() == Some(surface),','focused: false,','ordered_producer_replays_decision_without_repeating_kernel_authority'),
 ('silent-refocus','self.layout.focus(slot);\n        self.interaction_focus();','self.layout.focus(slot);','a_focus_that_the_layout_moves_itself_and_gives_back_is_told'),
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
