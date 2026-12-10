# configs: Add --l2-prefetcher option to Garfield ARM configs

- **Date:** 2026-12-10 13:21   ·   **Branch:** rbdev

## Goal
Allow selecting zero, one, or multiple L2 data prefetchers at runtime from the
Garfield ARM CLI without editing config scripts, enabling clean ablations across
L2 prefetchers such as BOP and Pythia.

## Summary of changes
- Added an L2 prefetcher factory map (`L2_PREFETCHER_FACTORIES`) and helper
  `_make_l2_prefetcher` in `configs/garfield/arm/cache_hierarchy.py` supporting
  `ampm`, `bop`, `dcpt`, `pythia`, `sbooe`, `slimampm`, `sms`, `spp`,
  `sppv2`, `stride`, and `tagged`. Empty list disables L2 prefetching
  (`NULL`), a single entry attaches directly, and multiple entries attach via
  `MultiPrefetcher`.
- Added `--l2-prefetcher` (`nargs="*"`, space- or comma-separated, `none` or
  empty to disable) and `resolve_l2_prefetchers` in
  `configs/garfield/arm/sim_opts.py`, preserving default `bop` when omitted and
  keeping `--disable-l2-prefetch` compatible.

## Files changed
- `configs/garfield/arm/cache_hierarchy.py` — Add `L2_PREFETCHER_FACTORIES`,
  `L2_PREFETCHERS`, `_make_l2_prefetcher`, and `l2_prefetchers` parameter on
  `NeoverseV2CacheHierarchy`.
- `configs/garfield/arm/sim_opts.py` — Add `--l2-prefetcher` CLI option and
  `resolve_l2_prefetchers`; wire into `cache_kwargs` and `describe`.
