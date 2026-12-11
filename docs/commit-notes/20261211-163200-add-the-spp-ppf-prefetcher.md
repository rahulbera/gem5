# mem-cache: Add the SPP+PPF prefetcher

- **Date:** 2026-12-11 16:32   ·   **Branch:** spp-ppf

## Goal
Implement Signature Path Prefetching with Perceptron-based Prefetch
Filtering (SPP+PPF; Bhatia et al., ISCA 2019) in gem5 following the
DPC3 reference module in `CMU-SAFARI/Pythia` (`prefetcher/ppf_dev*`),
with full standalone GoogleTest coverage and consistent access
filtering alongside `PythiaPrefetcher`.

## Summary of changes
- Added a pure-C++ algorithmic engine (`gem5::prefetch::spp_ppf::Engine`)
  implementing DPC3's 256-entry LRU Signature Table (`sig = 0` on
  non-GHR miss), 2,048x4 tagless hashed Pattern Table (`c_delta = 0`
  init, no sibling decrement), 7-bit sign-magnitude signature updates,
  8-entry page-crossing GHR, 9-feature hashed perceptron (64B
  block-aligned trigger address feature, 5-bit weights in `[-16, +15]`,
  `-5 / -15 / +90 / -80` thresholds), 1,024-entry Prefetch and Reject
  Tables (`pf_q_tail < 32` reject-recording cap), and full cache/MSHR/PFQ
  gating so dropped or already-present addresses never pollute
  `prefTable`.
- Added `SignaturePathPPF` inheriting directly from `Queued` with
  `Pythia`-aligned access filtering (`prefetch_on_access=True`,
  `prefetch_on_pf_hit=False`, `on_miss=False`, `on_inst=False`,
  `on_write=True`, `cache_snoop=True`): observes demand loads and
  upper-level data prefetches (with PC 0), hides instruction fetches,
  page-table walks, writebacks, and stores while letting writebacks and
  stores squash `pfq`.
- **Extending to L3:** Currently L2-only; candidates in
  `[thresholdLow, thresholdHigh)` still advance lookahead, seed the
  GHR, and enter `rejTable` without filling L2. When a shared L3 is
  added, inject them directly into L3's prefetch queue at the
  `cand.sum < cfg.thresholdHigh` branch in
  `signature_path_ppf_engine.cc` rather than using `L2.tempBlock`
  pass-through (see `ACTION-ITEMS.md` item 6 for the full design and
  pitfalls to avoid).
- Added 15 deterministic GoogleTests in `signature_path_ppf.test.cc`.

## Files changed
- `src/mem/cache/prefetch/signature_path_ppf_engine.hh` — pure-C++ SPP+PPF engine interface, configuration, and access classifier
- `src/mem/cache/prefetch/signature_path_ppf_engine.cc` — DPC3 SPP+PPF engine implementation (ST, PT, GHR, 9-feature perceptron, Prefetch/Reject filter, lookahead & gating)
- `src/mem/cache/prefetch/signature_path_ppf.hh` — `SignaturePathPPF` `Queued` SimObject wrapper declaration and stats group
- `src/mem/cache/prefetch/signature_path_ppf.cc` — parameter/geometry validation, `notify()` access filter, `calculatePrefetch()` cache/MSHR/PFQ gating, and `notifyEvict()` wiring
- `src/mem/cache/prefetch/signature_path_ppf.test.cc` — 15 standalone GoogleTest cases covering hashing, ST/PT/GHR, perceptron features/training, eviction, gating, and accounting invariants
- `src/mem/cache/prefetch/Prefetcher.py` — add `SignaturePathPPFPrefetcher(QueuedPrefetcher)` SimObject and DPC3 default parameters
- `src/mem/cache/prefetch/SConscript` — register `SignaturePathPPFPrefetcher`, engine/wrapper sources, and `signature_path_ppf.test` GTest target
