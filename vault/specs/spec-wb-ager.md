---
id: spec-wb-ager
type: spec
title: "wb_ager.tla"
models: [sub-kernel-ninep-dev9p]
pins: [inv-i9]
cfgs:
  - "wb_ager.cfg -- clean: two opens, three runs, two failures, one flush given up: TypeOK, NoneForgotten, Lands (164,759 distinct)"
  - "wb_ager_buggy_clear_late.cfg -- BUGGY_CLEAR_LATE: the flag is cleared behind the look (NoneForgotten)"
  - "wb_ager_buggy_arm_early.cfg -- BUGGY_ARM_EARLY: a writer arms before its run is visible (NoneForgotten)"
  - "wb_ager_buggy_refused_marked.cfg -- BUGGY_REFUSED_MARKED: a run whose job was refused keeps its mark (NoneForgotten)"
  - "wb_ager_buggy_young_ignored.cfg -- BUGGY_YOUNG_IGNORED: a look that finds only young runs sleeps without an end (NoneForgotten)"
  - "wb_ager_buggy_air_forgotten.cfg -- BUGGY_AIR_FORGOTTEN: a look that finds a run in the air counts it as landed (NoneForgotten)"
  - "wb_ager_buggy_job_silent.cfg -- BUGGY_JOB_SILENT: a job that waited takes its mark down and tells nobody of the run that stands (NoneForgotten)"
gate: "specs/check-wb-ager.sh, on any change to wb_ager_arm, wb_sweep, dev9p_wb_ager_main, where wb_since or wb_aging is set, or the end of dev9p_lock_flush_job_run"
created: 2026-12-28
updated: 2026-12-29
---
## Abstraction

What a program appends to a file is held in the kernel for a second. One
thread, the ager, has it flushed then, and sleeps without an end while nothing
is held. So whoever begins a run has to wake it, by one flag.

The model is the writer of each open (its run becomes visible, then it arms:
two steps), the ager (it clears the flag, looks at one open after the other,
and sleeps to the time it found or until the flag is set), and the closer's
job (it flushes; on a closer that ends the run, landed or lost). Anybody else may
flush a run at any moment, which takes time: it lands, or is given up for a caught
note with the run kept. The ager queues nothing beside such a flush and looks again.
A job that meets one waits, owes the run that it met and no later one, and arms the
ager for a run that was begun meanwhile. A job may be refused for want of
memory. Time is one step for each run, from young to old.

## What it pins

- **`NoneForgotten`**: while the ager sleeps without an end and nobody is about
  to arm it, each run that is held has a job on its way.
- **`Lands`**: a run that is held is flushed at some time, though nobody but the
  ager flushes.

## What it leaves out

The wire, and what a flush does to the caches (`fs_cache.tla`, whose flush may
come at any time, so the ager adds no step there). The sleeper's own check under
its lock and the wake-up (`scheduler.tla`). That the flag's clearing is seen in
order with the look is an argument about locks and not the model's: the look
takes each open's lock, and so did the writer.
