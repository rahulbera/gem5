/*
 * Copyright (c) 2026 Rahul Bera
 * All rights reserved.
 *
 * Ported from the SPP+PPF module of CMU-SAFARI/Pythia
 * (prefetcher/ppf_dev*); PPF: Bhatia et al., ISCA 2019.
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
 * Signature Path Prefetcher with Perceptron-Based Prefetch Filtering
 * (SPP+PPF).
 *
 * Reference:
 *   Bhatia, E., Chacon, G., Pugsley, S., Teran, E., Gratz, P. V.,
 *   Jimenez, D. A. (2019). Perceptron-Based Prefetch Filtering. ISCA-46.
 *
 * The core DPC3 SPP+PPF algorithm resides in signature_path_ppf_engine.{hh,cc}
 * and depends only on base/types.hh. This class adapts that engine to gem5's
 * Queued prefetcher interface, classifying accesses with the same demand/upper
 * prefetch rules as Pythia, checking cache/MSHR/PFQ occupancy before emitting
 * prefetches, and forwarding allocated cache block evictions for useless
 * prefetch training.
 */

#ifndef __MEM_CACHE_PREFETCH_SIGNATURE_PATH_PPF_HH__
#define __MEM_CACHE_PREFETCH_SIGNATURE_PATH_PPF_HH__

#include <memory>
#include <vector>

#include "base/statistics.hh"
#include "base/types.hh"
#include "mem/cache/prefetch/queued.hh"
#include "mem/cache/prefetch/signature_path_ppf_engine.hh"

namespace gem5
{

struct SignaturePathPPFPrefetcherParams;

namespace prefetch
{

/**
 * Adapts spp_ppf::Engine to gem5's Queued prefetcher interface.
 *
 * In gem5 Classic caches, SignaturePathPPF requires a mostly_incl cache:
 * mostly_excl invalidates clean lines inside access() before ppHit fires,
 * which would invoke notifyEvict() before observeDemand() sees the hit.
 */
class SignaturePathPPF : public Queued
{
  public:
    using EvictionInfo = CacheDataUpdateProbeArg;

    SignaturePathPPF(const SignaturePathPPFPrefetcherParams &p);
    ~SignaturePathPPF() = default;

    /** Constructs the SPP+PPF engine once cache geometry is finalized. */
    void init() override;

    /**
     * Classifies the access and updates observation statistics, then forwards
     * every access to Queued::notify() so ignored accesses such as stores and
     * writebacks still squash queued prefetches for the same block.
     */
    void notify(const CacheAccessProbeArg &acc,
                const PrefetchInfo &pfi) override;

    void calculatePrefetch(const PrefetchInfo &pfi,
                           std::vector<AddrPriority> &addresses,
                           const CacheAccessor &cache) override;

    /**
     * Trains the perceptron filter negatively on evicted blocks that were
     * prefetched without a subsequent demand hit, ignoring temporary block
     * teardowns that are not resident in the cache tags.
     */
    void notifyEvict(const EvictionInfo &info) override;

  private:
    /** Returns true if blk_addr (with matching security) is in pfq. */
    bool inPrefetchQueue(Addr blk_addr, bool is_secure) const;

    /** Adds incremental engine counter deltas into gem5 statistics. */
    void updateStats();

    spp_ppf::EngineConfig engineConfig;
    std::unique_ptr<spp_ppf::Engine> engine;

    enum class Observing
    {
        Nothing,
        DemandLoad,
        UpperPrefetch,
        Ignored
    };

    Observing observing = Observing::Nothing;

    /** Engine counters snapshot from the previous updateStats() call. */
    spp_ppf::Engine::Counters countersSeen;

    struct PPFStats : public statistics::Group
    {
        PPFStats(SignaturePathPPF &parent);

        statistics::Scalar demandLoadsObserved;
        statistics::Scalar upperLevelPrefetchesObserved;
        statistics::Vector ignoredAccesses;
        statistics::Scalar candidates;
        statistics::Scalar acceptedHigh;
        statistics::Scalar acceptedLow;
        statistics::Scalar rejected;
        statistics::Scalar issued;
        statistics::Scalar redundantInFilter;
        statistics::Scalar redundantInCache;
        statistics::Scalar overBudget;
        statistics::Scalar blockedByQueueOrMshr;
        statistics::Scalar pageCrossings;
        statistics::Scalar historySeeds;
        statistics::Scalar trainedUseful;
        statistics::Scalar trainedUseless;
        statistics::Scalar trainedRejected;
        statistics::Histogram lookaheadDepth;
    } ppfStats;
};

} // namespace prefetch
} // namespace gem5

#endif // __MEM_CACHE_PREFETCH_SIGNATURE_PATH_PPF_HH__
