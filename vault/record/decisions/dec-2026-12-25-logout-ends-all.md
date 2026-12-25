---
id: dec-2026-12-25-logout-ends-all
type: dec
title: "A logout ends everything that the login session started, also what has left the session"
date: 2026-12-25
status: standing
decided-by: user-vote
affects: []
created: 2026-12-25
---
## Fork

A logout ended the processes whose session number is the leader's. A program that calls `setsid` has
another number and lived on. Two things were seen on a guest. It holds its copy of the home's mount, so
login waits for the home's server without a limit, and no login comes any more. And it holds the
console's one handle: after a login attempt that failed, it took the lines typed at the prompt, a name
and a passphrase whole.

## Options

1. **(A)** The session gets a console handle of its own that ends with its leader. This cures the second
   only.
2. **(B)** The logout ends all that the session started, by a mark that a program cannot drop.
3. **(C)** Login ends the home's server itself and does not wait for it. This cures the first only.

## The call

The operator, 2026-12-25: (B), as recommended (vote M129).

## Rationale

(B) leaves no program of the session to hold the home or the console. The second is cured with that. Of
the first a part was left, for the home is not held by programs alone: the kernel kept the file of a
program that was run from it, and a program that had ended kept its mappings until it was reaped. Those
two let go now, and login gives its server ten seconds and then ends it (IDENTITY-DESIGN 9.9.1), which
is (C) behind (B), for a close that never ends. (B) adds
no call and no number to any interface: one word in the process, set where a login's session begins and
copied to each child. The home is encrypted and its key goes at the logout, so what is left running has
nothing to work in. Its price is that nothing a person starts outlives the logout, also not on purpose;
systemd does the same by default and has a door by name for the exceptions, which would be a step of its
own here. A graphical logout also ends an editor that is still saving: nora writes its unsaved texts when
its terminal goes, and it is in the session that the shell of its tile made, which the hangup did not
reach before.

IDENTITY-DESIGN 9.9.1 has the design.
