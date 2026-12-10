# mem-cache: Print the PC in Queued::notify only if there is one

- **Date:** 2026-12-10 01:22   ·   **Branch:** pythia

## Goal
Stop `Queued::notify` from asserting on accesses that have no PC when
the `HWPrefetch` debug flag is on. This is a change to the shared
queued-prefetcher framework, not to one prefetcher.

## Summary of changes
The "Notify miss" and "Notify hit" `DPRINTF`s called
`PrefetchInfo::getPC()`, which asserts `hasPC()`. They now print the PC
when there is one and 0 otherwise. Prefetcher behaviour is unchanged.

## Files changed
- `src/mem/cache/prefetch/queued.cc` — guard the PC in the two
  `HWPrefetch` `DPRINTF`s of `Queued::notify` with `hasPC()`.
