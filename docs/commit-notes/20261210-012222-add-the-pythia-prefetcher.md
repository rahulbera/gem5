# mem-cache: Add the Pythia prefetcher

- **Date:** 2026-12-10 01:22   ·   **Branch:** pythia

## Goal
Provide the Pythia prefetcher in gem5, ported as-is from the DPC4
ChampSim module, so that it makes the same decisions as that module
while the gem5 cache and prefetch-queue framework is left as it is.

## Summary of changes
`PythiaPrefetcher` (a `QueuedPrefetcher`) wraps a framework-independent
SARSA agent: tile-coded Q-tables for the PC and the PC with the last
block delta, epsilon-greedy exploration, page and prefetch trackers,
and a reward for every action that is tracked (an in-page action whose
block is already tracked is dropped, as in the module). The defaults are
the DPC4 module's, except `high_bandwidth_level`: 3 is the 2-bit
equivalent of the module's threshold of 12 on its 16-level scale. The
three algorithm files are built with `-ffp-contract=off` to keep the
Q-values bit-exact, and two GTests are registered.

Validated against the module: two differential harnesses (0
divergences; all 8 planted bugs caught by both) and 18 and 13 GTests.
12 simulation runs with classic and Ruby/CHI caches check Pythia's
inputs and the squashing of queued prefetches.

Deliberate differences: stores and writebacks are hidden from the agent
but squash queued prefetches; the queue is `Queued`'s; the bandwidth
input is 2 bits and 0 until a memory controller sets it; there are no
ChampSim tag-check retries.

## Files changed
- `src/mem/cache/prefetch/Prefetcher.py` — add `PythiaPrefetcher` and
  its parameters, with the module's defaults (bandwidth threshold
  scaled to 2 bits).
- `src/mem/cache/prefetch/SConscript` — register the SimObject and the
  sources, build the algorithm with `-ffp-contract=off`, add the GTests.
- `src/mem/cache/prefetch/pythia.hh` — the prefetcher that connects the
  agent to a cache.
- `src/mem/cache/prefetch/pythia.cc` — access classification, feeding
  the agent, fills, prefetch issue and the statistics.
- `src/mem/cache/prefetch/pythia_agent.hh` — the agent: state, action
  choice, trackers, rewards and training.
- `src/mem/cache/prefetch/pythia_agent.cc` — the agent's implementation.
- `src/mem/cache/prefetch/pythia_learning_engine.hh` — the Q-learning
  engine and the exploration random numbers.
- `src/mem/cache/prefetch/pythia_learning_engine.cc` — the engine's
  implementation.
- `src/mem/cache/prefetch/pythia_feature_knowledge.hh` — the tile-coded
  Q-table of one feature.
- `src/mem/cache/prefetch/pythia_feature_knowledge.cc` — the table's
  implementation.
- `src/mem/cache/prefetch/pythia_agent.test.cc` — GTest of the agent.
- `src/mem/cache/prefetch/pythia_learning_engine.test.cc` — GTest of
  the engine, the feature tables and the random numbers.
