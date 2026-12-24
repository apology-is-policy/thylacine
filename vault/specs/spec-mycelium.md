---
id: spec-mycelium
type: spec
title: "mycelium.tla"
models: [sub-kernel-mycelium, sub-kernel-handle]
pins: [inv-i32]
cfgs:
  - "mycelium.cfg -- clean, 406,955 distinct states and 11,749,551 generated, both pinned (2026-12-22). The design: an offer ends when its maker closes its end or exits (votes 9 and 11), and nothing refuses a loop (vote 13). Two processes, two hyphae, one waterhole, three offers of one file each. The limit never binds here (mycelium_limit is where it does). mycelium_loops_form is the control: loops do form here."
  - "mycelium_limit.cfg -- clean, 17,530 distinct states and 359,606 generated, both pinned (2026-12-22). The design where the limit binds: a process may hold two hyphae, or one hypha and the waterhole, and nothing more."
  - "mycelium_rights.cfg -- clean, 377,169 distinct states and 13,882,061 generated, both pinned (2026-12-22). The design with rights that can be given up, so a process can have two handles to one end and closing one is not closing the last."
  - "mycelium_group.cfg -- clean, 108,206 distinct states and 2,169,920 generated, both pinned (2026-12-22). The design with two files in one offer, at a limit that some groups do not fit under."
  - "mycelium_loop_rule_only.cfg -- clean, 80,629 distinct states and 1,686,797 generated, both pinned (2026-12-22). Not the design: what would be needed if offers were ever allowed to outlive their maker. Offers outlive their maker and loops are refused. Nothing leaks, but see mycelium_buggy_loop_rule_only_unpaid: nobody living pays. Paid and WithinLimit are therefore not listed."
  - "mycelium_loops_form.cfg -- Not a bug: the control for mycelium.cfg. The same constants must reach a state where two processes have offered two hyphae into each other. Expected: NeverLooped VIOLATED."
  - "mycelium_buggy_no_rules.cfg -- Neither rule: offers outlive their maker and an end may wait inside itself. Expected: NoLeak VIOLATED."
  - "mycelium_buggy_loop_rule_only_unpaid.cfg -- Offers outlive their maker and loops are refused. NoLeak and NothingOutlives are listed ahead and hold. Expected: Paid VIOLATED, by a maker that offers its only handle and exits."
  - "mycelium_buggy_offer_uncounted.cfg -- An unclaimed offer is not counted against its maker, so a process that offers and closes can go on making things. Expected: WithinLimit VIOLATED, with Paid ahead of it holding."
  - "mycelium_buggy_claim_unchecked.cfg -- A claim does not ask the claimer's limit. Expected: WithinLimit VIOLATED."
  - "mycelium_buggy_close_keeps_offers.cfg -- The receiving end's last close leaves what waits there. The maker still pays and can still drop it, so NoLeak and NothingOutlives hold ahead. Expected: OffersHaveReceiver VIOLATED."
  - "mycelium_buggy_claim_elevates.cfg -- A claim installs the rights it asks for and not the ones offered. Expected: RightsOnlyShrink VIOLATED (I-6), with CrossesOnlyByRule holding."
  - "mycelium_buggy_claim_from_anywhere.cfg -- A claim does not ask for the peer end. Expected: CrossesOnlyByRule VIOLATED (I-4)."
  - "mycelium_buggy_no_transfer_right.cfg -- An offer takes a handle without the right to pass it on. Expected: OffersCarryTransfer VIOLATED."
  - "mycelium_buggy_claim_partial.cfg -- A claim may take part of a group. Expected: GroupsStayWhole VIOLATED."
gate: "any change to offer, claim, drop, to what ends an offer, or to what a process is counted for; specs/check-mycelium.sh runs every cfg, pins the clean counts and judges each red one by the NAME of the property TLC reports"
created: 2026-12-22
updated: 2026-12-22
---
## Abstraction

How a handle crosses between two processes that are already connected (I-4 as
voted on 2026-12-22), what ends an offer nobody has claimed, and who pays
meanwhile. Written before the code, for `docs/BROWSER-IPC-DESIGN.md` section 6.

A process holds a set of files, each an object with rights. An object is one end
of a hypha, or a waterhole. An offer waits at an end, names its maker, and
carries one or two files. An object exists while a handle or an offer refers to
it, and `Settle` computes everything one release takes with it: ending an offer
can close an end, which ends the offers that wait there.

**The question it was written for.** An end can be offered, so ends can wait
inside each other. Two rules could keep such a set from becoming a leak:
`SENDER_RULE`, an offer lives only while its maker holds its own end, and
`LOOP_RULE`, an offer that closes a loop is refused. Both are switches.

The first is enough and is the design: it was already voted for another reason,
that somebody living must pay for every offer. The second stood in the design's
first version and was voted out on this model's answer
([[dec-2026-12-22-b4-no-loop-rule]]). The switch stays because the
second is what keeps `NoLeak` without the first. If offers may ever outlive their
maker, it has to come back with that change.

`mycelium_loops_form` is the control. A green that never made a loop would say
nothing, so it demands a state in which two processes have offered two hyphae into
each other.

**Properties are stated on the true state.** The kernel's own count is
`Counted`, which a planted bug may falsify; `Paid` and `WithinLimit` use `Held`,
which no switch alters. A property that shared the faulty count would agree with
it.

**Beneath the model:** a claim and an exit are one step each, which is what the
hypha's lock owes; how deep a release goes, which a program chooses and which the
kernel must therefore walk with a list; what a receiver states about kinds and
sizes; the limit of 1024 files; the queue of messages ([[spec-hypha]]); and which
devices opt in ([[spec-handles]]).

## Action-site map

`specs/SPEC-TO-CODE.md`, section "mycelium.tla", names what each action binds to in
[[sub-kernel-mycelium]] and [[sub-kernel-handle]].
