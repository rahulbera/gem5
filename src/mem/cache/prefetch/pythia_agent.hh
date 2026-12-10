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
 * The agent of Pythia: the bookkeeping around the learning engine.
 *
 * Reproduces the DPC4 module's pythia.cc (operate and fill entry points),
 * pythia_aux.cc and pythia_helper.{h,cc}: the per-page signature table,
 * the prefetch tracker with the rewards and the training on eviction, the
 * choice of the prefetch degree, and the generation of the prefetch
 * addresses. The released configuration of the module is the default of
 * AgentConfig.
 *
 * This file must stay free of gem5 SimObject, packet, request, probe and
 * statistics headers, so that it can be unit tested on its own and
 * compiled together with the DPC4 sources to check that both make the
 * same decisions.
 */

#ifndef __MEM_CACHE_PREFETCH_PYTHIA_AGENT_HH__
#define __MEM_CACHE_PREFETCH_PYTHIA_AGENT_HH__

#include <array>
#include <bitset>
#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

#include "base/types.hh"
#include "mem/cache/prefetch/pythia_learning_engine.hh"

namespace gem5
{

namespace prefetch
{

namespace pythia
{

/** The outcomes an action is rewarded for (DPC4: RewardType). */
enum class RewardType
{
    /** The prefetched block was demanded after it was filled. */
    Timely,
    /** The prefetched block was demanded before it was filled. */
    Untimely,
    /** The prefetched block was never demanded. */
    Incorrect,
    /** The action was not to prefetch. */
    NoPrefetch,
    /** The action pointed outside the page. */
    OutOfPage,

    NumRewardTypes
};

/** The reward of each outcome. */
struct Rewards
{
    int32_t timely = 20;
    int32_t untimely = 12;
    int32_t incorrect = -8;
    int32_t noPrefetch = -4;
    int32_t outOfPage = -12;
};

/**
 * The parameters of the agent. The defaults are those of the DPC4
 * module (pythia_params.h).
 */
struct AgentConfig
{
    /** Learning rate. */
    float alpha = static_cast<float>(0.006508802942367162);
    /** Discount factor. */
    float gamma = static_cast<float>(0.556300959940946);
    /** Probability of choosing a random action. */
    float epsilon = static_cast<float>(0.0018228444309622588);
    /** Seed of the exploration random numbers. */
    uint32_t seed = 200;

    /** The block deltas the agent chooses from; 0 means no prefetch. */
    std::vector<int32_t> actions = {1,  3,  4,  5,  10, 11, 12, 22,
                                    23, 30, 32, -1, -3, -6, 0};

    /** Pages of the signature table (DPC4: st_size). */
    unsigned signatureTableSize = 64;
    /** Actions of the prefetch tracker (DPC4: pt_size). */
    unsigned prefetchTrackerSize = 256;
    /** Actions remembered per page to choose the degree. */
    unsigned actionTrackerSize = 2;

    /** Rewards at low bandwidth. */
    Rewards rewards;
    /** Rewards at high bandwidth. */
    Rewards highBandwidthRewards = {20, 12, -14, -2, -12};

    /**
     * Degree selection, with degrees between 1 and 64: degrees[i] is used
     * while the confidence of the action on the page is at most
     * degreeThresholds[i], and the last degree beyond the last threshold.
     * The thresholds ascend. An action not yet tracked on its page always
     * prefetches one block.
     */
    std::vector<int32_t> degreeThresholds = {1, 3, 8};
    std::vector<int32_t> degrees = {1, 2, 4, 6};
    /** The same at high bandwidth. */
    std::vector<int32_t> highBandwidthDegreeThresholds = {1, 3, 8};
    std::vector<int32_t> highBandwidthDegrees = {1, 2, 4, 6};

    /** Tilings and tiles of each feature: PC, PC and delta. */
    std::vector<unsigned> numTilings = {3, 3};
    std::vector<unsigned> numTiles = {128, 128};

    /**
     * The bandwidth is high when its level, 0 to 3, is at least this.
     * 4 means never.
     */
    unsigned highBandwidthLevel = 3;

    /** log2 of the block size. */
    unsigned logBlockSize = 6;
    /** log2 of the page size; a page must hold exactly 64 blocks. */
    unsigned logPageSize = 12;
};

/** How often a delta was newly prefetched on a page. */
struct ActionTrackerEntry
{
    int32_t action;
    int32_t confidence;
};

/** What the agent knows about a page (DPC4: Scooby_STEntry). */
struct SignatureTableEntry
{
    /** Blocks in a page; the in-page bound of the prefetch offsets. */
    static constexpr unsigned blocksPerPage = 64;

    Addr page;
    /** Offset of the last access to the page, in blocks. */
    unsigned lastOffset;
    /** Offset delta between the last two accesses; 0 for the first. */
    int32_t lastDelta = 0;
    /** The offsets some action already predicted. */
    std::bitset<blocksPerPage> predictedOffsets;
    /** The latest actions on the page, least recently used first. */
    std::deque<ActionTrackerEntry> actionTracker;

    SignatureTableEntry(Addr page, unsigned offset)
        : page(page), lastOffset(offset)
    {}

    /** Records an access to the page. */
    void update(unsigned offset);

    /**
     * Records that an action predicted an offset of the page, unless the
     * offset was predicted already.
     */
    void trackPrefetch(unsigned pred_offset, int32_t action,
                       unsigned action_tracker_size);

    /** Counts a use of an action, or starts tracking it. */
    void insertActionTracker(int32_t action, unsigned action_tracker_size);

    /**
     * Looks an action up in the action tracker.
     * @param conf Set to the confidence of the action, 0 if not found.
     */
    bool searchActionTracker(int32_t action, int32_t &conf) const;
};

/** An action waiting for its reward (DPC4: Scooby_PTEntry). */
struct TrackerEntry
{
    /** Whether the action prefetched a block. */
    bool hasAddress = false;
    /** The prefetched block; meaningless without hasAddress. */
    Addr address = 0;
    State state;
    unsigned actionIndex = 0;
    /** Whether the prefetched block was filled into the cache. */
    bool isFilled = false;
    bool hasReward = false;
    int32_t reward = 0;
    RewardType rewardType = RewardType::NoPrefetch;
};

class Agent
{
  public:
    /** What the agent counted, for the statistics. */
    struct Counters
    {
        /** Actions chosen at random. */
        uint64_t explored = 0;
        /** Actions chosen as the best known. */
        uint64_t exploited = 0;
        /** Exploitations that fell back to the first action. */
        uint64_t fallbacks = 0;
        /** Prefetch addresses returned. */
        uint64_t prefetchesGenerated = 0;
        /** Actions that chose not to prefetch. */
        uint64_t noPrefetchActions = 0;
        /** Actions that pointed outside the page. */
        uint64_t outOfPageActions = 0;
        /** Rewards given, by outcome. */
        std::array<uint64_t, static_cast<size_t>(RewardType::NumRewardTypes)>
            rewards = {};
        /** Training steps of the learning engine. */
        uint64_t trainings = 0;
        /** Fills that matched a tracked prefetch. */
        uint64_t fillsMatched = 0;
        /** Accesses that saw high bandwidth. */
        uint64_t highBandwidthAccesses = 0;
    };

    explicit Agent(const AgentConfig &config);

    /**
     * Observes an access: rewards the tracked prefetch of the address,
     * updates the page's history and picks an action.
     * DPC4: pythia.cc pythia::prefetcher_cache_operate()
     * @param address Block address of the access.
     * @param pc PC of the access.
     * @return The prefetch addresses, in the order to issue them.
     */
    std::vector<Addr> operate(Addr address, Addr pc);

    /** Observes the fill of a block into the cache. */
    void registerFill(Addr address);

    /**
     * Sets the memory bandwidth level, 0 to 3, which the agent reads
     * whenever the DPC4 module reads the bandwidth.
     */
    void setBandwidthLevel(unsigned level);

    /** Whether the bandwidth level counts as high. */
    bool isHighBandwidth() const;

    Counters counters() const;

    const AgentConfig &
    getConfig() const
    {
        return config;
    }

    /** The agent's state, for tests. @{ */
    const LearningEngine &
    getEngine() const
    {
        return engine;
    }
    const std::deque<SignatureTableEntry> &
    getSignatureTable() const
    {
        return signatureTable;
    }
    const std::deque<TrackerEntry> &
    getPrefetchTracker() const
    {
        return prefetchTracker;
    }
    const std::optional<TrackerEntry> &
    getLastEvicted() const
    {
        return lastEvicted;
    }
    /** @} */

  private:
    SignatureTableEntry &updateLocalState(Addr page, unsigned offset);

    void predict(Addr page, unsigned offset, const State &state,
                 std::vector<Addr> &prefetches);

    TrackerEntry *track(bool has_address, Addr address, const State &state,
                        unsigned action_index);

    unsigned getDynamicPrefetchDegree(Addr page, int32_t action) const;

    void genMultiDegreePrefetches(Addr page, unsigned offset, int32_t action,
                                  unsigned degree,
                                  std::vector<Addr> &prefetches) const;

    void rewardDemand(Addr address);
    void rewardEviction(TrackerEntry &entry);
    void assignReward(TrackerEntry &entry, RewardType type);
    int32_t computeReward(RewardType type) const;
    void train(const TrackerEntry &curr_evicted, TrackerEntry &last_evicted);
    TrackerEntry *searchTracker(Addr address);
    void trackInSignatureTable(Addr page, unsigned pred_offset,
                               int32_t action);

    /** The address of a block of a page. */
    Addr blockAddress(Addr page, unsigned offset) const;

    const AgentConfig config;

    LearningEngine engine;

    /** Pages in LRU order, the most recently used last. */
    std::deque<SignatureTableEntry> signatureTable;

    /** Actions in the order they were taken. */
    std::deque<TrackerEntry> prefetchTracker;

    /** The action that left the tracker last, kept to train with. */
    std::optional<TrackerEntry> lastEvicted;

    unsigned bandwidthLevel = 0;

    Counters stats;
};

} // namespace pythia
} // namespace prefetch
} // namespace gem5

#endif // __MEM_CACHE_PREFETCH_PYTHIA_AGENT_HH__
