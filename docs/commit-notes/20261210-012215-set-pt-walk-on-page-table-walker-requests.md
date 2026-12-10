# arch-x86,arch-riscv: Set PT_WALK on page-table walker requests

- **Date:** 2026-12-10 01:22   ·   **Branch:** pythia

## Goal
Mark the page-table reads of the x86 and RISC-V walkers as such, as the
Arm walker already does, so that a cache or a prefetcher can tell them
from the loads of a program on every CPU ISA.

## Summary of changes
`Request::PT_WALK` is added to the flags of the first request of each
walk. The later reads of a walk and the accessed/dirty write-back are
built from the flags of the request before them and carry it too. Only
the Arm MMU tests the flag today, so simulation behaviour is unchanged;
memory traces now show the bit for x86 and RISC-V walks. Both walker
objects were compiled in X86 and RISCV builds.

## Files changed
- `src/arch/x86/pagetable_walker.cc` — set `PT_WALK` in `setupWalk()`.
- `src/arch/riscv/pagetable_walker.cc` — set `PT_WALK` in
  `createReqPacket()`.
