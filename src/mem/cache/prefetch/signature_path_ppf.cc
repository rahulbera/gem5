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

#include "mem/cache/prefetch/signature_path_ppf.hh"

#include <iterator>

#include "base/intmath.hh"
#include "base/logging.hh"
#include "debug/HWPrefetch.hh"
#include "mem/cache/cache_probe_arg.hh"
#include "mem/packet.hh"
#include "mem/request.hh"
#include "params/SignaturePathPPFPrefetcher.hh"

namespace gem5
{

namespace prefetch
{

namespace
{

const char *const ignoreReasonNames[] = {"instructionFetch", "notRead",
                                         "pageTableWalk", "store", "noPc"};

constexpr unsigned maxFilterIndexBits = 24;
constexpr unsigned maxFilterTagBits = 63;
constexpr unsigned maxPatternCounterBits = 24;
constexpr unsigned maxAccuracyCounterBits = 30;
constexpr unsigned minWeightBits = 2;
constexpr unsigned maxWeightBits = 8;

} // anonymous namespace

SignaturePathPPF::SignaturePathPPF(const SignaturePathPPFPrefetcherParams &p)
    : Queued(p), ppfStats(*this)
{
    static_assert(
        std::size(ignoreReasonNames) ==
            static_cast<size_t>(spp_ppf::IgnoreReason::NumIgnoreReasons),
        "every reason an access is ignored needs a name");

    fatal_if(useVirtualAddresses,
             "%s: SignaturePathPPF tracks evictions and cache/MSHR state "
             "with physical addresses, use_virtual_addresses must be False",
             name());
    fatal_if(throttleControlPct != 0,
             "%s: SignaturePathPPF performs internal perceptron filtering; "
             "throttle_control_percentage must be 0",
             name());

    fatal_if(p.queue_size < 1, "%s: queue_size must be at least 1", name());
    fatal_if(p.signature_table_entries < 1,
             "%s: signature_table_entries must be at least 1", name());
    fatal_if(p.signature_table_tag_bits < 1 || p.signature_table_tag_bits > 32,
             "%s: signature_table_tag_bits must be between 1 and 32", name());
    fatal_if(p.pattern_table_sets < 1 || p.pattern_table_ways < 1,
             "%s: pattern_table_sets and pattern_table_ways must be at "
             "least 1",
             name());
    fatal_if(p.pattern_counter_bits < 1 ||
                 p.pattern_counter_bits > maxPatternCounterBits,
             "%s: pattern_counter_bits must be between 1 and %u", name(),
             maxPatternCounterBits);
    fatal_if(p.global_history_register_entries < 1,
             "%s: global_history_register_entries must be at least 1", name());
    fatal_if(p.perceptron_threshold_low > p.perceptron_threshold_high,
             "%s: perceptron_threshold_low (%d) must not exceed "
             "perceptron_threshold_high (%d)",
             name(), p.perceptron_threshold_low, p.perceptron_threshold_high);
    fatal_if(p.training_threshold_negative > p.training_threshold_positive,
             "%s: training_threshold_negative (%d) must not exceed "
             "training_threshold_positive (%d)",
             name(), p.training_threshold_negative,
             p.training_threshold_positive);
    fatal_if(p.weight_bits < minWeightBits || p.weight_bits > maxWeightBits,
             "%s: weight_bits must be between %u and %u", name(),
             minWeightBits, maxWeightBits);
    fatal_if(p.prefetch_table_index_bits < 1 ||
                 p.prefetch_table_index_bits > maxFilterIndexBits,
             "%s: prefetch_table_index_bits must be between 1 and %u", name(),
             maxFilterIndexBits);
    fatal_if(p.prefetch_table_tag_bits < 1 ||
                 p.prefetch_table_tag_bits > maxFilterTagBits ||
                 p.prefetch_table_index_bits + p.prefetch_table_tag_bits > 64,
             "%s: prefetch_table_tag_bits must be between 1 and %u and fit "
             "with prefetch_table_index_bits within 64 bits",
             name(), maxFilterTagBits);
    fatal_if(p.reject_table_index_bits < 1 ||
                 p.reject_table_index_bits > maxFilterIndexBits,
             "%s: reject_table_index_bits must be between 1 and %u", name(),
             maxFilterIndexBits);
    fatal_if(p.reject_table_tag_bits < 1 ||
                 p.reject_table_tag_bits > maxFilterTagBits ||
                 p.reject_table_index_bits + p.reject_table_tag_bits > 64,
             "%s: reject_table_tag_bits must be between 1 and %u and fit "
             "with reject_table_index_bits within 64 bits",
             name(), maxFilterTagBits);
    fatal_if(p.recent_pages < 1, "%s: recent_pages must be at least 1",
             name());
    fatal_if(p.max_candidates < 1, "%s: max_candidates must be at least 1",
             name());
    fatal_if(p.accuracy_counter_bits < 1 ||
                 p.accuracy_counter_bits > maxAccuracyCounterBits,
             "%s: accuracy_counter_bits must be between 1 and %u", name(),
             maxAccuracyCounterBits);

    engineConfig.signatureTableEntries = p.signature_table_entries;
    engineConfig.signatureTableTagBits = p.signature_table_tag_bits;
    engineConfig.patternTableSets = p.pattern_table_sets;
    engineConfig.patternTableWays = p.pattern_table_ways;
    engineConfig.patternCounterBits = p.pattern_counter_bits;
    engineConfig.ghrEntries = p.global_history_register_entries;
    engineConfig.thresholdHigh = p.perceptron_threshold_high;
    engineConfig.thresholdLow = p.perceptron_threshold_low;
    engineConfig.trainingThresholdPositive = p.training_threshold_positive;
    engineConfig.trainingThresholdNegative = p.training_threshold_negative;
    engineConfig.weightBits = p.weight_bits;
    engineConfig.prefetchTableIndexBits = p.prefetch_table_index_bits;
    engineConfig.prefetchTableTagBits = p.prefetch_table_tag_bits;
    engineConfig.rejectTableIndexBits = p.reject_table_index_bits;
    engineConfig.rejectTableTagBits = p.reject_table_tag_bits;
    engineConfig.queueSize = queueSize;
    engineConfig.recentPages = p.recent_pages;
    engineConfig.maxCandidates = p.max_candidates;
    engineConfig.rejectTableCandidateLimit = p.reject_table_candidate_limit;
    engineConfig.accuracyCounterBits = p.accuracy_counter_bits;
}

void
SignaturePathPPF::init()
{
    Queued::init();

    // The cache may override the configured block size in setParentInfo(),
    // so validate the final page/block geometry here rather than in the ctor.
    fatal_if(!isPowerOf2(blkSize) || !isPowerOf2(pageBytes) ||
                 pageBytes / blkSize != spp_ppf::Engine::BlocksPerPage,
             "%s: SignaturePathPPF requires pages of exactly %u blocks "
             "(the block size is %u bytes and the page size %u bytes)",
             name(), spp_ppf::Engine::BlocksPerPage, blkSize, pageBytes);

    engineConfig.logBlockSize = lBlkSize;
    engineConfig.logPageSize = floorLog2(pageBytes);
    engine = std::make_unique<spp_ppf::Engine>(engineConfig);
}

void
SignaturePathPPF::notify(const CacheAccessProbeArg &acc,
                         const PrefetchInfo &pfi)
{
    const PacketPtr &pkt = acc.pkt;
    const RequestPtr &req = pkt->req;

    // Test command attributes rather than packet helpers because Ruby reports
    // hits with response packets, and classify atomic/locked/swap/SW-prefetch
    // writable reads as demand loads to match Pythia::notify().
    const bool is_load_like_writable = req->isAtomic() || req->isLockedRMW() ||
                                       req->isSwap() || req->isPrefetch();

    const spp_ppf::AccessClassification classification =
        spp_ppf::classifyAccess(
            pkt->cmd.isRead(), pkt->cmd.isWrite(), pkt->cmd.fromCache(),
            pkt->cmd.needsWritable(), req->isInstFetch(), req->isPTWalk(),
            req->taskId() == context_switch_task_id::Prefetcher,
            is_load_like_writable, req->hasPC());

    Observing kind = Observing::Ignored;
    switch (classification.kind) {
        case spp_ppf::AccessKind::DemandLoad:
            ppfStats.demandLoadsObserved++;
            kind = Observing::DemandLoad;
            break;
        case spp_ppf::AccessKind::UpperPrefetch:
            ppfStats.upperLevelPrefetchesObserved++;
            kind = Observing::UpperPrefetch;
            break;
        case spp_ppf::AccessKind::Ignored:
            ppfStats.ignoredAccesses[static_cast<unsigned>(
                classification.ignoreReason)]++;
            kind = Observing::Ignored;
            break;
    }

    // Forward every access to Queued::notify() unconditionally so ignored
    // accesses (such as stores and writebacks) still squash matching entries
    // in pfq while remaining invisible to the SPP+PPF engine.
    observing = kind;
    Queued::notify(acc, pfi);
    observing = Observing::Nothing;
}

bool
SignaturePathPPF::inPrefetchQueue(Addr blk_addr, bool is_secure) const
{
    for (const DeferredPacket &dp : pfq) {
        if (blockAddress(dp.pfInfo.getAddr()) == blk_addr &&
            dp.pfInfo.isSecure() == is_secure) {
            return true;
        }
    }
    return false;
}

void
SignaturePathPPF::calculatePrefetch(const PrefetchInfo &pfi,
                                    std::vector<AddrPriority> &addresses,
                                    const CacheAccessor &cache)
{
    if (observing == Observing::Ignored || observing == Observing::Nothing) {
        return;
    }

    const Addr blk_addr = blockAddress(pfi.getAddr());
    const Addr pc = (observing == Observing::UpperPrefetch) ? 0 : pfi.getPC();
    const bool is_secure = pfi.isSecure();

    class CacheQueueQuery final : public spp_ppf::RedundancyQuery
    {
      public:
        CacheQueueQuery(const SignaturePathPPF &owner,
                        const CacheAccessor &cache, bool is_secure)
            : owner(owner), cache(cache), isSecure(is_secure)
        {}

        bool
        isPresent(Addr cand) const override
        {
            return cache.inCache(cand, isSecure) ||
                   cache.inMissQueue(cand, isSecure) ||
                   owner.inPrefetchQueue(cand, isSecure);
        }

      private:
        const SignaturePathPPF &owner;
        const CacheAccessor &cache;
        bool isSecure;
    };

    const CacheQueueQuery query(*this, cache, is_secure);
    const spp_ppf::OperateResult res = engine->operate(
        blk_addr, pc, cache.isMissQueueFull(), pfq.size(), query);

    for (Addr pf_addr : res.prefetches) {
        DPRINTF(HWPrefetch,
                "SPP+PPF queueing prefetch %#x (trigger=%#x, pc=%#x)\n",
                pf_addr, blk_addr, pc);
        addresses.emplace_back(pf_addr, 0);
    }

    ppfStats.lookaheadDepth.sample(res.lookaheadDepth);
    updateStats();
}

void
SignaturePathPPF::notifyEvict(const EvictionInfo &info)
{
    if (!engine) {
        return;
    }

    // Guard against tempBlock tear-downs: BaseCache::invalidateBlock invokes
    // updateBlockData() before tags->invalidate(), so allocated cache blocks
    // are still present in the tags when this probe fires.
    if (!info.accessor.inCache(info.addr, info.isSecure)) {
        return;
    }

    const Addr blk_addr = blockAddress(info.addr);
    DPRINTF(HWPrefetch, "SPP+PPF eviction observed for %#x\n", blk_addr);
    engine->notifyEvict(blk_addr);
    updateStats();
}

void
SignaturePathPPF::updateStats()
{
    const spp_ppf::Engine::Counters now = engine->counters();

    ppfStats.candidates += now.candidates - countersSeen.candidates;
    ppfStats.acceptedHigh += now.acceptedHigh - countersSeen.acceptedHigh;
    ppfStats.acceptedLow += now.acceptedLow - countersSeen.acceptedLow;
    ppfStats.rejected += now.rejected - countersSeen.rejected;
    ppfStats.issued += now.issued - countersSeen.issued;
    ppfStats.redundantInFilter +=
        now.redundantInFilter - countersSeen.redundantInFilter;
    ppfStats.redundantInCache +=
        now.redundantInCache - countersSeen.redundantInCache;
    ppfStats.overBudget += now.overBudget - countersSeen.overBudget;
    ppfStats.blockedByQueueOrMshr +=
        now.blockedByQueueOrMshr - countersSeen.blockedByQueueOrMshr;
    ppfStats.pageCrossings += now.pageCrossings - countersSeen.pageCrossings;
    ppfStats.historySeeds += now.historySeeds - countersSeen.historySeeds;
    ppfStats.trainedUseful += now.trainedUseful - countersSeen.trainedUseful;
    ppfStats.trainedUseless +=
        now.trainedUseless - countersSeen.trainedUseless;
    ppfStats.trainedRejected +=
        now.trainedRejected - countersSeen.trainedRejected;

    countersSeen = now;
}

SignaturePathPPF::PPFStats::PPFStats(SignaturePathPPF &parent)
    : statistics::Group(&parent),
      ADD_STAT(demandLoadsObserved, statistics::units::Count::get(),
               "demand loads shown to the SPP+PPF engine"),
      ADD_STAT(upperLevelPrefetchesObserved, statistics::units::Count::get(),
               "prefetches of an upper level shown to the SPP+PPF engine "
               "with a PC of 0"),
      ADD_STAT(ignoredAccesses, statistics::units::Count::get(),
               "accesses passed by the base prefetcher but hidden from the "
               "SPP+PPF engine, by reason"),
      ADD_STAT(candidates, statistics::units::Count::get(),
               "prefetch candidates evaluated by the perceptron filter"),
      ADD_STAT(acceptedHigh, statistics::units::Count::get(),
               "candidates reaching the high perceptron threshold"),
      ADD_STAT(acceptedLow, statistics::units::Count::get(),
               "candidates between the low and high perceptron thresholds"),
      ADD_STAT(rejected, statistics::units::Count::get(),
               "candidates below the low perceptron threshold"),
      ADD_STAT(issued, statistics::units::Count::get(),
               "prefetches emitted by the SPP+PPF engine"),
      ADD_STAT(redundantInFilter, statistics::units::Count::get(),
               "high-threshold candidates already tracked in the prefetch "
               "table"),
      ADD_STAT(redundantInCache, statistics::units::Count::get(),
               "high-threshold candidates already present in cache, MSHR, "
               "PFQ, or current batch"),
      ADD_STAT(overBudget, statistics::units::Count::get(),
               "high-threshold candidates skipped due to per-page prefetch "
               "budget"),
      ADD_STAT(blockedByQueueOrMshr, statistics::units::Count::get(),
               "high-threshold candidates blocked by full MSHR or prefetch "
               "queue"),
      ADD_STAT(pageCrossings, statistics::units::Count::get(),
               "lookahead candidates crossing a page boundary and recorded "
               "in the GHR"),
      ADD_STAT(historySeeds, statistics::units::Count::get(),
               "signature table misses seeded from the global history "
               "register"),
      ADD_STAT(trainedUseful, statistics::units::Count::get(),
               "useful prefetch training events"),
      ADD_STAT(trainedUseless, statistics::units::Count::get(),
               "negative perceptron trainings on evicted unused prefetches"),
      ADD_STAT(trainedRejected, statistics::units::Count::get(),
               "positive perceptron trainings on demanded rejected "
               "candidates"),
      ADD_STAT(lookaheadDepth, statistics::units::Count::get(),
               "distribution of SPP lookahead depth per observed access")
{
    constexpr size_t num_reasons =
        static_cast<size_t>(spp_ppf::IgnoreReason::NumIgnoreReasons);
    ignoredAccesses.init(num_reasons);
    for (unsigned reason = 0; reason < num_reasons; reason++) {
        ignoredAccesses.subname(reason, ignoreReasonNames[reason]);
    }

    lookaheadDepth.init(16);
}

} // namespace prefetch
} // namespace gem5
