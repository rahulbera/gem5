/*
 * Copyright (c) 2026 Rahul Bera
 * All rights reserved.
 *
 * Ported from the SPP+PPF module of CMU-SAFARI/Pythia (prefetcher/ppf_dev*);
 * PPF: Bhatia et al., ISCA 2019.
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
 * Pure C++ implementation of the DPC3 Signature Path Prefetcher with
 * Perceptron-Based Prefetch Filtering (SPP+PPF).
 *
 * This header avoids gem5 SimObject, packet, request, probe, and statistics
 * headers so that the engine can be unit-tested standalone without linking
 * the full gem5 library.
 */

#ifndef __MEM_CACHE_PREFETCH_SIGNATURE_PATH_PPF_ENGINE_HH__
#define __MEM_CACHE_PREFETCH_SIGNATURE_PATH_PPF_ENGINE_HH__

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "base/types.hh"

namespace gem5
{

namespace prefetch
{

namespace spp_ppf
{

/** Why an access is ignored by the prefetcher. */
enum class IgnoreReason : unsigned
{
    InstructionFetch = 0,
    NotRead = 1,
    PageTableWalk = 2,
    Store = 3,
    NoPc = 4,
    NumIgnoreReasons = 5
};

/** High-level classification of a cache access. */
enum class AccessKind : uint8_t
{
    DemandLoad,
    UpperPrefetch,
    Ignored
};

/** Result of classifying a cache access. */
struct AccessClassification
{
    AccessKind kind = AccessKind::Ignored;
    IgnoreReason ignoreReason = IgnoreReason::NotRead;
};

/**
 * Classifies a cache access using the same rules as Pythia:
 * data reads from an upper-level prefetcher are classified as UpperPrefetch;
 * instruction fetches, page-table walks, non-reads, stores, and accesses
 * without a PC are ignored; remaining reads are demand loads.
 */
AccessClassification classifyAccess(bool is_read, bool is_write,
                                    bool from_cache, bool needs_writable,
                                    bool is_inst_fetch, bool is_pt_walk,
                                    bool is_pref_task,
                                    bool is_load_like_writable, bool has_pc);

/**
 * Configuration parameters for the SPP+PPF engine.
 * Defaults match the DPC3 SPP+PPF reference configuration.
 */
struct EngineConfig
{
    unsigned logBlockSize = 6;
    unsigned logPageSize = 12;
    unsigned signatureTableEntries = 256;
    unsigned signatureTableTagBits = 16;
    unsigned patternTableSets = 2048;
    unsigned patternTableWays = 4;
    unsigned patternCounterBits = 4;
    unsigned ghrEntries = 8;
    int32_t thresholdHigh = -5;
    int32_t thresholdLow = -15;
    int32_t trainingThresholdPositive = 90;
    int32_t trainingThresholdNegative = -80;
    unsigned weightBits = 5;
    unsigned prefetchTableIndexBits = 10;
    unsigned prefetchTableTagBits = 6;
    unsigned rejectTableIndexBits = 10;
    unsigned rejectTableTagBits = 8;
    unsigned queueSize = 32;
    unsigned recentPages = 6;
    unsigned maxCandidates = 100;
    unsigned rejectTableCandidateLimit = 32;
    unsigned accuracyCounterBits = 10;
};

/** Perceptron input features captured for a prefetch candidate. */
struct Features
{
    Addr triggerAddr = 0;
    Addr pc = 0;
    std::array<Addr, 3> pcHistory{};
    int32_t delta = 0;
    uint32_t signature = 0;
    uint32_t confidence = 0;
    uint32_t depth = 0;
};

/** Entry in the prefetch filter or reject filter table. */
struct FilterEntry
{
    bool valid = false;
    bool useful = false;
    uint64_t tag = 0;
    Features features{};
    int32_t sum = 0;
};

/** Entry in the fully associative LRU signature table. */
struct SignatureEntry
{
    bool valid = false;
    uint32_t tag = 0;
    uint32_t lastOffset = 0;
    uint32_t sig = 0;
    uint32_t lru = 0;
};

/** Set in the tagless hashed pattern table. */
struct PatternSet
{
    uint32_t cSig = 0;
    std::vector<int32_t> delta;
    std::vector<uint32_t> cDelta;
};

/** Entry in the global history register (GHR) for page crossings. */
struct HistoryEntry
{
    bool valid = false;
    uint32_t sig = 0;
    uint32_t confidence = 0;
    uint32_t offset = 0;
    int32_t delta = 0;
};

/** Callback interface to query cache/MSHR/PFQ residency of a candidate. */
struct RedundancyQuery
{
    virtual ~RedundancyQuery() = default;
    virtual bool
    isPresent(Addr blk_addr) const
    {
        (void)blk_addr;
        return false;
    }
};

/** Output of one Engine::operate() invocation. */
struct OperateResult
{
    std::vector<Addr> prefetches;
    uint32_t lookaheadDepth = 0;
};

/** Core DPC3 SPP+PPF algorithm engine. */
class Engine
{
  public:
    static constexpr unsigned NumFeatures = 9;
    static constexpr unsigned BlocksPerPage = 64;
    static constexpr unsigned SigShift = 3;
    static constexpr unsigned SigBits = 12;
    static constexpr uint32_t SigMask = (1U << SigBits) - 1;
    static constexpr unsigned SigDeltaBits = 7;
    static constexpr std::array<unsigned, NumFeatures> WeightTableEntries = {
        2048, 4096, 4096, 4096, 1024, 4096, 1024, 2048, 128};

    /** Monotonic event counters exposed for statistics and testing. */
    struct Counters
    {
        uint64_t candidates = 0;
        uint64_t acceptedHigh = 0;
        uint64_t acceptedLow = 0;
        uint64_t rejected = 0;
        uint64_t issued = 0;
        uint64_t redundantInFilter = 0;
        uint64_t redundantInCache = 0;
        uint64_t overBudget = 0;
        uint64_t blockedByQueueOrMshr = 0;
        uint64_t pageCrossings = 0;
        uint64_t historySeeds = 0;
        uint64_t trainedUseful = 0;
        uint64_t trainedUseless = 0;
        uint64_t trainedRejected = 0;
    };

    explicit Engine(const EngineConfig &cfg);

    /**
     * Observes a cache access, updates signature/pattern/filter state,
     * performs lookahead prefetch generation with perceptron filtering,
     * and returns the block addresses to issue.
     */
    OperateResult operate(Addr trigger_block_addr, Addr pc, bool mshr_full,
                          size_t pfq_occupancy,
                          const RedundancyQuery &redundancy);

    /** Convenience overload with no queue/MSHR/cache occupancy gating. */
    OperateResult operate(Addr trigger_block_addr, Addr pc);

    /** Observes a cache block eviction to train on useless prefetches. */
    void notifyEvict(Addr evicted_block_addr);

    /** DPC3 Jenkins + Knuth multiplicative hash function. */
    static uint64_t hash(uint64_t key);

    /** Encodes a signed block delta into 7-bit sign-magnitude form. */
    static uint64_t encodeDelta(int32_t delta);

    /** Updates a 12-bit path signature with a signed block delta. */
    static uint32_t updateSignature(uint32_t sig, int32_t delta);

    /** Computes the hashed table index and remainder tag for a block. */
    void tableSlot(Addr addr, unsigned index_bits, unsigned tag_bits,
                   size_t &index, uint64_t &tag) const;

    /** Computes the 9 perceptron feature table indices. */
    std::array<size_t, NumFeatures> featureIndices(const Features &f) const;

    /** Evaluates the hashed perceptron sum for a feature vector. */
    int32_t predict(const Features &f) const;

    /** Returns true if the block is tracked in the prefetch filter table. */
    bool inPrefetchTable(Addr addr) const;

    /** White-box state accessors for statistics and unit tests. @{ */
    const Counters &
    counters() const
    {
        return stats;
    }
    const std::vector<SignatureEntry> &
    signatureTable() const
    {
        return sigTable;
    }
    const std::vector<PatternSet> &
    patternTable() const
    {
        return patTable;
    }
    const std::vector<FilterEntry> &
    prefetchTable() const
    {
        return prefTable;
    }
    const std::vector<FilterEntry> &
    rejectTable() const
    {
        return rejTable;
    }
    const std::vector<HistoryEntry> &
    historyRegister() const
    {
        return ghr;
    }
    const std::array<Addr, 3> &
    pcHistoryState() const
    {
        return pcHistory;
    }
    uint64_t
    accuracyIssued() const
    {
        return pfIssued;
    }
    uint64_t
    accuracyUseful() const
    {
        return pfUseful;
    }
    size_t
    recentPagesFilledCount() const
    {
        return recentPagesFilled;
    }
    int8_t weight(unsigned feature, size_t index) const;
    void setWeightForTest(unsigned feature, size_t index, int8_t val);
    /** @} */

  private:
    size_t updatePageBudget(Addr page);
    void readAndUpdateSig(Addr page, uint32_t page_offset, uint32_t &last_sig,
                          uint32_t &curr_sig, int32_t &delta);
    void updatePattern(uint32_t last_sig, int32_t curr_delta);
    void observeDemand(Addr addr);
    void recordPrefetch(Addr addr, const Features &features, int32_t sum);
    void recordReject(Addr addr, const Features &features, int32_t sum);
    void train(const FilterEntry &entry, bool correct);
    void updateGhrEntry(uint32_t pf_sig, uint32_t pf_confidence,
                        uint32_t pf_offset, int32_t pf_delta);
    size_t checkGhrEntry(uint32_t page_offset) const;

    const EngineConfig cfg;
    uint32_t sigTagMask = 0;
    uint32_t cSigMax = 0;
    uint64_t accuracyCounterMax = 0;
    int8_t weightMin = 0;
    int8_t weightMax = 0;

    std::vector<SignatureEntry> sigTable;
    std::vector<PatternSet> patTable;
    std::vector<FilterEntry> prefTable;
    std::vector<FilterEntry> rejTable;
    std::vector<HistoryEntry> ghr;
    std::array<std::vector<int8_t>, NumFeatures> weights;

    std::array<Addr, 3> pcHistory{};
    std::vector<Addr> recentPagesBuf;
    size_t recentPagesFilled = 0;
    uint64_t pfIssued = 0;
    uint64_t pfUseful = 0;

    Counters stats;
};

} // namespace spp_ppf
} // namespace prefetch
} // namespace gem5

#endif // __MEM_CACHE_PREFETCH_SIGNATURE_PATH_PPF_ENGINE_HH__
