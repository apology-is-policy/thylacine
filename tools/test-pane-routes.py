#!/usr/bin/env python3
"""Actual route table and 9P media protocol, with named lifetime counterexamples."""
from pathlib import Path
import subprocess
import tempfile
root = Path(__file__).resolve().parent.parent
route = (root/'usr/halcyond/src/paneroute.rs').read_text()
s = (root/'usr/halcyond/src/paneplace.rs').read_text()
# Extract syscall-free production definitions, not a second protocol model.
body = s[s.index('const SRV_MSIZE:'):s.index('// The accepted endpoint')]
body += s[s.index('#[derive(Clone, Copy, PartialEq, Eq)]\nenum Class'):s.index('/// Once setup may have published')]
body += s[s.index('const _: () = assert!(core::mem::size_of::<PaneCompletedImage>'):s.index('// The desired route table')]
tests = r'''
#[cfg(test)] mod protocol_tests {
use super::*;
const FREE: Budget = Budget{limits:ImageLimits{new:64,kept:64},others_reserved:0,finished_bytes:0,residual_bytes:512,completion_slots:2};
fn call(p: &mut Protocol, r: &Routes, kind:u8, data:&[u8]) -> Vec<u8> {
 match ask(p,r,FREE,kind,data,&mut Vec::new()) { Disp::Reply(n)=>p.out_buf[..n].to_vec(), Disp::Fatal=>panic!("fatal"), _=>panic!("unexpected async reply") }
}
fn ask(p: &mut Protocol, r: &Routes, budget: Budget, kind:u8, data:&[u8], out:&mut Vec<PaneCompletedImage>) -> Disp {
 let mut frame = vec![0;7]; frame[4]=kind; frame[5]=23;
 frame.extend_from_slice(data); let n=frame.len() as u32; frame[..4].copy_from_slice(&n.to_le_bytes());
 p.dispatch(&frame,p9::peek_header(&frame).unwrap(),out,r,budget,&mut Diag::default())
}
fn walk(p:&mut Protocol,r:&Routes,from:u32,to:u32,names:&[&[u8]]) -> Vec<u8> {
 let mut b=from.to_le_bytes().to_vec();b.extend_from_slice(&to.to_le_bytes());b.extend_from_slice(&(names.len() as u16).to_le_bytes());
 for name in names {b.extend_from_slice(&(name.len() as u16).to_le_bytes());b.extend_from_slice(name);}
 call(p,r,p9::P9_TWALK,&b)
}
fn setup() -> (Protocol,Routes) {
 let mut r=Routes::empty();assert!(r.insert(10,7));let mut p=Protocol::new();p.version_done=true;
 assert!(p.fid_set(1,Node::Root,None));
 assert_eq!(walk(&mut p,&r,1,2,&[&paneroute::hex32(10)])[4],p9::P9_RWALK);
 assert_eq!(walk(&mut p,&r,2,3,&[b"place"])[4],p9::P9_RWALK);
 (p,r)
}
fn open(p:&mut Protocol,r:&Routes) -> Vec<u8> {
 let mut b=3u32.to_le_bytes().to_vec();b.extend_from_slice(&2u32.to_le_bytes());call(p,r,p9::P9_TLOPEN,&b)
}
fn piece(offset:u64,data:&[u8]) -> Vec<u8> {
 let mut b=3u32.to_le_bytes().to_vec();b.extend_from_slice(&offset.to_le_bytes());b.extend_from_slice(&(data.len() as u32).to_le_bytes());b.extend_from_slice(data);b
}
fn write(p:&mut Protocol,r:&Routes,offset:u64,data:&[u8]) -> Vec<u8> {call(p,r,p9::P9_TWRITE,&piece(offset,data))}
fn noent(reply:Vec<u8>) {assert_eq!(reply[4],p9::P9_RLERROR);assert_eq!(u32::from_le_bytes(reply[7..11].try_into().unwrap()),p9::E_NOENT);}
#[test] fn media_only_adapter_has_no_interaction_endpoint() {
 let (mut p,r)=setup();assert_eq!(walk(&mut p,&r,2,4,&[b"interaction"])[4],p9::P9_RLERROR);
 assert_eq!(walk(&mut p,&r,1,4,&[b"own"])[4],p9::P9_RLERROR);
}
#[test] fn reused_name_cannot_reopen_clone_walk_or_stat_old_fids() {
 let (mut p,mut r)=setup();r.remove_leaf(7);assert!(r.insert(10,7));
 noent(open(&mut p,&r));
 noent(walk(&mut p,&r,2,4,&[]));
 noent(walk(&mut p,&r,2,4,&[b".."]));
 noent(walk(&mut p,&r,2,4,&[b"place"]));
 let mut b=3u32.to_le_bytes().to_vec();b.extend_from_slice(&u64::MAX.to_le_bytes());
 noent(call(&mut p,&r,p9::P9_TGETATTR,&b));
 assert_eq!(call(&mut p,&r,p9::P9_TCLUNK,&3u32.to_le_bytes())[4],p9::P9_RCLUNK);
 assert_eq!(walk(&mut p,&r,1,3,&[&paneroute::hex32(10),b"place"])[4],p9::P9_RWALK);
 assert_eq!(open(&mut p,&r)[4],p9::P9_RLOPEN);
}
#[test] fn revoked_partial_upload_is_freed_and_never_retargeted() {
 let (mut p,mut r)=setup();assert_eq!(open(&mut p,&r)[4],p9::P9_RLOPEN);
 let mut h=inlinewire::PlaceHeader::argb(1,1);h.id=9;
 assert_eq!(write(&mut p,&r,0,&h.pack())[4],p9::P9_RWRITE);
 assert!(p.reserved()>0);r.remove_leaf(7);assert!(r.insert(10,7));
 noent(write(&mut p,&r,32,&[0;4]));assert_eq!(p.reserved(),0);
 let mut b=3u32.to_le_bytes().to_vec();b.extend_from_slice(&0u64.to_le_bytes());b.extend_from_slice(&64u32.to_le_bytes());
 noent(call(&mut p,&r,p9::P9_TREAD,&b));
}
#[test] fn a_piece_waits_for_finished_images_and_what_came_before_it_stays() {
 let (mut p,r)=setup();assert_eq!(open(&mut p,&r)[4],p9::P9_RLOPEN);
 let mut h=inlinewire::PlaceHeader::argb(2,1);h.id=9;let mut out=Vec::new();
 for budget in [Budget{completion_slots:0,..FREE},Budget{completion_slots:1,finished_bytes:4,..FREE}] {
  let waits=ask(&mut p,&r,budget,p9::P9_TWRITE,&piece(0,&h.pack()),&mut out);
  assert!(matches!(waits,Disp::Wait)&&p.out_buf.is_empty()&&p.reserved()==0);
 }
 assert_eq!(write(&mut p,&r,0,&h.pack())[4],p9::P9_RWRITE);
 assert_eq!(write(&mut p,&r,32,&[1,0,0,255])[4],p9::P9_RWRITE);
 let held=p.reserved();assert!(held>0);
 for budget in [Budget{completion_slots:0,..FREE},Budget{completion_slots:1,finished_bytes:4,..FREE}] {
  let waits=ask(&mut p,&r,budget,p9::P9_TWRITE,&piece(36,&[2,0,0,255]),&mut out);
  assert!(matches!(waits,Disp::Wait)&&out.is_empty()&&p.reserved()==held);
 }
 let last=ask(&mut p,&r,FREE,p9::P9_TWRITE,&piece(36,&[2,0,0,255]),&mut out);
 assert!(matches!(last,Disp::Reply(_))&&out.len()==1&&out[0].argb==[0xff000001,0xff000002]);
}
#[test] fn an_image_does_not_wait_for_a_transfer_beside_it() {
 let (mut p,r)=setup();assert_eq!(open(&mut p,&r)[4],p9::P9_RLOPEN);
 let mut h=inlinewire::PlaceHeader::argb(1,1);h.id=9;
 let said=ask(&mut p,&r,Budget{others_reserved:4,completion_slots:0,..FREE},p9::P9_TWRITE,&piece(0,&h.pack()),&mut Vec::new());
 assert!(matches!(said,Disp::Reply(11)));
 assert_eq!((p.out_buf[4],u32::from_le_bytes(p.out_buf[7..11].try_into().unwrap())),(p9::P9_RLERROR,p9::E_NOMEM));
}
#[test] fn completion_is_pinned_even_if_token_and_leaf_are_reused() {
 let (_,mut r)=setup();let image=PaneCompletedImage{route:*r.get(&10).unwrap(),leaf:7,id:9,w:1,h:1,argb:vec![0]};
 assert!(completion_route_current(&r,&image));r.remove_leaf(7);assert!(r.insert(10,7));
 assert!(!completion_route_current(&r,&image));
}
}
'''
tests += (root/'tools/fixtures/interaction-protocol.rs').read_text()
cases=[
 ('ignore-app-flush','body','self.application.as_mut().ok_or(())?.cancel(p.fid, ctx.owner).map_err(|_| ())?;', 'let _ = p.fid;', 'application_protocol_tests::flush_exact_park_retires_publish_and_late_receipt_cannot_bind'),
 ('block-cross-fid-unbind','body','let allowance = halcyond::servicewire::MAX_FRAME.saturating_sub(input_capacity);', 'if self.pending.is_some() { return self.err(tag, p9::E_BUSY); } let allowance = halcyond::servicewire::MAX_FRAME.saturating_sub(input_capacity);', 'application_protocol_tests::cross_fid_unbind_releases_park_without_waiting_for_check'),

 ('own-without-the-service','body','if (p.is_interaction() || p == Node::Own) &&','if p.is_interaction() &&','protocol_tests::media_only_adapter_has_no_interaction_endpoint'),
 ('own-is-a-pane-too','body','Node::OwnInteraction => Door::Own,','Node::OwnInteraction => Door::Pane(*routes.get(&10).unwrap()),','application_protocol_tests::own_admits_a_program_with_a_tile_and_no_pane'),
 ('retarget-live', 'route','return old.leaf == leaf','return true','paneroute::tests::live_route_cannot_be_retargeted'),
 ('duplicate-leaf', 'route','if self.slots.iter().flatten().any(|r| r.leaf == leaf)', 'if false','paneroute::tests::live_route_cannot_be_retargeted'),
 ('reuse-incarnation', 'route','self.next = next;', 'let _ = next;', 'paneroute::tests::coalesced_replacement_retires_even_identical_names'),
 ('name-only-fid', 'route','token == r.token && self.current(r)', 'token == r.token && self.contains_key(&token)', 'protocol_tests::reused_name_cannot_reopen_clone_walk_or_stat_old_fids'),
 ('lost-retirement', 'route','if !self.current(r) { retire(r); }','if false { retire(r); }','paneroute::tests::coalesced_replacement_retires_even_identical_names'),
 ('wait-drops-the-image','body','self.later = true;','self.accum = None; self.later = true;','protocol_tests::a_piece_waits_for_finished_images_and_what_came_before_it_stays'),
 ('finished-images-uncounted','body','budget.finished_bytes as u64','0','protocol_tests::a_piece_waits_for_finished_images_and_what_came_before_it_stays'),
 ('wait-for-a-transfer','body','Room::No => {','Room::No if false => {}\n            _ => {\n                self.later = true;','protocol_tests::an_image_does_not_wait_for_a_transfer_beside_it'),
 ('name-only-completion', 'body','image.leaf == image.route.leaf && routes.current(image.route)','routes.contains_key(&image.route.token)','protocol_tests::completion_is_pinned_even_if_token_and_leaf_are_reused'),
]
with tempfile.TemporaryDirectory(prefix='thyla-route-') as tmp:
 out=Path(tmp)
 def build(args):
  r=subprocess.run(['rustc','--edition=2021',*args],capture_output=True,text=True);assert r.returncode==0,r.stdout+r.stderr
 inline=out/'libinlinewire.rlib';build(['--crate-type=lib','--crate-name=inlinewire',str(root/'usr/lib/inlinewire/src/lib.rs'),'-o',str(inline)])
 def run(name, area=None, before=None, after=None, test=None):
  rsrc,bsrc=route,body
  if area:
   src={'route':route,'body':body}[area];assert src.count(before)==1,(name,'ambiguous mutation')
   if area=='route':rsrc=src.replace(before,after)
   else:bsrc=src.replace(before,after)
  rp=out/(name+'-route.rs');rp.write_text(rsrc)
  prefix='extern crate alloc;\nextern crate self as libhalcyon;\nuse alloc::vec::Vec;\n'
  prefix+='pub mod layout { pub const MAX_PANES: usize = 32; }\n'
  for module in ['interaction_wire','interaction_body','interaction_frame','interaction_control','interaction_events']:
   prefix+=f'#[path="{root}/usr/lib/libhalcyon/src/{module}.rs"] mod {module};\n'
  for module in ['spare','short','application','apprecord','clipboard','clipbroker','controllers','interaction','hostbindings']:
   prefix+=f'#[path="{root}/usr/halcyond/src/{module}.rs"] mod {module};\n'
  prefix+='const CONNECTION_SLOTS: usize = 38;\nuse application::{Application, Context as AppContext, WriteResult};\nuse interaction_wire::Failure;\n'
  for module,path in [('paneroute',rp),('p9',root/'usr/lib/ninep/src/lib.rs'),('inlineaccum',root/'usr/halcyond/src/inlineaccum.rs'),('servicewire',root/'usr/halcyond/src/servicewire.rs')]:
   prefix+=f'#[path="{path}"] mod {module};\n'
  prefix+='extern crate self as halcyond;\nuse paneroute::{Door,Node,Quiet,Route,Routes};\nuse inlineaccum::{AccumStep,ImageLimits,PlaceAccum,Room};\n'
  src=out/(name+'.rs');src.write_text(prefix+bsrc+tests);exe=out/name
  build(['--test',str(src),'--extern','inlinewire='+str(inline),'-o',str(exe)])
  r=subprocess.run([str(exe)]+([test,'--exact'] if test else []),capture_output=True,text=True);text=r.stdout+r.stderr
  if test:
   assert r.returncode!=0 and 'assertion' in text and '1 failed' in text,text
   print(name+': intended assertion failure at '+test,flush=True)
  else:
   assert r.returncode==0,text;print(text,flush=True)
 run('clean')
 for case in cases:run(*case)
