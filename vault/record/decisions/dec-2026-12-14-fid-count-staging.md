---
id: dec-2026-12-14-fid-count-staging
type: dec
title: "The account's fid count is charged and shown now, and refuses nothing until MM-2"
date: 2026-12-14
status: standing
decided-by: user-vote
affects: [abi-memory-account, inv-i32]
created: 2026-12-14
---
## Fork

Drafting FT-3's scripture (`dec-2026-12-10-fid-table-share`) showed that M77's per-account fid
count ceiling would be the first account limit to refuse anything. MM-1's accounts only watch:
every class refuses nothing until MM-2 (SHARED-MEMORY-ACCOUNTING section 14), and MM-2 must
first seal the other holders of an account handle before an account may refuse. A fid ceiling
refusing on its own would need that seal, and MM-2's forks are not yet voted.

## Research

- SHARED-MEMORY-ACCOUNTING section 14 stages every class's refusal to MM-2 and names the seal
  that refusal needs.
- The figure is useful before it refuses: it shows which account holds a shared table's slots.
- FT-3's other parts (the share, the reserve, the reclaim) bound one Proc and keep the TCB
  able to walk without the account; the measured incident was one Proc.

## Options

- Count now, refuse with MM-2: FT-3a charges, uncharges and shows the count, deciding nothing;
  FT-3b makes the ceiling refuse with MM-2's first refusal and its seal.
- Pull MM-2's seal into FT-3, so the ceiling refuses in FT-3a.
- Drop the account count, keep the binder's charge with its lapse, and record the residues.

## The call

The operator, 2026-12-14 (answered by 19:10:26Z), as recommended: M88, "Count now, refuse with
MM-2". FT-3a is all of M76 plus the slot's account record and an account fid count, charged,
uncharged and shown in `ACCOUNT_QUERY`, that refuses nothing. FT-3b makes the ceiling refuse,
landing with MM-2's refusal chunk and its handle seal; its default and its errno are decided
then. Until FT-3b, I-32 records the fork-chain and per-user residues.

## Rationale

It keeps MM-1's posture, every class watching before any refuses, and puts the first account
refusal in the chunk that builds the seal it needs instead of building half the seal inside
FT-3. The share and the reserve already close the single-Proc incident.
