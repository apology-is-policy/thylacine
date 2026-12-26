---
id: dec-2026-12-25-closing-the-window-saves-the-machine
type: dec
title: "Closing the Mac app's window saves the machine under a key in the keychain"
date: 2026-12-25
status: standing
decided-by: user-vote
affects: []
created: 2026-12-25
---
## Fork

Close saves the machine to the disk and Quit shuts it down (vote M4). The saved memory holds the keys of every home
that is open, so a plain file would undo the homes' encryption for whoever can read the Mac's disk. With OpenGL QEMU
cannot save the machine at all. And a state can be one that nothing can load: another version, another Mac.

## The call

The operator, 2026-12-25, as recommended (vote M145): the saved machine is encrypted with a key in the Mac's keychain;
with OpenGL on it stays paused in memory; a state that cannot be loaded is a cold start with a notice.

## Rationale

The keychain is what macOS has for a secret of one user. It is a file on the same disk that the user's login password
opens, so the saved memory is as safe as that password, and no safer; the homes stay open for whoever opens the app in
that user's session, and Quit closes them. A key is made for each state and deleted once the state is used, so an old
copy of the file opens with nothing, unless it was another version of the app that kept the key: macOS lets this one not
delete it. A notice is owed because what was open is gone, and the person closed the window on
the promise that it would not be. A state that the Mac refuses only now, with its keychain locked, can still be loaded:
the person is asked, and it stays until they give it up.

MAC-RUNNER.md 4.8 has the design.
