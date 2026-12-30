# The First Start

A system image that is made to be copied has no user, because every copy would
otherwise begin with the same account and the same keys. The first start of such
a copy asks for them: a program named `founding` takes the place of the login
prompt, asks for a name and a passphrase, shows a recovery phrase of 24 words,
and creates the first user. The person who answers becomes the owner of that
copy. An image that already has accounts starts with the login prompt instead,
and nothing in this section applies to it except the use of a recovery phrase.

The passphrase protects the owner's home directory, which is encrypted with a
key of its own. The recovery phrase opens the same key, so it replaces a
passphrase that has been forgotten. No other copy of either is kept anywhere: if
both are lost, the files in the home directory cannot be read again.

## In Practice

### Answer the questions

Have paper and a pen ready before the first start, because the recovery phrase
is shown once and has to be written down. On a screen each question has a page of
its own, and the band of stripes above it fills with every step. On a serial line
the questions follow one another. They come in this order:

1. The name to log in with. It consists of letters, digits, `.`, `_` and `-`, and
   is at most 24 characters long. The names `system`, `.` and `..` are refused.
2. The passphrase, typed twice. It is not displayed, and it must be at least 8
   characters long. Control characters are refused; an arrow key sends some.
3. A second key for administrative work, typed twice, or Enter for none. The
   same rules apply to it, and it must differ from the passphrase. `imperium`
   asks for it when the owner needs to change files of the system, end other
   users' programs, or shut the machine down from a shell. See Imperium and
   secure attention. The key cannot be added or changed after the first start.
4. The recovery phrase, as a table of 24 numbered words. Write down each word
   with its number, then press Enter. The screen is cleared.
5. Two of the words, asked for by their numbers. An empty line or a wrong answer
   shows the same phrase again, and two other words are asked for after it.

An answer that cannot be used is asked for again, with the reason; on a screen the
reason stands under the line that is typed. When both
words are right, the user is created and the login prompt follows. Log in with
the name and the passphrase.

Making the keys takes a few seconds, during which the program displays `Making
your keys` and accepts no input.

### Continue after an interruption

The first start can be interrupted at any point, for example by switching the
machine off. If the login prompt is offered at the next start, the user exists
and the recovery phrase that was written down is valid. If the questions are
asked again, nothing was created: answer them again, and throw the earlier
recovery phrase away, because each run makes a new one.

The same rule applies when the program displays `This system did not say that it
was saved.` It appears when the disk refused a write or the answer was lost.
Press Enter, and the next prompt shows which case applies. If the message `the
disk does not answer` appears instead of a prompt, or a login that is answered with
`this system has no owner yet`, switch the machine off and start it again; the
prompt after that start shows which case applies.

### Reset a forgotten passphrase

At the login prompt, type `!recover` in place of a name:

```
Thylacine login: !recover
recover user: ada
recovery phrase: 
```

Type the 24 words in the order of their numbers, separated by blanks. They can
be typed in several lines, for example six words at a time: after each Enter the
prompt gives the number of the next word. On a screen each line takes the place
of the one before. The words are displayed while they are typed, so that a
mistake in the current line can be corrected with Backspace, and the screen is
cleared after the last one. An empty line ends the dialogue. The new passphrase
is then asked for twice and is not displayed. When the phrase is right, a new
recovery phrase is displayed, as a table of 24 numbered words. Write it down,
then press Enter. Two of its words are asked for, as at the first start; an
empty line or a wrong answer shows the table again. When both are right, the new
passphrase and the new phrase are saved, `Passphrase reset.` is displayed, and
the login prompt follows. The old phrase no longer opens the account from then
on. The person who set the machine up keeps the phrase of the first start as
well, because it still opens the system's own identity.

Until both words are right nothing is changed. If the machine is switched off before
that, the old phrase still works: throw the new one away and begin again.

| Message | Meaning |
| --- | --- |
| `recovery failed (bad phrase, unknown user, or rate-limited)` | The name or the phrase is wrong, or it was wrong five times within a minute. After five times, wait a minute and try again. Nothing was changed. After a recovery that was not finished, the other of its two phrases may be the right one. |
| `recovery failed: the new keys could not be made.` | The disk could not be read, or memory ran out. Nothing was changed. Try again. |
| `recovery failed: corvus gave no recovery phrase.` | The answer of the service that keeps the keys could not be read. Nothing was changed. Try again. |
| `recovery aborted. Nothing was changed.` | The input ended before both words were right. The old phrase still works. |
| `recovery failed: corvus gave no whole answer.` | The service that keeps the keys did not answer. Nothing was changed. Try again. |
| `recovery failed: the phrase that you began with has been used elsewhere.` | Someone else has reset the passphrase with the same phrase. The phrase that was just written down opens nothing, and the old one no longer opens this account. Whoever did it has the new one. |
| `recovery not finished: the new keys could not be saved.` | The disk refused a write. One of the two recovery phrases opens the account, so keep both. Try the new passphrase first, then the old one. |
| `recovery not confirmed: corvus gave no whole answer.` | Whether the reset took place is not known. One of the two recovery phrases opens the account, so keep both. Try the new passphrase first, then the old one. |
| `Another program is reading the keyboard.` | A program of an earlier session still reads the console. Nothing is changed yet. Switch the machine off and begin again with the old recovery phrase. |

### When a login does not lead to a session

On a screen the login prompt stands in the middle, and a message about the login
before it stands under the prompt until the next passphrase has been typed or
`!recover` begins. Enter on an empty line leaves it there.

| Message | Cause and response |
| --- | --- |
| `login: your session could not be started; the system's log says why` | The home directory could not be opened, or memory ran out. The passphrase is not the cause. Try again. If the message returns, read the log: it is sent over the serial line, and the Mac app keeps it in `~/Library/Logs/Thylacine/console.log`. |
| `login: the graphical session has ended; this is a text session` | The graphical environment stopped with an error, at its start or later. The session works as a text console. Log out and log in to try again. |
| `login: the text session could not be started; log in again` | The graphical environment stopped and the shell that takes its place did not start. Log in again. |
| `Nobody can log in: a program of the system does not start. The system's log says more.` | The program that asks for the name and the passphrase could not be started. Switch the machine off and start it again. |
| `The disk does not answer, so nobody can log in.` | The file server could not save and answers no more requests. Switch the machine off and start it again. What was written since the last successful save is lost. |

### Watch the start on an HDMI monitor

Some boards have a serial console that cannot be reached from outside, the ClockworkPi uConsole with a Raspberry Pi CM4 among them. On a board with the BCM2711 chip, the kernel can show the console's text on a monitor instead. This has been tried in an emulator and not yet on a board.

1. Switch the board off and connect a monitor to its HDMI socket.
2. Open the card's first partition on another computer. In the file `cmdline.txt`, add the word `thylacine.log-screen=firmware` to the end of the line, after a space.
3. Put the card back and start the board.

The monitor shows what the console prints, from the kernel's first line. The top line is a label that stays in place. If the kernel stops with an error, the reason appears in red at the bottom.

Everything that a program prints to the console is visible on the monitor, and a program can print text that looks like a question. Do not enter a passphrase because the monitor asks for one. A recovery phrase that the console displays is on the monitor too, until the program clears the screen.

The board's own screen stays dark in such a start. To use it again, remove the word from `cmdline.txt` and restart the board.

| Line on the console | Cause and response |
| --- | --- |
| `screen: off: thylacine.log-screen is there more than once, or is not firmware` | The word is misspelled or present twice. Correct the line in `cmdline.txt`. |
| `screen: no picture: no display` | The board found no monitor. Connect it before the board is switched on. |
| `screen: no picture: the firmware does not answer` | The board's firmware did not answer in time. The start continues without the card, so nobody can log in. Switch the board off and start it again. |
| `EXTINCTION: the monitor may be showing memory of ours: the firmware does not say what became of a picture` | The start ends, because the monitor could be showing the kernel's memory. Switch the board off. If it happens again, remove the word from `cmdline.txt`. |

### Start again with a new system

A system that has an owner never asks for one again, whoever runs `founding`. To
begin anew, replace the disk image with a fresh copy; everything stored in the
old one is lost with it. The Mac app keeps the image in the folder `system` of
`Library/Application Support/Thylacine` in the Mac's home folder. When the app is
not running, the folder `system` can be deleted, and the next start of the app
makes a fresh copy, which asks for its owner. A newer version of the app can also
make its system beside the one that is there; see A Mac's Folders and Clipboard.

## Technical Details

### How a system without an owner is recognised

`corvus`, the service that keeps the accounts and their keys, looks for the file
`/var/lib/corvus/unfounded` when it starts. The first process makes it when it finds
a disk with nothing on it, as a new system's is. While the file is there, `corvus` refuses every
request except the one that creates the first user, so nobody can log in and no
service can create an account. The first process looks for the same file each time
it is about to offer a login, and starts `founding` in the login's place if it
finds it.

A system that has neither that file nor the files that describe its accounts is
damaged, as is one whose file `founded` says that an owner was made and whose table of
users is gone. `corvus` refuses to start on either, because a system that has lost its files
must not accept the next person at the console as its owner.

### What is written, and when

The keys are made before the recovery phrase is shown, and they are kept in
memory until both words have been confirmed. This holds for the first start and for
`!recover`. At the first start they are then written in a fixed
order: first the user, with the check value of the second key if there is one, then the
system's own identity. Last, the file `unfounded` is renamed to `founded`. Each step is on the disk before the next one begins. An
interruption before the last step therefore leaves a system that asks again and
replaces whatever the interrupted run had written, and an interruption after it
leaves a complete one.

### Who may create the first user

The request is accepted only from a process that runs as the system's own
identity and holds the capability to start programs as any user. `founding`
receives that capability from the first process, and the services that are
started before the login do not have it.

### Where the recovery phrase appears

The phrase is displayed on the console and stored in no file. When the console is
a serial line, it is sent over that line, and a terminal or an emulator at the
other end may keep a record of it. On a machine started with its screen as the
console, as the Mac app starts it, the output of programs is no longer copied to
the serial line once the screen is in use, and the phrase appears on the screen
alone. On a machine that uses both, the serial line receives the same page as the
screen, so a terminal smaller than the screen displays it incompletely. The
screen and its scrollback are cleared when Enter is pressed and again when the
program ends. A new phrase after `!recover` is displayed and cleared in the same
way.

A phrase that is typed at `!recover` appears in the same places. If the reset
fails, it still opens the account, and the phrase of the first start opens the
system's own identity even after a successful reset. A record that a terminal has
kept of a phrase should therefore be deleted in every case. This includes a video or a
photo of a monitor that shows the console.

The first user's keys and the system identity are separate after this step, although
the same passphrase and phrase were used to make them. Resetting the user's
passphrase gives the user a new recovery phrase and leaves the system identity
as it was: the passphrase and the phrase of the first start still open it, and
nothing else does. A forgotten passphrase and a lost phrase together leave the
system identity closed until the system is installed anew.
