# mem-cache: Expose miss-queue fullness on CacheAccessor

- **Date:** 2026-12-11 16:31   ·   **Branch:** spp-ppf

## Goal
Allow hardware prefetchers to query whether the parent cache's miss
status holding register (MSHR) queue is full before recording or
issuing new prefetch candidates.

## Summary of changes
- Added a virtual `isMissQueueFull()` query (defaulting to `false`)
  to `CacheAccessor`.
- Implemented `BaseCache::isMissQueueFull()` via `mshrQueue.isFull()`
  and wired it through `BaseCache::CacheAccessorImpl`.

## Files changed
- `src/mem/cache/cache_probe_arg.hh` — add `CacheAccessor::isMissQueueFull()` defaulting to `false` so Ruby and mock accessors require no changes
- `src/mem/cache/base.hh` — add `BaseCache::isMissQueueFull()` and forward it from `BaseCache::CacheAccessorImpl`
