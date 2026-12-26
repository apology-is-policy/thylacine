---
id: dec-2026-12-26-a-descriptor-is-replaced-only-if-it-is-the-one-named
type: dec
title: "SYS_HANDLE_DUP_TO can be told which file it is to replace"
date: 2026-12-26
status: standing
decided-by: user-vote
affects: [sub-kernel-handle, sub-kernel-syscall-abi, sub-pouch-net]
created: 2026-12-26
---
## Fork

bind(2) and connect(2) of a named socket make the new object on a number of its own and move it onto the socket's. Between
the library's last look at that number and the move, another thread can close the socket and open a file, which then has the number: the move replaced that file.

## Options

1. **(A)** The move can name the file that it expects at the target; the kernel compares and refuses (`ESTALE`) in the same step.
2. **(B)** Leave the window, as a program that closes a descriptor under another thread's call is wrong already.

## The call

The operator, 2026-12-26: (A), as recommended (vote 234).

## Rationale

The program is wrong, and still it is its own file that is lost, without a word. Only the kernel can compare and replace in one step. The
name is what SYS_FSTAT tells of a file (device and qid path), so nothing new has to be shown.
