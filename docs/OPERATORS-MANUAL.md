# Thylacine Operator's Manual

This index describes the *Thylacine Operator's Manual*: whom it is written for, how its source is organised, how it reaches a running system, and which sections exist. The manual itself is the set of section files under `docs/manual/`.

---

## Readers

The manual is written for an operator who is comfortable with commands, files, processes, and configuration, but who does not yet know Thylacine's architecture or terminology. A section serves two readers at once: one who needs a working invocation, and one who wants to understand the mechanism behind it.

The technical reference in the vault (`vault/system/`) is written for the developers of Thylacine itself. The manual describes the same system from the operator's side and is never authoritative on internal semantics; where the two disagree, the vault and the code decide.

---

## The writing guide

Every section is written to `docs/thylacine-operators-manual-writing-guide.md`, which is binding for all manual prose. The guide fixes the shape of a section (an untitled opening, then **In Practice**, then **Technical Details**), the reference voice, the language to avoid, and the requirement that every command, option, default, and error be verified against the current tree. Read it before drafting or revising a section.

---

## Source, installation, and rendering

Each section is one Markdown file, `docs/manual/NN-<name>.md`. The number orders the sections for sequential reading and does not appear in any heading; the name is what a reader types to open the section. Operating-system topics are numbered below 40; ported applications start at 40.

The source is installed in the operating system under `/manual` and read with the `manual` command, which emits Beacon markup (`docs/BEACON.md`). Under Halcyon a section is rendered with its headings, tables, and preformatted blocks; on a serial console or through a pipe the same section reads as plain text.

`docs/MANUAL-DESIGN.md` is binding for the source format, the reader, and the installation. It defines the Markdown subset a section may use: every accepted form has both a Beacon and a plain-text realization, and anything else is rejected by `manual --check`. The reader and the installation are built before further sections are written (operator decision, 2026-09-16).

---

## Sections

The integration image installs these checked sections:

| Name | Subject |
|---|---|
| `manual` | Reading the manual and choosing output format |
| `first-start` | The questions a copied system asks for its owner, and the recovery phrase |
| `halcyon` | The graphical session: tiles, chords, workspaces, Normal mode and history |
| `lantern` | Presenting a deck of slides |
| `namespace` | Namespaces: binding, mounting and who may create |
| `processes` | Processes, memory figures and the prowl display |
| `remote-files` | Haul, network mounts and service posting |
| `view` | Inline images and textual fallback |
| `gallery` | Graphical image viewing |
| `nocturne` | Audio playback and mixing |
| `imperium` | Imperium and secure attention |
| `umask` | The creation mask and the directory's limit on a new entry's mode |
| `file-times` | Access, modification and change times; `touch` and `cp -p` |
| `environment` | Environment variables, `/env` and `env` |
| `file-locks` | Byte-range locks: `fcntl`, `flock`, their two owners and what a lock does to cached data |
| `mac` | A Mac's shared folders and clipboard at `/mnt/mac`, served by the Mac app |
| `boosty` | The web browser: its window, addresses, search, private windows and pages that fail |
| `dosbox` | DOSBox-X launch and configuration |

The remaining planned sections cover Utopia and native utilities, Vivarium,
containers, Alpine utilities and shell, and the bundled Quake variants.

The writing order is not the book order; each section is numbered by the rule above.

Three pages written before the guide are kept as drafts in `docs/manual-drafts/`, which is neither checked nor installed. A draft returns to `docs/manual/` when it has been rewritten to the guide and passes `manual --check`.

| Draft | Subject | State |
|---|---|---|
| `manual-drafts/00-overview.md` | Overview | A Phase-0 plan (2026-05-04) that describes intended phases rather than the current system. |
| `manual-drafts/40-dosbox.md` | DOSBox-X | Written 2026-09-05 to the earlier page template. |
| `manual-drafts/41-audio.md` | Audio (Nocturne) | Written 2026-09-05 to 2026-09-07 to the earlier page template. |

---

## Maintenance

A section is added when the facility it describes has settled, so sections appear one at a time as deliberate work. Once a section exists, a change to the user-visible behaviour of its facility updates that section in the same commit, and the update follows the writing guide.

---

## Revision history

| Date | Change | Reason |
|---|---|---|
| 2026-05-04 | Scaffolded as `docs/USER-MANUAL.md` (Phase 0). | Index and page template for a user manual. |
| 2026-09-05 | Revived; added the `/manual` plan and the first chapter (`40-dosbox.md`). | Operator decision; supersedes the 2026-05-31 deferral to v1.0-rc. |
| 2026-09-16 | Renamed to `docs/OPERATORS-MANUAL.md`; the writing guide adopted and the earlier page template withdrawn; the reader and `/manual` installation to be built before further sections. | Operator decisions. |
| 2026-09-16 | `docs/MANUAL-DESIGN.md` adopted (source format, the `manual` reader, installation); the three earlier pages moved to `docs/manual-drafts/`. | Operator sign-off: nothing is installed until it is written to the guide. |
| 2026-09-16 | The first sections and their writing order set, starting with Utopia; Containers remains a section of its own. | Operator decision. |
| 2026-09-23 | `13-processes.md` (Processes and memory) added: the process list, `ps`, `prowl` with its memory view, `/proc/<pid>/status` and `/ctl/memory`; the `imperium` row added to the sections table, which had lacked it since `18-imperium.md` landed. | The prowl-6 sub-chunk (the B-1a' capacity figures reach the manual); index currency. |
| 2026-09-28 | `10-halcyon.md` (Halcyon) and `11-lantern.md` (Presentations with Lantern) added, with the device scenario `ls-halcyon-manual`, which performs the Halcyon section's tasks on the default image. | Operator vote (2026-09-28): the Halcyon chapter and the lantern section as a chunk of their own, before the next feature. |
| 2026-10-22 | `20-file-times.md` (File Times) added; the `namespace` and `umask` rows added to the sections table, which had lacked them since `12-namespace.md` and `19-umask.md` landed. | G12 (setting file times, operator vote 17) reaches the manual; index currency. |
| 2026-10-22 | `21-environment.md` (The Environment) added: the per-process `/env`, `env` (which now sets variables for a command, `-i`, and prints the environment), and the `ut` redirect that sets nothing. | Native `env` reaches the manual with its fix. |
| 2026-11-02 | `22-file-locks.md` (File Locks) added, and the Limitations of `20-file-times.md` corrected: a read-only descriptor served from the cache now connects to its file for a times or mode change (operator votes 20, 34, 35; B-3h). | The kernel's `SYS_FILE_LOCK` and Pouch's `fcntl` locks and `flock`. |
| 2026-12-23 | `23-mac.md` (A Mac's Folders and Clipboard) added; `14-remote-files.md` says that the Mac app does not connect a guest to the Mac's loopback. | The tree at `/mnt/mac` has its Folders menu, and the app's network its final settings. |
| 2026-12-25 | `24-shutdown.md` (Shutting Down) added; `18-imperium.md` has the operand `power`. | The power button's driver carries a shutdown through, and an imperium can give the right to begin one. |
| 2026-12-27 | `25-boosty.md` (Boosty) added. | The browser has its window: tabs, the address line and pages in processes of their own. |
| 2026-12-25 | `02-first-start.md` (The First Start) added. | A copied system gets its owner at its first start (votes M126, M127), and `!recover` shows what is typed. |
| 2026-12-28 | `13-processes.md`: the memory that some boards keep for the buffers of their devices, and the three lines of `/ctl/memory` that show it. | On the first bare metal target the devices reach a part of the memory only. |
