---
id: dec-2026-12-25-the-operator-holds-the-update-key
type: dec
title: "The operator makes and keeps the key that signs the Mac app's updates, and the feed is on GitHub Releases"
date: 2026-12-25
status: standing
decided-by: user-vote
affects: []
created: 2026-12-26
---
## Fork

The app updates itself by Sparkle (vote M7). It has no Developer ID, so its EdDSA key is the only thing that tells
an update of ours from anybody's. Somebody has to have the private half, and the feed has to lie somewhere that
apps which are out can reach for as long as they are used.

## The call

The operator, 2026-12-25, as recommended (vote M144): the operator makes the key and keeps it, and the feed is on
GitHub Releases.

## Rationale

Whoever has the key can put a program on the Mac of everybody who has the app. An agent's machine and a CI job are
both places where more than one person can start something, so neither has it, and no script here publishes:
`macrunner/release.sh` signs with the operator's keychain, checks what it made with the key that the app has in it,
and prints the command. GitHub has the source already, and a release's address stays the same. An app reads the feed
from there without an account of ours in between.

What it costs: with the key lost, no app that is out can be updated again, since Sparkle takes a new key only from
an app with a Developer ID. The operator's copy of it needs a second one. An old feed can be shown for ever by
whoever has the network or the account; an older version is never installed over a newer one.

MAC-RUNNER.md 4.7 has the design.
