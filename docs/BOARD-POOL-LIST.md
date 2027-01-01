# The files that the uConsole's first pool gets

The rules of the list in BOARD-STORAGE-DESIGN 14: what the test program writes, and what the Mac has to find. The program, the Mac's judge and Astra's comparison are written from this text, each
without a look at another one's code. It is frozen when leda and Astra have both called it final; a change after that is a new version, and all three are looked at again. Status: FINAL, 2027-01-01, called so by leda and Astra.

Numbers are decimal, but for the salt, which is written in 16 hexadecimal digits, and modes, which are octal. Sizes are in bytes, text is ASCII. `/` stands for the root of the pool.

## 1. The bytes

All sums and products are modulo 2^64, and `^` is the exclusive or.

    mix(n):  n = n + 0x9e3779b97f4a7c15
             n = (n ^ (n >> 30)) * 0xbf58476d1ce4e5b9
             n = (n ^ (n >> 27)) * 0x94d049bb133111eb
             the value is n ^ (n >> 31)

The plan has one **salt** of 64 bits. A **stream** t is an endless row of bytes: its bytes 8w to 8w + 7 are the number `mix(mix(salt ^ mix(t)) + w)`, the lowest byte first. Whatever a step writes at offset o of a file is
byte o of that step's stream: the place in the file counts, and not the place in the call.

The stream of step k of start s (1 or 2) is t = s * 2^32 + k * 2^16 + i. i is 0, but in a step MANY it is the number in the file's name.

With the salt 0123456789abcdef (hexadecimal): stream 4295163904 (start 1, step 3) begins with the bytes `01e358972282fcf35712a5c88200dcca`, its bytes 13 to 20 are `00dcca71cede0e5c`, and
stream 8591114289 (start 2, step 18, `f049`) begins with `168ebc7591a8ae3b83cc20910404405d`.
Stream 8590327808 (start 2, step 6) has the bytes `ec98d1496df2332a4c221a0cce2c0e9c` from its byte 524287 on.

## 2. What is there before

The Mac has made the pool. It has one file, `/this-pool`, with 29 bytes: `pool-plan 1 `, the salt as 16 small hexadecimal digits, and a line feed. Mode 0644.

Every file and folder belongs to user 4294967294 and group 4294967294, the root and `/this-pool` too. A mode is the lowest 12 bits. Where nothing else is said a file has 0644 and a folder 0755, and the root has 0755.
Who makes the pool looks at all of this before the pool goes onto a card: Stratum 67f83068 gives a file that is made from the Mac the Mac's own group, whatever it was told (S29-855L).

## 3. The steps, call by call

`parent` is the folder that the last part of the path lies in. Each step walks from the root anew and holds nothing open when it is done. The calls to write of a step go upwards without a gap, each beginning
where the one before it ended, and each has 65536 bytes, or all that are left where these are fewer. Where there is nothing to write there is no such call. Any answer that is not the full one ends the start, a count that is too low and a close that fails too; no call is made twice.

| Step | Calls, in this order |
|---|---|
| DIR p | create the folder; close it; sync `parent` |
| FILE p n | create the file, which must not be there; write bytes 0 to n - 1 (no call for n = 0); sync it; close it; sync `parent` |
| MORE p n | open the file; write from its end up to length n; sync it; close it |
| OVER p a n | open the file; write bytes a to a + n - 1, which all exist; sync it; close it |
| SIZE p n | open the file; set its length to n in one call; sync it; close it. What is added is zeros, also where the file had other bytes there before |
| MOVE p q | rename p to q in one call. What q was before is gone. Sync the `parent` of p; sync the `parent` of q, if it is another one |
| DROP p | remove the file; sync `parent` |
| RMDIR p | remove the empty folder; sync `parent` |
| MANY p a b | for i = a to b: create the file `f` and i in three digits in the folder p, write its (37 * i) mod 1500 bytes (none for i = 0), sync it, close it. Behind the last one sync p |

A step is **saved** when its last sync was answered as good. The last three steps of each start are made without any of their syncs. They count as saved, all three, when `halt` was answered as good.

**The calls have numbers**, from 1, in one row through all steps of a start. Counted are the calls that create, write, set a length, rename, remove or sync. To open and to close is not counted. One call is answered before the next one is made. The kernel may keep the bytes of a small write
for a while, as it does for any program's new file: it is created without a wish to append. A good answer to the sync behind them says that the pool has them. So does a close, but for two cases: where the pool had no room for them, or a note came to the program, the close can be answered as good and the kernel still has them (Astra; kernel/dev9p.c).
In a start neither is to be expected. Should it happen all the same in the last three steps, a later call may overtake them, and even `halt` may come first. Section 7 makes no exception for that: what comes of it is out of order, or not allowed, and is a finding.

## 4. The list of start 1

Modes: `/one/len-1` is created with 0600, `/one/len-513` with 0755, the folder `/one/a/b` with 0700. All others are created with 0644, a folder with 0755, and nothing changes a mode behind that. What a name then has is the same, but for three: `/one/a/b/c` and `/one/a/b/c/d` have 0700, and `/one/a/b/c/d/deep` has 0600. By Plan 9's rule, which
the kernel keeps for everybody, a new name gets no right to read or write that its folder does not give, and a new folder none to search either (Astra). `/one/a/b/mover` is not created there and keeps its 0644. A mask of 022 in the program changes none of these.

LONG is `long-` and 250 letters behind it: letter j, from 0, is the one at (j mod 26) in `abcdefghijklmnopqrstuvwxyz`. 255 bytes in all.

| k | Step | |
|---|---|---|
| 1 | DIR | `/one` |
| 2 | FILE | `/one/len-0` 0 |
| 3 | FILE | `/one/len-1` 1 |
| 4 | FILE | `/one/len-511` 511 |
| 5 | FILE | `/one/len-512` 512 |
| 6 | FILE | `/one/len-513` 513 |
| 7 | FILE | `/one/len-4095` 4095 |
| 8 | FILE | `/one/len-4096` 4096 |
| 9 | FILE | `/one/len-4097` 4097 |
| 10 | FILE | `/one/len-65535` 65535 |
| 11 | FILE | `/one/len-65536` 65536 |
| 12 | FILE | `/one/len-65537` 65537 |
| 13 | FILE | `/one/len-131071` 131071 |
| 14 | FILE | `/one/len-131072` 131072 |
| 15 | FILE | `/one/len-131073` 131073 |
| 16 | FILE | `/one/len-1048575` 1048575 |
| 17 | FILE | `/one/len-1048576` 1048576 |
| 18 | FILE | `/one/len-1048577` 1048577 |
| 19 | FILE | `/one/big` 8388608 |
| 20 | DIR | `/one/a` |
| 21 | DIR | `/one/a/b` |
| 22 | DIR | `/one/a/b/c` |
| 23 | DIR | `/one/a/b/c/d` |
| 24 | FILE | `/one/a/b/c/d/deep` 10000 |
| 25 | FILE | `/one/`LONG 3000 |
| 26 | DIR | `/one/many` |
| 27 | MANY | `/one/many` 0 49 |
| 28 | MANY | `/one/many` 50 99 |
| 29 | MANY | `/one/many` 100 149 |
| 30 | MANY | `/one/many` 150 199 |
| 31 | DIR | `/one/change` |
| 32 | FILE | `/one/change/append` 70000 |
| 33 | MORE | `/one/change/append` 200001 |
| 34 | FILE | `/one/change/middle` 300000 |
| 35 | OVER | `/one/change/middle` 100001 66000 |
| 36 | FILE | `/one/change/size` 150000 |
| 37 | SIZE | `/one/change/size` 5000 |
| 38 | SIZE | `/one/change/size` 140001 |
| 39 | FILE | `/one/change/old-name` 7000 |
| 40 | MOVE | `/one/change/old-name` `/one/change/new-name` |
| 41 | FILE | `/one/change/from` 20000 |
| 42 | FILE | `/one/change/over` 90000 |
| 43 | MOVE | `/one/change/from` `/one/change/over` |
| 44 | FILE | `/one/change/mover` 12000 |
| 45 | MOVE | `/one/change/mover` `/one/a/b/mover` |
| 46 | FILE | `/one/change/gone` 500000 |
| 47 | DROP | `/one/change/gone` |
| 48 | DIR | `/one/change/empty` |
| 49 | RMDIR | `/one/change/empty` |
| 50 | DROP | `/one/many/f010` |
| 51 | DROP | `/one/many/f060` |
| 52 | DROP | `/one/many/f110` |
| 53 | DROP | `/one/many/f199` |
| 54 | FILE | `/one/last-1` 100 |
| 55 | FILE | `/one/last-2` 70000 |
| 56 | FILE | `/one/last-3` 600000 |

56 steps, which write 14314386 bytes. They are 968 calls: 436 write, 232 sync a file, 50 sync a folder. The last sync is call 952. Behind them the pool has 226 files with 13644893 bytes, and 7 folders beside the root.

## 5. The list of start 2

It begins with what start 1 has to leave, all of it.

| k | Step | |
|---|---|---|
| 1 | DIR | `/two` |
| 2 | FILE | `/two/big` 4194304 |
| 3 | DROP | `/one/big` |
| 4 | FILE | `/two/after` 3000000 |
| 5 | MORE | `/one/len-0` 4097 |
| 6 | OVER | `/one/len-1048576` 524287 131074 |
| 7 | SIZE | `/one/len-131073` 0 |
| 8 | MORE | `/one/len-131073` 66000 |
| 9 | SIZE | `/one/change/over` 1 |
| 10 | MOVE | `/one/change/new-name` `/two/from-one` |
| 11 | MOVE | `/two/after` `/one/len-4096` |
| 12 | DROP | `/one/a/b/c/d/deep` |
| 13 | RMDIR | `/one/a/b/c/d` |
| 14 | RMDIR | `/one/a/b/c` |
| 15 | DROP | `/one/many/f000` |
| 16 | DROP | `/one/many/f100` |
| 17 | DIR | `/two/many` |
| 18 | MANY | `/two/many` 0 49 |
| 19 | OVER | `/one/last-3` 0 65536 |
| 20 | MORE | `/one/`LONG 5000 |
| 21 | FILE | `/two/last-1` 200 |
| 22 | MORE | `/one/last-1` 4096 |
| 23 | FILE | `/two/last-3` 300000 |

23 steps, which write 7799032 bytes. They are 314 calls: 174 write, 59 sync a file, 15 sync a folder. The last sync is call 305. Behind them the pool has 275 files with 12692839 bytes, and 7 folders beside the root.

## 6. What is compared

For every folder the list of names, as bytes; each name once, `.` and `..` aside. For every name the kind (folder or plain file, nothing else), the mode, the user and the group; one that is missing is a difference. For every file its length and every byte, that nothing comes behind its
end, and that it has one link. Within one look no two names may have the same file, where the reader can see that. Not compared: times, the number that a file has, the links of a folder, the order of a listing.

Let T(k) be all of this behind step k of a start, and T(0) what the start has to find. Behind the good last line it is T(n) for n steps.

## 7. What an early end may leave

S(c) is the pool behind call c, and S(0) is T(0). A call to sync changes nothing in it.

**What is known.** F is the last call to sync that was answered as good, or 0. G is the last call that was asked for, or 0. Where call G is a write, and its answer was a count that is too low, that count is N: then the call is taken everywhere below as one of N bytes. A write that was answered with an error, or not at all, may have left any of its bytes. The program keeps all of this and says it,
as numbers, in the line before its last one. Where that line is missing, F is the last call of step K, the last one that was seen to be saved, or 0, and G is the last call of the start. A film shows what was meant, and F and G are never made narrower than what was seen (Astra).

Numbers that the program has said have to fit: F is 0 or a call to sync, F is not above G, G not above the last call of the start, and no call between the two is a sync.

Where `halt` was answered as good, the pool is T(n) for n steps, and nothing else will do, whatever went wrong behind that answer. Where the program has said that nothing was written, no byte of partition 3 has changed.

In every other case the judge says one of four things:

| | |
|---|---|
| IN ORDER | The pool is S(c) for a c from F to G. Or it is S(c) for a c from F to G - 1, and call c + 1 is a write, of which the first b bytes are there and no others, for a b from 1 to one less than all of them: a file that grows ends behind them, one that does not has its old bytes behind them |
| OUT OF ORDER | It is not in order, but the table below has it |
| NOT ALLOWED | Everything else, and every pool that does not open, has damage, or does not say all that is compared |
| NO VERDICT | The judge has not seen all that it needs: partition 3 is not whole in the Mac's file, K cannot be read, the program's numbers do not fit, the judge itself failed or took too long. That is no fault of the card's, and nothing good either (Astra) |

**Out of order.** Let E be a call to sync, or 0, from F to G, and W the calls behind E, up to the next sync, but not beyond G. The pool is S(E), and each thing that W changes is in one of these states, without regard to the others:

| Changed in W by | What may be there |
|---|---|
| FILE, MANY | no file, or the file with its mode, user and group, and with a length from 0 to the end of the last write to this file in W, which is 0 if W has none. Each byte of it is the stream's or 0 |
| MORE | a length from the old one to the end of the last write to this file in W, which is the old one if W has none. The old bytes as they were. Each byte behind them is the stream's or 0 |
| OVER | the old length. Each byte that the writes to this file in W have is the old one or the stream's, all others as they were |
| DIR, SIZE, MOVE, DROP, RMDIR | as before the call, or as behind it. In MOVE that goes for both names at once |

W has more than one file only in the last three steps, where nothing was synced between them.

**What it is worth.** None of the four makes a start good that ended early, and no second start follows it. IN ORDER says that no promise was seen to be broken. OUT OF ORDER says more than that it is strange: a commit of Stratum's is the pool at one moment, and the calls come one after the other, so a pool that is out of order
has a reason that has to be found, in Stratum, in the kernel (section 3 has one way), in the card's server or in the card. The grade is a place to begin to look, and excuses nobody (Astra).

Old and new bytes can be the same by chance, so more than one place may fit. The judge names the lowest and the highest that do, each with its call, the step that the call is in, whether that step is done or under way, and the bytes of a write that is not whole. A pool that is out of order has no such call, so there the judge names the lowest and the highest E that fit. Where the line with the numbers was missing it says that too.
