# mem-cache: Keep the PC on the request of an L1D software prefetch

- **Date:** 2026-12-10 01:22   ·   **Branch:** pythia

## Goal
Make the PC of a software prefetch visible to the L1D's own fill of the
block and to the caches and prefetchers below it, so that no feature
that depends on the PC starves of it there.

## Summary of changes
When a software prefetch misses in the L1D, `Cache::handleTimingReqMiss`
answers the core and continues the miss with a new request that copies
the address, size, flags and requestor. It now also copies the PC when
the original request has one. Requests without a PC are unchanged. The
rebuilt request is the one the L1D fills the block with, so the
`SHiPPC` replacement policy (at the L1D and below) now signs the block
with the PC, and the PC-indexed prefetchers below the L1D now see it.
`SHiPMem` signs by address and is unaffected. Results change for
workloads that issue software prefetches; this is the intent. Ruby's
`RubyPort` is not changed.

## Files changed
- `src/mem/cache/cache.cc` — copy the PC to the request rebuilt for a
  software prefetch that misses in the L1D.
