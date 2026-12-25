---
id: chg-2026-12-25-only-keys
type: chg
title: "The only keys to a home are not thrown away"
date: 2026-12-25
arc: arc-mac-runner
commits: ["209d6f89e", "e40aca2da"]
touched:
  - sub-corvus
  - sub-founding
  - sub-stratum-session
established: []
closed: []
opened: []
mirrors-checked:
  - "docs/manual/02-first-start.md: what !recover shows and asks"
depth: skeletal
created: 2026-12-25
---
**A new recovery phrase could go unseen.** `!recover` showed it until Enter, and an Enter typed while corvus was at work was enough. The old phrase opens nothing by then. login shows it with the first start's code now and asks for two of its words ([[sub-founding]], [[sub-stratum-session]]).

**A user made anew cost the one before the keys.** `USER_CREATE` removed what lay at the names of the two key files. Beside a table of users from before they are the only keys to a home. They get a number behind their names, and only a founding removes them ([[sub-corvus]]).

**An old wrap could stay without a word.** When the file from before a change of passphrase could not be removed, nothing said so, and an old passphrase opens an old wrap. corvus says it and tries again ([[sub-corvus]]).

Read by three review rounds (Opus 5.6 with a fresh context, the author's own family): O over the four small changes, P over the answers to it with `login` and `corvus`, Q over the answers to that. None found more than a P2. O's was the phrase that Enter wiped. P's was a read that another program's read refuses: `login` took it for the end of the input and wiped the phrase again. One finding is not answered: corvus saves the new phrase before `login` has shown it, so a machine that goes off in between has a passphrase and no phrase. A second step in the request would close that; it changes the wire format and waits for a vote.

Ran: `ls-corvus-kept` (nine boots, with a second recovery by the phrase that the first one showed) and `ls-first-start` (an early Enter and a wrong word) on HVF guests; with the `corvus` from before, the ninth boot is red. Host tests of `corvus` and `founding`, with 22 planted faults, each red. Not driven on a guest: a console that another program reads, and keys of which only one can be set aside.
