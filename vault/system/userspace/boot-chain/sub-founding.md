---
id: sub-founding
type: sub
parent: moc-userspace-boot-chain
title: "The first start — /bin/founding gives a copied system its owner"
code:
  - usr/founding/src/lib.rs
  - usr/founding/src/page.rs
  - usr/founding/src/main.rs
  - usr/founding/src/tests.rs
  - usr/founding/Cargo.toml
audit: hard
guarded-by: [inv-i22]
validated-by: [prose]
locks: []
hazards: []
abis: []
design: ["docs/FIRST-START.md"]
created: 2026-12-24
updated: 2026-12-30
---
## Purpose

An image that others copy has no account and no system identity. This program asks the
person at the console for a name and a passphrase, shows a recovery phrase, and has
[[sub-corvus]] make the first user and the system identity from them
([[dec-2026-12-24-first-start]]).

## Contract

`founding [--consctl-fd N]`. [[sub-stratum-boot]] starts it on the console in login's place,
with login's descriptors, `CAP_SET_IDENTITY` and no other right, for as long as corvus's
mark `/var/lib/corvus/unfounded` is there; joey puts it into a pool that is new. Status 0: the system has an owner. Any other:
none is known, and joey starts it again.

It holds no authority of its own over the result. corvus checks the caller, the name and
the passphrase's length, makes the keys, and decides what "founded" means.

## Mechanism

`founding::run` is the whole conversation, over a trait `Terminal` with four calls (say, the size
of the screen if there is one, ask for a line, draw random bytes) and a trait `Machine` with one more (exchange one request of
`FOUND`). `main.rs` is both on the console, `/dev/random` and `/srv/corvus/ctl`; the tests are
them on a script.

1. The name, until `name_fault` finds none. It agrees with corvus's `user_name_ok`.
2. The passphrase twice, unseen: at least 8 characters, no control characters, and not
   longer than corvus takes. A line that has no room is refused whole, never cut.
3. A second key, for `imperium`, twice and unseen, or an empty line for none (vote M147). It has to do
   as a passphrase, and it may not be the passphrase (`admin_key_fault`): corvus cannot tell, for it
   compares nothing.
4. *Begin*. corvus answers with the phrase and has written nothing.
5. The phrase in a table. After Enter the screen is wiped, and two of the words are asked
   for. A wrong one shows the phrase again; the next two are drawn anew. Without random
   numbers they are the first and the last, for which words are asked is no secret.
6. *Commit*. The screen is wiped and the person is told to log in.

**Pages.** Each question is a `Question`: what a line says of it, once, and its page. `Terminal::screen` decides at
each try which it is, so a screen that comes or changes its size has the next one right; without a screen every
byte is what it was before there were pages. `founding::page` places a page (`docs/FIRST-START.md` section 4): `Page::new` runs what
draws it twice, first to measure, then to write into a `Secret`, wipes the screen first, and gives the place of the
answer, which `Page::prompt` writes last, so that whoever answers the prompt finds the whole page there. Each page begins with
the modes that its places rest on (`MODES`): a program that was ended may have left the second screen, a region or another
count of the rows. `page::screen` asks `/dev/beacon` first, since the size in `/dev/winsize` stays when its renderer has gone.
That size is `0 0` until the renderer has its first picture, so it is asked again, for five seconds at most and once in a
process (`waited`). `founding` looks for the screen before it writes that it asks: whoever reads that line may type at once.
`page::meanwhile` says something while a prompt waits: whole under it, or a short form in the row over it where the screen
ends before.

**`Glass`** is login's page from its beginning to its end; it stands here, where a host test reaches it, and not in login. It
remembers the screen that the page was made for. The page and what stands under it (`login`, `under_the_login`) are two
pieces: login ends with each session and each refusal, and the sentence has to outlive it, so the next login wipes only
down to there. Under the places `tell` has three rows (`WHY_ROWS`), for why a login came to nothing: it takes the place of what
stood in them, and touches nothing below. Behind an empty row stands what `keep` puts there: a sentence that the person needs
for the tries behind it, which the first of these would otherwise take away. No login knows what the one before has said, so
only places of their own keep the two apart. When the name and the password are typed `answered` clears the three rows; a name
longer than the column may have run over the rows below, and takes the whole page along. Both look at the size anew, and a page that was made for another screen goes
first, for it would stand beside the sentence. `stands` is true while the page's places are on the screen, so that an Enter alone asks for the name
again in its place. `clear` takes the page away and `wipe` the scrollback too ([[sub-stratum-session]]).

Before the first question it writes `founding: asks for an owner` to the log (`FOUNDING_ASKS`), and login writes `login: asks for a name`
(`LOGIN_ASKS`, [[sub-stratum-session]]) before its own. The Mac app reads the log and takes a new version of the system for a good one at either
([[sub-mac-app-machine]]). Both stand in this crate, and a test looks for them in the app's source.

`founding::confirmed` is step 5 for the phrase of a recovery ([[sub-stratum-session]]), which is saved
after it as here. It needs a `Terminal` only. At the end of the input it answers false, since nobody
has the phrase then, and a `Terminal` must not take a failed read for one (`founding::one_byte`).

## Data structures

What is typed and what corvus answers is held in corvus's own `Secret` ([[sub-corvus]]): a
byte vector that never grows past the room it was made with, so it is never moved and leaves
no copy, and that is wiped when it is cleared or dropped.

## Concurrency

One thread. corvus answers nobody else while it derives the keys of a *begin*, four or five.

## Invariants enforced

[[inv-i22]]: the program is trusted with a passphrase, not with a right. Its one capability
is the one corvus asks of the caller, and lets its holder start a program as any user
already.

## Error paths

The end of the input, at any question, ends the program with the screen wiped and nothing
committed. A *begin* that fails is said, and nothing was saved. For a *commit* without an
OK the system may have an owner or not, so the text says what holds in both cases. After a
broken exchange the connection is dropped, and corvus forgets what was begun on it.

## Performance

Four Argon2id derivations, five with a second key, a few seconds. The program says so before it asks for them.

## Prosecution

- **Nothing may be committed before two words came back.** The phrase is the only way back
  into an encrypted home, and nobody can show it a second time.
- **The phrase's way off the screen.** Every way out wipes the screen and what scrolled off
  it, the way through `Stop::End` too.
- **Unseen means before the prompt.** The console's mode is set first, then the prompt is
  written.
- **A page is a copy of the phrase.** It is built in a `Secret` with room for the longest one, since a vector that
  grows leaves its old bytes behind, and a page that did not fit would lose its end.
- **What a person must read is on the page before the prompt is.** A reason that came after it would stand in
  the answer, and a scenario that waits for the prompt would not see it.
- **The mode comes before the first word too.** Until somebody sets it a line end does not return to
  the left edge of the screen, and the serial line, which returns by itself, does not show that.

## Seams

- The key for `imperium` can be neither added nor changed after the first start, and no second user made:
  both ask for the host owner's right, and no program brings a person there (`docs/FIRST-START.md` section 8).

## Caveats

- What services write about themselves ([[sub-tapestryd]], [[sub-aurora]]) comes up between the
  questions, the first one above all: the compositor starts at the same moment.
- `founding` typed at a user's prompt on the console ends at its first question: `ut` gives a program
  there a closed input unless it knows it by name ([[sub-utopia-eval]]). With its answers in a file it
  goes on, and corvus refuses it, which is how `ls-first-start` asks.
- On a machine whose console is a serial line the phrase goes out on that line.
- A serial line beside a screen gets the screen's page: on a smaller terminal it is cut. A size that `/dev/winsize` gives is the
  renderer's word alone.
- A window that changes its size under a question leaves the page where it was until the next one. One made smaller while
  login waits, with an Enter alone after it, loses what stands under the page, and so does any change of its size before the
  next refusal, a kept sentence too: the log has that one in short. A recovery takes a kept sentence away as well, also one
  that is given up at its first question. So does one that changes its size between
  two logins, half a second at most: the page of the next one is drawn over what the one before has said, and nothing tells
  it for which screen that was placed.
- On a machine with a screen that was started without `thylacine.display=gpu` the log goes to the screen too, and a line of
  it may stand in the row that is typed in.
- Without the console's control descriptor there is no line editing: a backspace is a
  control character then, and a passphrase that holds one is refused.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)
