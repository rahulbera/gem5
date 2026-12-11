# configs: Wire spp-ppf into Garfield ARM --l2-prefetcher

- **Date:** 2026-12-11 16:32   ·   **Branch:** spp-ppf

## Goal
Expose `SignaturePathPPFPrefetcher` through the Garfield ARM
`--l2-prefetcher` command-line option as `spp-ppf`.

## Summary of changes
- Imported `SignaturePathPPFPrefetcher` and registered `"spp-ppf"`
  in `L2_PREFETCHER_FACTORIES` inside
  `configs/garfield/arm/cache_hierarchy.py`.

## Files changed
- `configs/garfield/arm/cache_hierarchy.py` — import `SignaturePathPPFPrefetcher` and add `"spp-ppf"` entry to `L2_PREFETCHER_FACTORIES`
