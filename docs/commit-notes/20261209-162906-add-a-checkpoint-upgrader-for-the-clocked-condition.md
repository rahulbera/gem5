# util: Add a checkpoint upgrader for clocked ConditionalPredictor

- **Date:** 2026-12-09 16:29   ·   **Branch:** pr/5-v26-virt

## Goal
Let pre-v26 checkpoints that carry a conditional branch predictor
restore on v26. #2817 (d55f46336f) made ConditionalPredictor a
ClockedObject, which restores a power state; the QPoints checkpoints
have an empty `...branchPred.conditionalBranchPred` section, so the
restore stopped with "Can't unserialize
'...conditionalBranchPred:currState'". Upstream added no upgrader.

## Summary of changes
New upgrader `cond-bpred-clocked`: every `*.conditionalBranchPred`
section without a power state gets the default one (`currState=0`,
`prvEvalTick=0`), plus its `power_state` child section. No predictor
contents are in these checkpoints, so nothing the simulation uses
changes.

Upgrade with `util/cpt_upgrader.py`, which also applies `arm-sme2`.
The SPEC checkpoints have no predictor section and only need
`arm-sme2`. Upgrade COPIES of the checkpoints, not a shared checkpoint
root in place (`-r` rewrites every `m5.cpt` under the tree). Make one
shadow directory per checkpoint: copy `m5.cpt` and the `.cow` disk
delta, and symlink the `store*.pmem` files. Upgrading a shared archive
in place needs the archive owner's decision.

The upgrade is one-way. `arm-sme2` pads `regs.vector` and
`regs.vector_element` (`util/cpt_upgraders/arm-sme2.py`), and gem5
stops on an array size mismatch, so an upgraded checkpoint does not
restore on pre-v26 binaries, including gem5 25.1. Keep the original
checkpoints for those. Upgrading needs no build: `cpt_upgrader.py`
loads `util/cpt_upgraders/*.py` itself. The compiled tag list matters
only for the binary that restores: an older v26 binary warns that it
lacks the `cond-bpred-clocked` tag but still restores.

Validation: the author reported that upgraded copies of all 27 QPoints
and 26 SPEC checkpoints restore on v26 and run a short O3 window. An
independent recheck on three QPoints (gin-2121, jq-2598, gson-1093,
`cpt.0`) restored through `configs/garfield/arm/virt_run.py` with
`--release kvm-host`, ran 1M warmup plus 20M O3 instructions, and the
guest registers matched each checkpoint's `provenance.json`. In atomic
runs of up to 6B instructions, gin-2121 and gson-1093 printed their
next replay markers; jq-2598 printed none in that window. Repeated runs
gave identical stats. Without the upgrade, restore stops on the
`conditionalBranchPred` `currState` error, and `arm-sme2` alone is not
enough. Not checked: a comparison with a pre-v26 run; a 20M-instruction
window does not touch the disk delta or the console.

## Files changed
- `util/cpt_upgraders/cond-bpred-clocked.py` — the new upgrader.
