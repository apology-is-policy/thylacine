# The first start

Status: BINDING. Votes M126 and M127 (operator, 2026-12-24), under `docs/INSTALLER.md` sections 7, 8
and 11. What is built, and what is not yet, is in section 9.

How a copied system gets its owner: a program asks for a name and a passphrase, shows a recovery
phrase, and `corvus` makes the first user and the system's own identity from them. It is the part of
INSTALLER.md's wizard that an image needs whose disk was made beforehand. A disk that is made on the
spot (INSTALLER.md section 4, the live shape) is not part of this.

## 1. What is decided

- **No secret of a person's is in the image** (INSTALLER.md section 11). An image for others has no
  account, no system identity and no recovery phrase. Every copy makes its own.
- **Nobody's disk key is in the image.** Vote M127 let the first test versions have one key for all; vote M148 gives each
  person's disk a key of its own, which the app keeps in a file beside it (SYSTEM-DISK-DESIGN.md 7.2). It protects nothing against
  somebody who has both files, and what comes with the image says so (`macrunner/Open me first.txt`). A home has a key of its own,
  which only its user's passphrase opens, so homes are not concerned.
- **One name, one passphrase, one recovery phrase** (INSTALLER.md section 8) for the first user and
  for the system identity, which `ADMIN_ELEVATE` opens.
- **The phrase is shown once, is written nowhere, and is confirmed before anything is made**
  (INSTALLER.md section 11, CORVUS-DESIGN.md C-27).

## 2. A system without an owner

`/var/lib/corvus/unfounded` says that the system has no owner. `joey` puts it there at the first start,
into a pool that has nothing in it (SYSTEM-DISK-DESIGN.md 7.2). Its being there is the whole test. A system that has neither the mark nor an
identity is damaged, and `corvus` refuses to start on it, as it always did: a lost file must not turn
a founded system into one that takes the next comer for its owner. It refuses too when it cannot
tell whether the mark is there (CORVUS-DESIGN.md 16.5: only a name that is not there is absent).

The founding gives the mark another name, `founded`. Where that lies there has to be a table of users,
`identity.db`, and `corvus` does not start without it: on a system with an empty table the first caller of
`USER_CREATE` makes the first user. An image that is baked with its identity has neither mark, and an empty
table is its ordinary state.

`corvus`, when it finds the mark, loads no identity, no user and no clearance, whatever else lies
there: that is what an interrupted founding left. It serves one command, `FOUND`. Every other one
answers `UNFOUNDED` (status 9). Above all `USER_CREATE` does, which on a founded system without users
lets the first caller make one.

## 3. `FOUND` (command 21)

Two steps on one connection, so that nothing is written before the phrase is confirmed.

| Step | Request | Answer |
|---|---|---|
| 1, begin | `1`, name length (1 byte), name, passphrase length (2, LE), passphrase, admin key length (2, LE), admin key | phrase length (2, LE), the 24 words |
| 2, commit | `2` | the user's id (4, LE), its group (4, LE) |

The admin key is the user's key for `imperium` (IMPERIUM-DESIGN.md 11.5), at most as long as a passphrase; with the
length 0 there is none (vote M147). Of it *begin* makes a verifier and keeps nothing else.

*Begin* makes two key pairs, the user's and the system's, and wraps each twice: under the passphrase
and under the phrase, each wrap with a salt of its own and bound to its subject (`system`, or the
name). It keeps the wraps in memory, for this connection alone, and writes nothing. A second *begin*
replaces the first. The end of the connection, or a new start of the protocol on it, forgets it. The
rules for a name and a passphrase are those of `USER_CREATE`, which refuses the names `.`, `..` and
`system`, and a new name of more than 24 characters: the name becomes part of the names of the user's
services, the longest of which is `halcyon-<name>`, and the kernel takes 32 bytes for one. Nobody whose
`home-<name>` is longer than that can log in. (A table may hold names of up to 32, from before this rule.)

*Commit* first removes the files of the names below, readable or not: with the mark there they are
what an interrupted founding left, and one that cannot be read would stop this founding, or the start
after it. What the disk still owes of them (CORVUS-DESIGN.md 16.6) is void with them, or it would refuse
this founding untried. Then it writes, in this order, each step on the disk before the next:

1. the user's two wraps, then `identity.db`, then `clearance.db`, and that a second time with the eligibility
   for `imperium` and its verifier, if there is an admin key;
2. `system-recovery-wrap`, then `system-wrap`;
3. the mark becomes `founded`.

Step 3 is what founds the system. Before it, a start finds the mark and asks again; after it, all is
there. The first `clearance.db` is no condition: it holds what every user has, and a start that does not find it
writes it. The second one is: no start could make the admin key again. A commit that fails answers an error, the mark stays, and *begin* may be sent again. That
holds for a disk that has no room for the last step too. The server keeps what it could not save and
saves it with the next sync that passes, whoever asks. So the mark gets its own name back when the
other could not be saved: without this `joey`, which looks for the mark, would offer a login that
`corvus` refuses to everybody until the machine is started again.

A server whose commit itself failed is another matter: it answers nobody any more, for reading either.
Nothing can be asked again then. `joey` finds that it cannot tell whether the mark is there, says that
the disk does not answer and that the machine has to be started again, and offers nothing. The next
start finds the disk as the last good commit left it. (Another error than EIO can be `joey`'s own and
pass. It is said with its number and tried again, and only five in a row are taken for the disk.)

One state is left that nothing on the running system mends: a server that refuses the last step, and then
the way back too, and an empty file in the mark's place, each for want of room. The mark is gone there until the
next start, so a login is offered, and it says that the system has no owner yet. The disk still has the mark.

**Who may.** The caller's principal has to be the system's and the caller has to hold
`CAP_SET_IDENTITY`, both read of the living peer at each step. That capability already lets its
holder start a program as any user, so the gate gives nobody anything new, and it keeps out every
service that has been given less: a network service taken over before the first login cannot make
itself the owner. On a founded system `FOUND` is refused (`PERMISSION_DENIED`) whoever asks.

After the founding the two identities are separate, as they are on every system: a reset of the
user's passphrase by the phrase rolls the user's phrase and leaves the system's as it was.

## 4. `/bin/founding`

`joey` starts it on the console, with the descriptors a login gets, `CAP_SET_IDENTITY` and no other
right, once the machine is up and before the first login is offered, for as long as the mark is there.
Once the machine is closing (POWER-DESIGN.md) it is not started.
It leaves with 0 when the system is founded; `joey` then offers the login. On any other end `joey`
starts it again, paced as logins are.

It is a sequence of questions, not a form, so that it is the same on a screen and on a line. On a line they
follow one another down the terminal. Where a screen of at least 80 by 24 cells shows the console, each has a page of
its own (operator vote, 2026-12-29): a column of 64 cells in the middle, a band of stripes over it that fills with the
four steps (name, passphrase, second key, recovery phrase), and what was wrong with an answer under the place where it
is typed. `/dev/beacon` says whether a renderer shows the console, and `/dev/winsize` how large its screen is. The size
comes with its first picture, while the start goes on, so `founding` waits for that before it logs that it asks: five
seconds at most, and once. A screen that changes its size is looked at again with the next page. The order:

1. a welcome, and that nothing it asks for leaves the machine;
2. the name: letters, digits, `.`, `_`, `-`, at most 24; asked again with the reason when it does not
   do;
3. the passphrase, unseen, twice, at least 8 characters long and without control characters, which an
   arrow key would leave in it unseen. That what it protects cannot be read without it is said here;
4. a second key, for `imperium`, unseen, twice, or Enter for none. It has to do as a passphrase and may not be
   the passphrase: whoever sees that typed at a login would have both. It is said what the key is for,
   and that this version can neither add it later nor change it;
5. the recovery phrase: 24 numbered words in columns, and that it is the only way back in;
6. the screen is wiped, and two of the words are asked for by their numbers, drawn from
   `/dev/random`. A wrong one shows the phrase again, and the next two are drawn anew. `login` shows
   the phrase of a recovery in the same way, and it too is saved only then (CORVUS-DESIGN.md 5.6);
7. the screen is wiped, and the login follows.

The passphrase, the second key and the phrase are wiped from its memory on every way out, and from the screen, and it
can be neither traced nor dumped, like `login`. When corvus does not answer that a commit was saved,
the program says what is true either way: if the questions come again, the phrase written down is
worth nothing.

**Where the phrase can go.** The console's output also goes to the serial port, and an emulator's
owner may keep that in a file. The renderer of the screen turns that copy off when the machine is
started with `thylacine.display=gpu` (DISPLAY-MODES.md 1b), which the Mac app does. On a machine
whose console is the serial line the phrase is shown on it, because there is no other place.
A board whose card has the kernel's text on a monitor (BOARD-SCREEN-DESIGN.md) shows it there too,
until the program erases the screen, which that text obeys.

A serial line beside a screen gets the page that the screen has, with the escape sequences that place it. A terminal
there which is smaller than the screen shows it cut or broken. `login` and its `!recover` have the same pages
(`founding::page`): the login's two prompts stand under the whole band, and what it has to say to the person, such as why
a login was refused, stands under them until a passphrase has been typed or a recovery begins. An Enter alone asks for
the name again and leaves it there. What the person needs for the next tries, such as that both recovery phrases are to be
kept, stands under that again, and no refused login takes it away: it stands until a session, the next recovery or another
window size. A recovery whose phrase is refused therefore says itself that the other of two phrases may be the right one.
Nothing of a login's page stays beside a session, and nothing of a session beside
the next login's page.

On a machine started with `thylacine.display=gpu` no line of the log gets onto a page, since the log goes to the serial
line alone once the renderer is up. On any other machine with a screen one may come up in the row that is typed in, and
stands there until the next page.

Every page of the first start and of a recovery clears the scrollback of a terminal on the serial line too, so that
nothing of a phrase is left there. The login's own page leaves it, with the lines of the start.

## 5. The build

`FIRST_START=y` makes such an image: a pool with nothing in it, which `joey` fills, no accounts, no recovery
phrase in `joey` and none in the build's log. It is refused together with anything that is not for
people (`BC_NOT_FOR_PEOPLE` in `tools/build-config.sh`): the accounts with public passwords, the tests,
the development levers and private interfaces, a console renderer that leaves the serial line on,
over which the phrase would go out, a bundle that can carry the builder's own access token, and the parts that
are not on the list of what such an image holds. A sanitizer's kernel is refused too. It is asked
once more when the environment was heard, since a variable there wins over the configuration.
`--config people` is the image that is given away (`configs/people.config`): a release build with the
Halcyon session, the manual, DOSBox-X without games and Go, on a pool of 64 GB (votes M139 and M140).

**What it holds is a closed list,** `tools/people-image.list`: a line for each program of the ramfs and each
path of the pool, `in` or `out`. An image for people takes what is `in` and nothing else. A developer's image
takes everything, but each name has to have a line: whoever adds a program says there whether people get it,
and until then no image is made. The kernel, the ramfs and the
pool can be of three builds, so each has a word beside it that says whom it is for, bound to its bytes, and
the packer takes all three or none. It also looks for the public password and the levers' own words in the ramfs.

## 6. What a cut leaves

| Cut | The next start |
|---|---|
| before *commit* | asks; nothing was written |
| within *commit*, before the mark has its other name | asks; the files that lie there go |
| after it | a founded system |

A person who confirmed the phrase and lost the power within *commit* is asked again and gets another
phrase. The program says on each run that an earlier phrase is void.

## 7. Bounds

*Begin* derives four keys with Argon2id, as making two users does, and a fifth for an admin key: the program says that it is
working, and `corvus` answers nobody else meanwhile. Only the holder of section 3's right can ask for
it. `corvus` holds one pending founding.

## 8. What the owner may do

The first user has the clearances of every user (`jit`). With an admin key they have `imperium` too, which the
trusted screen confers at each use, for four hours at most. Without one nobody on the system can act beyond their own
files. Vote M147 (2026-12-25): the key is optional.

Granting a clearance, or a new key for one, asks for the right of the host owner (`CLEARANCE_GRANT`), and no
program that a founded system has brings a person there yet. So the key can be neither added later nor
changed, and no second user can be made. That is for a tool of the host owner's, which is not designed.

## 9. State

Built: `corvus` (`usr/corvus/src/founding.rs`, `handle_found`), `/bin/founding` (`usr/founding/`),
`joey` (`owner_of_the_system`, `say_unreadable`, the getty loop), `login`'s word for status 9 and its
`!recover`, the build's `FIRST_START`, and the scenario `ls-first-start` (seven starts: joey fills the empty
pool, and once more after a cut in that; the power is cut while the phrase is shown and again while the founding is
written; the owner logs in, starts again and uses the phrase; a founded disk that looks unfinished gets no other
owner; the table of users is lost). The legs about the empty pool are written and have not run yet.
`ls-login-page` holds what stands under the login's places: that the system has an owner, why a login was refused, also
after the window was made larger or smaller, what a recovery said, through two refusals, and what one says that is given
the phrase that has been replaced. It has not run in a guest yet. Over founding's own pages, said by a program in the guest's place, it is red with each of ten faults.

Run on 2026-12-25 on an Apple M2, on the image that `FIRST_START=y` makes. The scenario passes with
the power cut 0, 20, 40, 80, 160 and 320 ms behind "Saving.": up to 40 ms the next start asked again,
from 80 ms on the system was founded, and nothing else was seen. It is red with each of seven faults:
in `corvus`, leftovers that stay (all of them, or only `clearance.db`), a mark that stays, a `FOUND`
that serves everybody, and a founded system without its table that starts; in `login`, a recovery
phrase that is typed unseen, and a new passphrase that is taken at once.

Three kernels refuse `corvus` something of the disk, which no scenario of the repository can do. One
refuses the sync behind the mark's new name: the questions come again and the second founding holds;
with the mark deleted at once, not renamed, `joey` offered the login that section 3 speaks of. One
refuses the syncs behind the table of users, slowly: the second founding is done too, and is not when
what the first one owed is still tried. On the third nothing answers any more: `joey` says that the
disk does not answer, and with every error taken for an owner it offered a login.

Gone through by hand the same day in the mode the Mac app uses (`thylacine.display=gpu`), with key
presses and pictures of the screen, from the welcome to the owner's shell and through `!recover` to
the shell again: no word of either phrase was on the serial line. The first picture ever taken showed
the welcome in steps, each line beginning where the one before it ended, because the program wrote
before it had set the console's mode. The scenario looks at the screen since then.

Two audit rounds. The answers to the second one are read in the round over the shutdown.

Open: the lines that services write about themselves come up on the same screen, and the compositor's
stand behind the first question, since it starts at the same moment.
