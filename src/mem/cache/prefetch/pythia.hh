/*
 * Copyright (c) 2026 Rahul Bera
 * All rights reserved.
 *
 * Ported from the Pythia module of CMU-SAFARI/ChampSim
 * (prefetcher/pythia); Pythia: Bera et al., MICRO 2021.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/**
 * @file
 * Pythia, a data prefetcher that learns with reinforcement learning.
 *
 * Reference:
 *   Bera, R., Kanellopoulos, K., Nori, A., Shahroodi, T., Subramoney, S.,
 *   Mutlu, O. (2021). Pythia: A Customizable Hardware Prefetching
 *   Framework Using Online Reinforcement Learning. MICRO-54.
 *   https://arxiv.org/abs/2109.12021
 *
 * This is a port of the Pythia module of the 4th Data Prefetching
 * Championship (DPC4): CMU-SAFARI/ChampSim, directory prefetcher/pythia.
 * Given the same sequence of accesses, it makes the same decisions as that
 * module: the same actions, the same prefetch addresses in the same
 * order, and bit-identical Q-tables. The algorithm lives in the files
 * pythia_feature_knowledge, pythia_learning_engine and pythia_agent, which
 * use nothing from gem5 but base/types.hh; this class connects the agent
 * to a gem5 cache. The agent's structure follows the module's.
 *
 * Only the configuration that module ships is implemented: a SARSA agent
 * with epsilon-greedy exploration, whose state is the PC of the access and
 * the last block delta on its page. Two tile-coded Q-tables, one per
 * feature (the PC alone and the PC with the delta), are pooled by taking
 * the larger Q-value. Every action is a block delta of less than a page
 * (an action that leaves the page is penalised), or no prefetch. The
 * action is rewarded when the block it prefetched is demanded (more if it
 * was already filled) or, when it leaves the prefetch tracker unrewarded,
 * penalised; the agent is trained with each pair of consecutive actions
 * that leave the tracker. The number of blocks prefetched along the chosen
 * delta, the degree, follows how often that delta was newly prefetched on
 * the page recently. The defaults of the parameters are the module's.
 *
 * What the agent is trained with follows the module, which sees the loads
 * and prefetches that reach the cache it is attached to: instruction
 * fetches, writebacks, stores and page-table walks are ignored. Stores
 * are what a core writes: the reads for ownership of the classic caches,
 * the writes of a core that a classic L1D sees (WriteReq or WriteLineReq
 * that no cache made) and the write commands that Ruby/CHI reports.
 * Writebacks, WriteClean and the like are the writes that a cache makes
 * and, with the accesses that are not reads at all, count as notRead.
 * Loads that need a writable block as part of an atomic or locked
 * operation, a swap or, with classic caches, a software prefetch count as
 * loads. Accesses without a PC are ignored, except for those of
 * prefetchers of an upper level, which the module sees with a PC of 0 and
 * so does this class. Fills of data blocks, but not of instructions, mark
 * the tracked prefetch of the block as filled.
 *
 * The decision is Pythia's, not the base prefetcher's: on_write is left
 * True, so every write that the base prefetcher passes on reaches
 * Pythia::notify. It still drops clean evicts and clean writebacks
 * (CleanEvict, WritebackClean), writes that the cache coalesces, cache
 * maintenance and software-prefetch commands. What reaches Pythia::notify,
 * the ignored accesses included, goes through Queued::notify as it does
 * for any queued prefetcher, which squashes the queued prefetches of the
 * block accessed (queue_squash): a store, and also a writeback. Were
 * writes filtered out, the writes among them (a writeback, or a store that
 * reaches the prefetcher as a write command, as on Ruby/CHI or at a
 * classic L1D) would not squash the queued prefetch of their block;
 * classic L2 stores are ReadExReq reads and squash either way. A squashed
 * prefetch is not issued, so where writes do find queued blocks the timing
 * of fills, and with it what the agent sees and is rewarded for, differs
 * from a run that filters writes. The agent is shown none of the ignored
 * accesses and they generate no prefetches. on_inst is False because
 * Pythia is a data prefetcher (the module sees no instruction fetches), so
 * the instructionFetch counter stays 0.
 *
 * Memory bandwidth: the module reads a 4-bit DRAM bandwidth level. Here
 * the level has two bits and is set with setBandwidthLevel(), which a
 * memory controller can call; nothing in gem5 does yet, so the level is
 * 0. The bandwidth is high when the level is at least the parameter
 * high_bandwidth_level (3 by default, which corresponds to the module's
 * level 12 of 0 to 15); 4 turns the high-bandwidth behaviour off. The
 * level is read where the module reads it: when the state of an access
 * is built, which disables the fallback to the first action, when a
 * reward is computed and when the degree is chosen.
 *
 * Differences from the ChampSim module, which are left to the gem5
 * framework on purpose:
 *  - The prefetch queue (its size, drop policy, filtering and squashing)
 *    and the timing of the prefetches that leave it are those of
 *    Queued, not ChampSim's.
 *  - ChampSim calls the module again every time it retries a tag check;
 *    gem5 notifies the prefetcher once per accepted request.
 *  - Blocks allocated by a writeback are not reported as fills.
 *  - Ruby/CHI reports a demand that waited for an in-flight prefetch as
 *    a hit after the fill, so the prefetch is rewarded as timely.
 *  - On CHI the prefetchers of an upper level reach the L2 prefetcher
 *    only with upstream_prefetch_trains_prefetcher set.
 *  - Nothing is observed during atomic or functional warm-up.
 *  - On Ruby, software prefetches never reach the prefetcher:
 *    RubyPrefetcherProxy reports them as software-prefetch commands,
 *    which Base::probeNotify drops, so the agent does not learn from them.
 */

#ifndef __MEM_CACHE_PREFETCH_PYTHIA_HH__
#define __MEM_CACHE_PREFETCH_PYTHIA_HH__

#include <memory>
#include <optional>
#include <vector>

#include "base/statistics.hh"
#include "base/types.hh"
#include "mem/cache/prefetch/pythia_agent.hh"
#include "mem/cache/prefetch/queued.hh"

namespace gem5
{

struct PythiaPrefetcherParams;

namespace prefetch
{

class Pythia : public Queued
{
  public:
    Pythia(const PythiaPrefetcherParams &p);
    ~Pythia() = default;

    /** Creates the agent once the geometry of the cache is final. */
    void init() override;

    /**
     * Classifies the access and counts it, then passes it on to
     * Queued::notify, which squashes the queued prefetches of its block.
     * calculatePrefetch() shows only demand loads and prefetches of an
     * upper level to the agent.
     */
    void notify(const CacheAccessProbeArg &acc,
                const PrefetchInfo &pfi) override;

    void calculatePrefetch(const PrefetchInfo &pfi,
                           std::vector<AddrPriority> &addresses,
                           const CacheAccessor &cache) override;

    /** Marks the tracked prefetch of a filled block as filled. */
    void notifyFill(const CacheAccessProbeArg &arg) override;

    /**
     * Sets the memory bandwidth level, 0 (lowest) to 3, for a memory
     * controller to call. The agent reacts from its next read of the level.
     */
    void setBandwidthLevel(unsigned level);

  private:
    /**
     * Why an access is not shown to the agent. Store is a write that a
     * core makes, which the classic caches report as a read for ownership
     * or, at an L1D, a write command, and Ruby as a write command;
     * NotRead is what a cache makes, writebacks and the like.
     */
    enum IgnoreReason
    {
        InstructionFetch,
        NotRead,
        PageTableWalk,
        Store,
        NoPc,

        NumIgnoreReasons
    };

    /** Finds the reason a demand access is ignored, if any. */
    std::optional<IgnoreReason> ignoreReason(const PacketPtr &pkt) const;

    /** Adds what the agent counted since the last call to the stats. */
    void updateStats();

    pythia::AgentConfig agentConfig;
    std::unique_ptr<pythia::Agent> agent;

    unsigned bandwidthLevel = 0;

    /**
     * What calculatePrefetch() is being called for. Queued::notify()
     * calls it for every access the base prefetcher passes on, and the
     * agent must only see some of them.
     */
    enum class Observing
    {
        /** Not inside notify(). */
        Nothing,
        /** A demand load, which the agent is shown with its PC. */
        DemandLoad,
        /** A prefetch of an upper level, shown with a PC of 0. */
        UpperPrefetch,
        /** An ignored access: it only squashes queued prefetches. */
        Ignored
    };

    Observing observing = Observing::Nothing;

    /** The agent's counters when the stats were last updated. */
    pythia::Agent::Counters countersSeen;

    struct PythiaStats : public statistics::Group
    {
        PythiaStats(Pythia &parent);

        statistics::Scalar demandLoadsObserved;
        statistics::Scalar upperLevelPrefetchesObserved;
        statistics::Vector ignoredAccesses;
        statistics::Scalar actionsExplored;
        statistics::Scalar actionsExploited;
        statistics::Scalar fallbacks;
        statistics::Scalar prefetchesGenerated;
        statistics::Scalar noPrefetchActions;
        statistics::Scalar outOfPageActions;
        statistics::Vector rewards;
        statistics::Scalar trainings;
        statistics::Scalar fillsMatched;
        statistics::Scalar highBandwidthAccesses;
    } stats;
};

} // namespace prefetch
} // namespace gem5

#endif // __MEM_CACHE_PREFETCH_PYTHIA_HH__
