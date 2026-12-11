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

#include "mem/cache/prefetch/signature_path_ppf_engine.hh"

#include <algorithm>
#include <cassert>
#include <limits>

namespace gem5
{

namespace prefetch
{

namespace spp_ppf
{

namespace
{

uint64_t
bitMask(unsigned bits)
{
    if (bits == 0) {
        return 0ULL;
    }
    if (bits >= 64) {
        return ~uint64_t{0};
    }
    return (uint64_t{1} << bits) - 1;
}

} // anonymous namespace

AccessClassification
classifyAccess(bool is_read, bool is_write, bool from_cache,
               bool needs_writable, bool is_inst_fetch, bool is_pt_walk,
               bool is_pref_task, bool is_load_like_writable, bool has_pc)
{
    if (is_read && !is_inst_fetch && is_pref_task) {
        return {AccessKind::UpperPrefetch, IgnoreReason::NotRead};
    }
    if (is_inst_fetch) {
        return {AccessKind::Ignored, IgnoreReason::InstructionFetch};
    }
    if (is_pt_walk) {
        return {AccessKind::Ignored, IgnoreReason::PageTableWalk};
    }
    if (!is_read) {
        const IgnoreReason reason = (is_write && !from_cache)
                                        ? IgnoreReason::Store
                                        : IgnoreReason::NotRead;
        return {AccessKind::Ignored, reason};
    }
    if (needs_writable && !is_load_like_writable) {
        return {AccessKind::Ignored, IgnoreReason::Store};
    }
    if (!has_pc) {
        return {AccessKind::Ignored, IgnoreReason::NoPc};
    }
    return {AccessKind::DemandLoad, IgnoreReason::NotRead};
}

Engine::Engine(const EngineConfig &cfg) : cfg(cfg)
{
    assert(cfg.logPageSize < 64 && cfg.logPageSize > cfg.logBlockSize);
    assert((cfg.logPageSize - cfg.logBlockSize) < 64);
    assert((uint64_t{1} << (cfg.logPageSize - cfg.logBlockSize)) ==
           BlocksPerPage);
    assert(cfg.signatureTableEntries >= 1);
    assert(cfg.signatureTableTagBits >= 1 && cfg.signatureTableTagBits <= 32);
    assert(cfg.patternTableSets >= 1);
    assert(cfg.patternTableWays >= 1);
    assert(cfg.patternCounterBits >= 1 && cfg.patternCounterBits <= 30);
    assert(cfg.ghrEntries >= 1);
    assert(cfg.thresholdLow <= cfg.thresholdHigh);
    assert(cfg.trainingThresholdNegative <= cfg.trainingThresholdPositive);
    assert(cfg.weightBits >= 2 && cfg.weightBits <= 8);
    assert(cfg.prefetchTableIndexBits >= 1 &&
           cfg.prefetchTableIndexBits <= 30);
    assert(cfg.prefetchTableTagBits >= 1 &&
           cfg.prefetchTableTagBits <= 64 - cfg.prefetchTableIndexBits);
    assert(cfg.rejectTableIndexBits >= 1 && cfg.rejectTableIndexBits <= 30);
    assert(cfg.rejectTableTagBits >= 1 &&
           cfg.rejectTableTagBits <= 64 - cfg.rejectTableIndexBits);
    assert(cfg.queueSize >= 1);
    assert(cfg.recentPages >= 1);
    assert(cfg.maxCandidates >= 1);
    assert(cfg.accuracyCounterBits >= 1 && cfg.accuracyCounterBits <= 56);

    sigTagMask = static_cast<uint32_t>(bitMask(cfg.signatureTableTagBits));
    cSigMax = static_cast<uint32_t>(bitMask(cfg.patternCounterBits));
    accuracyCounterMax = bitMask(cfg.accuracyCounterBits);
    weightMax = static_cast<int8_t>((1 << (cfg.weightBits - 1)) - 1);
    weightMin = static_cast<int8_t>(-(1 << (cfg.weightBits - 1)));

    sigTable.resize(cfg.signatureTableEntries);
    for (size_t i = 0; i < sigTable.size(); i++) {
        sigTable[i].lru = static_cast<uint32_t>(i);
    }

    patTable.resize(cfg.patternTableSets);
    for (PatternSet &ps : patTable) {
        ps.cSig = 0;
        ps.delta.assign(cfg.patternTableWays, 0);
        ps.cDelta.assign(cfg.patternTableWays, 0);
    }

    prefTable.resize(size_t{1} << cfg.prefetchTableIndexBits);
    rejTable.resize(size_t{1} << cfg.rejectTableIndexBits);
    ghr.resize(cfg.ghrEntries);

    for (unsigned f = 0; f < NumFeatures; f++) {
        weights[f].assign(WeightTableEntries[f], 0);
    }

    recentPagesBuf.assign(cfg.recentPages, 0);
}

uint64_t
Engine::hash(uint64_t key)
{
    // Robert Jenkins' 32-bit mix function applied to a 64-bit key
    key += (key << 12);
    key ^= (key >> 22);
    key += (key << 4);
    key ^= (key >> 9);
    key += (key << 10);
    key ^= (key >> 2);
    key += (key << 7);
    key ^= (key >> 12);

    // Knuth's multiplicative method
    key = (key >> 3) * 2654435761ULL;

    return key;
}

uint64_t
Engine::encodeDelta(int32_t delta)
{
    if (delta < 0) {
        return static_cast<uint64_t>(-static_cast<int64_t>(delta) +
                                     (int64_t{1} << (SigDeltaBits - 1)));
    }
    return static_cast<uint64_t>(delta);
}

uint32_t
Engine::updateSignature(uint32_t sig, int32_t delta)
{
    const uint64_t sig_delta = encodeDelta(delta);
    return static_cast<uint32_t>(
        ((static_cast<uint64_t>(sig) << SigShift) ^ sig_delta) & SigMask);
}

void
Engine::tableSlot(Addr addr, unsigned index_bits, unsigned tag_bits,
                  size_t &index, uint64_t &tag) const
{
    assert(tag_bits < 64);
    const uint64_t h = hash(addr >> cfg.logBlockSize);
    index = static_cast<size_t>((h >> tag_bits) & bitMask(index_bits));
    tag = h & bitMask(tag_bits);
}

std::array<size_t, Engine::NumFeatures>
Engine::featureIndices(const Features &f) const
{
    const uint64_t cache_line = f.triggerAddr >> cfg.logBlockSize;
    const uint64_t page_addr = f.triggerAddr >> cfg.logPageSize;
    const uint64_t sig_delta = encodeDelta(f.delta);

    const std::array<uint64_t, NumFeatures> pre_hash = {
        f.triggerAddr,
        cache_line,
        page_addr,
        static_cast<uint64_t>(f.confidence) ^ page_addr,
        static_cast<uint64_t>(f.signature) ^ sig_delta,
        f.pcHistory[0] ^ (f.pcHistory[1] >> 1) ^ (f.pcHistory[2] >> 2),
        f.pc ^ static_cast<uint64_t>(f.depth),
        f.pc ^ sig_delta,
        static_cast<uint64_t>(f.confidence),
    };

    std::array<size_t, NumFeatures> indices{};
    for (unsigned i = 0; i < NumFeatures; i++) {
        indices[i] = static_cast<size_t>(pre_hash[i] % WeightTableEntries[i]);
    }
    return indices;
}

int32_t
Engine::predict(const Features &f) const
{
    const auto indices = featureIndices(f);
    int32_t sum = 0;
    for (unsigned i = 0; i < NumFeatures; i++) {
        sum += static_cast<int32_t>(weights[i][indices[i]]);
    }
    return sum;
}

bool
Engine::inPrefetchTable(Addr addr) const
{
    size_t index = 0;
    uint64_t tag = 0;
    tableSlot(addr, cfg.prefetchTableIndexBits, cfg.prefetchTableTagBits,
              index, tag);
    const FilterEntry &e = prefTable[index];
    // DPC3 PREFETCH_FILTER treats an entry as present when valid or useful.
    return (e.valid || e.useful) && (e.tag == tag);
}

int8_t
Engine::weight(unsigned feature, size_t index) const
{
    assert(feature < NumFeatures);
    assert(index < weights[feature].size());
    return weights[feature][index];
}

void
Engine::setWeightForTest(unsigned feature, size_t index, int8_t val)
{
    assert(feature < NumFeatures);
    assert(index < weights[feature].size());
    weights[feature][index] = val;
}

size_t
Engine::updatePageBudget(Addr page)
{
    for (size_t i = recentPagesBuf.size() - 1; i > 0; i--) {
        recentPagesBuf[i] = recentPagesBuf[i - 1];
    }
    recentPagesBuf[0] = page;
    if (recentPagesFilled < recentPagesBuf.size()) {
        recentPagesFilled++;
    }

    size_t distinct_pages = 0;
    for (size_t i = 0; i < recentPagesFilled; i++) {
        bool duplicate = false;
        for (size_t j = 0; j < i; j++) {
            if (recentPagesBuf[i] == recentPagesBuf[j]) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            distinct_pages++;
        }
    }

    // Ceiling division guarantees a per-page budget of at least 1.
    return (static_cast<size_t>(cfg.queueSize) + distinct_pages - 1) /
           distinct_pages;
}

void
Engine::readAndUpdateSig(Addr page, uint32_t page_offset, uint32_t &last_sig,
                         uint32_t &curr_sig, int32_t &delta)
{
    const uint32_t partial_page = static_cast<uint32_t>(page & sigTagMask);
    bool st_hit = false;
    size_t match = sigTable.size();

    last_sig = 0;
    curr_sig = 0;
    delta = 0;

    // Case 1: Hit
    for (size_t i = 0; i < sigTable.size(); i++) {
        if (sigTable[i].valid && sigTable[i].tag == partial_page) {
            last_sig = sigTable[i].sig;
            delta = static_cast<int32_t>(page_offset) -
                    static_cast<int32_t>(sigTable[i].lastOffset);

            if (delta != 0) {
                sigTable[i].sig = updateSignature(last_sig, delta);
                curr_sig = sigTable[i].sig;
                sigTable[i].lastOffset = page_offset;
            } else {
                last_sig = 0;
                curr_sig = 0;
            }

            st_hit = true;
            match = i;
            break;
        }
    }

    // Case 2: Fill an invalid entry
    if (match == sigTable.size()) {
        for (size_t i = 0; i < sigTable.size(); i++) {
            if (!sigTable[i].valid) {
                sigTable[i].valid = true;
                sigTable[i].tag = partial_page;
                sigTable[i].sig = 0;
                curr_sig = 0;
                sigTable[i].lastOffset = page_offset;
                match = i;
                break;
            }
        }
    }

    // Case 3: Replace the LRU victim
    if (match == sigTable.size()) {
        const uint32_t lru_max = static_cast<uint32_t>(sigTable.size() - 1);
        for (size_t i = 0; i < sigTable.size(); i++) {
            if (sigTable[i].lru == lru_max) {
                sigTable[i].tag = partial_page;
                sigTable[i].sig = 0;
                curr_sig = 0;
                sigTable[i].lastOffset = page_offset;
                match = i;
                break;
            }
        }
        assert(match < sigTable.size());
    }

    // Check GHR on signature-table miss to bootstrap cross-page learning
    if (!st_hit) {
        const size_t ghr_idx = checkGhrEntry(page_offset);
        if (ghr_idx < ghr.size()) {
            sigTable[match].sig =
                updateSignature(ghr[ghr_idx].sig, ghr[ghr_idx].delta);
            curr_sig = sigTable[match].sig;
            stats.historySeeds++;
        }
    }

    // Unconditional LRU promotion to MRU position (0)
    const uint32_t match_lru = sigTable[match].lru;
    for (size_t i = 0; i < sigTable.size(); i++) {
        if (sigTable[i].lru < match_lru) {
            sigTable[i].lru++;
        }
    }
    sigTable[match].lru = 0;
}

void
Engine::updatePattern(uint32_t last_sig, int32_t curr_delta)
{
    const size_t set = static_cast<size_t>(hash(last_sig) % patTable.size());
    PatternSet &ps = patTable[set];

    // Case 1: Hit
    for (size_t w = 0; w < cfg.patternTableWays; w++) {
        if (ps.delta[w] == curr_delta) {
            ps.cDelta[w]++;
            ps.cSig++;
            if (ps.cSig > cSigMax) {
                for (size_t k = 0; k < cfg.patternTableWays; k++) {
                    ps.cDelta[k] >>= 1;
                }
                ps.cSig >>= 1;
            }
            return;
        }
    }

    // Case 2: Miss (replace way with minimum cDelta, lowest index breaks ties)
    size_t victim = 0;
    uint32_t min_counter = ps.cDelta[0];
    for (size_t w = 1; w < cfg.patternTableWays; w++) {
        if (ps.cDelta[w] < min_counter) {
            min_counter = ps.cDelta[w];
            victim = w;
        }
    }

    ps.delta[victim] = curr_delta;
    ps.cDelta[victim] = 0;
    ps.cSig++;
    if (ps.cSig > cSigMax) {
        for (size_t k = 0; k < cfg.patternTableWays; k++) {
            ps.cDelta[k] >>= 1;
        }
        ps.cSig >>= 1;
    }
}

void
Engine::observeDemand(Addr addr)
{
    size_t idx = 0;
    uint64_t tag = 0;
    tableSlot(addr, cfg.prefetchTableIndexBits, cfg.prefetchTableTagBits, idx,
              tag);
    FilterEntry &e = prefTable[idx];

    // DPC3 PREFETCH_FILTER marks useful on tag match even if !valid; only
    // valid entries increment pfUseful and trigger positive training.
    if (e.tag == tag && !e.useful) {
        e.useful = true;
        if (e.valid) {
            pfUseful++;
            train(e, true);
            stats.trainedUseful++;
        }
    }

    if (!(e.valid && e.tag == tag)) {
        size_t ridx = 0;
        uint64_t rtag = 0;
        tableSlot(addr, cfg.rejectTableIndexBits, cfg.rejectTableTagBits, ridx,
                  rtag);
        FilterEntry &r = rejTable[ridx];
        if (r.valid && r.tag == rtag) {
            train(r, false);
            stats.trainedRejected++;
            r.valid = false;
            r.tag = 0;
        }
    }
}

void
Engine::recordPrefetch(Addr addr, const Features &features, int32_t sum)
{
    size_t index = 0;
    uint64_t tag = 0;
    tableSlot(addr, cfg.prefetchTableIndexBits, cfg.prefetchTableTagBits,
              index, tag);
    FilterEntry &e = prefTable[index];
    e.valid = true;
    e.useful = false;
    e.tag = tag;
    e.features = features;
    e.sum = sum;
}

void
Engine::recordReject(Addr addr, const Features &features, int32_t sum)
{
    if (inPrefetchTable(addr)) {
        return;
    }

    size_t index = 0;
    uint64_t tag = 0;
    tableSlot(addr, cfg.rejectTableIndexBits, cfg.rejectTableTagBits, index,
              tag);
    FilterEntry &r = rejTable[index];
    r.valid = true;
    r.useful = false;
    r.tag = tag;
    r.features = features;
    r.sum = sum;
}

void
Engine::train(const FilterEntry &entry, bool correct)
{
    const bool issued = (entry.sum >= cfg.thresholdHigh);
    int32_t step = 0;

    if (!correct) {
        step = issued ? -1 : 1;
    } else if (entry.sum > cfg.trainingThresholdNegative &&
               entry.sum < cfg.trainingThresholdPositive) {
        step = issued ? 1 : -1;
    } else {
        return;
    }

    const auto indices = featureIndices(entry.features);
    for (unsigned i = 0; i < NumFeatures; i++) {
        int32_t updated = static_cast<int32_t>(weights[i][indices[i]]) + step;
        if (updated > static_cast<int32_t>(weightMax)) {
            updated = static_cast<int32_t>(weightMax);
        } else if (updated < static_cast<int32_t>(weightMin)) {
            updated = static_cast<int32_t>(weightMin);
        }
        weights[i][indices[i]] = static_cast<int8_t>(updated);
    }
}

void
Engine::updateGhrEntry(uint32_t pf_sig, uint32_t pf_confidence,
                       uint32_t pf_offset, int32_t pf_delta)
{
    size_t invalid_way = ghr.size();
    size_t victim_way = 0;
    uint32_t min_conf = std::numeric_limits<uint32_t>::max();

    for (size_t i = 0; i < ghr.size(); i++) {
        if (ghr[i].valid && ghr[i].offset == pf_offset) {
            ghr[i].sig = pf_sig;
            ghr[i].confidence = pf_confidence;
            ghr[i].delta = pf_delta;
            return;
        }
        if (!ghr[i].valid) {
            if (invalid_way == ghr.size()) {
                invalid_way = i;
            }
        } else if (ghr[i].confidence < min_conf) {
            min_conf = ghr[i].confidence;
            victim_way = i;
        }
    }

    const size_t target =
        (invalid_way < ghr.size()) ? invalid_way : victim_way;
    ghr[target].valid = true;
    ghr[target].sig = pf_sig;
    ghr[target].confidence = pf_confidence;
    ghr[target].offset = pf_offset;
    ghr[target].delta = pf_delta;
}

size_t
Engine::checkGhrEntry(uint32_t page_offset) const
{
    uint32_t max_conf = 0;
    size_t best_idx = ghr.size();

    for (size_t i = 0; i < ghr.size(); i++) {
        if (ghr[i].valid && ghr[i].offset == page_offset &&
            ghr[i].confidence > max_conf) {
            max_conf = ghr[i].confidence;
            best_idx = i;
        }
    }
    return best_idx;
}

void
Engine::notifyEvict(Addr evicted_block_addr)
{
    const Addr blk_size = Addr{1} << cfg.logBlockSize;
    const Addr addr = evicted_block_addr & ~(blk_size - 1);

    // DPC3 invalidates both filter tables by index on eviction without a tag
    // check.
    size_t idx = 0;
    uint64_t tag = 0;
    tableSlot(addr, cfg.prefetchTableIndexBits, cfg.prefetchTableTagBits, idx,
              tag);
    FilterEntry &e = prefTable[idx];
    if (e.valid && !e.useful) {
        if (pfUseful > 0) {
            pfUseful--;
        }
        train(e, false);
        stats.trainedUseless++;
    }
    e.valid = false;
    e.useful = false;
    e.tag = 0;

    size_t ridx = 0;
    uint64_t rtag = 0;
    tableSlot(addr, cfg.rejectTableIndexBits, cfg.rejectTableTagBits, ridx,
              rtag);
    FilterEntry &r = rejTable[ridx];
    r.valid = false;
    r.tag = 0;
}

OperateResult
Engine::operate(Addr trigger_block_addr, Addr pc)
{
    static const RedundancyQuery default_query;
    return operate(trigger_block_addr, pc, false, 0, default_query);
}

OperateResult
Engine::operate(Addr trigger_block_addr, Addr pc, bool mshr_full,
                size_t pfq_occupancy, const RedundancyQuery &redundancy)
{
    struct StepCandidate
    {
        int64_t targetBlock = 0;
        int32_t stepDelta = 0;
        Features features{};
        int32_t sum = 0;
    };

    const Addr blk_size = Addr{1} << cfg.logBlockSize;
    const Addr addr = trigger_block_addr & ~(blk_size - 1);
    const Addr page_addr = addr & ~((Addr{1} << cfg.logPageSize) - 1);
    const Addr page = addr >> cfg.logPageSize;
    const uint32_t page_offset = static_cast<uint32_t>(
        (addr >> cfg.logBlockSize) & (BlocksPerPage - 1));

    const uint64_t global_accuracy =
        pfIssued ? std::min<uint64_t>(100ULL, (100ULL * pfUseful) / pfIssued)
                 : 0;
    const size_t budget = updatePageBudget(page);

    uint32_t last_sig = 0;
    uint32_t curr_sig = 0;
    int32_t delta = 0;
    readAndUpdateSig(page, page_offset, last_sig, curr_sig, delta);

    observeDemand(addr);

    if (last_sig != 0) {
        updatePattern(last_sig, delta);
    }

    const std::array<Addr, 3> prev_pcs = pcHistory;
    pcHistory = {pc, prev_pcs[0], prev_pcs[1]};

    OperateResult result;
    uint32_t depth = 0;
    uint32_t lookahead_conf = 100;
    int32_t prev_delta = 0;
    size_t num_candidates = 0;
    size_t num_issued = 0;
    int64_t page_pos = static_cast<int64_t>(page_offset);

    std::vector<StepCandidate> step_accepted;
    step_accepted.reserve(cfg.patternTableWays);

    while (true) {
        const size_t set =
            static_cast<size_t>(hash(curr_sig) % patTable.size());
        const PatternSet &ps = patTable[set];
        if (ps.cSig == 0) {
            break;
        }

        step_accepted.clear();
        uint32_t max_conf = 0;
        size_t lookahead_way = cfg.patternTableWays;
        bool found_candidate = false;

        for (size_t way = 0; way < cfg.patternTableWays; way++) {
            if (num_candidates >= cfg.maxCandidates) {
                break;
            }
            const uint32_t c_delta = ps.cDelta[way];
            const uint32_t local_conf =
                static_cast<uint32_t>((100ULL * c_delta) / ps.cSig);
            const uint32_t pf_conf =
                (depth == 0) ? local_conf
                             : static_cast<uint32_t>(
                                   (((global_accuracy * c_delta) / ps.cSig) *
                                    lookahead_conf) /
                                   100ULL);
            if (pf_conf == 0) {
                continue;
            }

            stats.candidates++;

            const int32_t way_delta = ps.delta[way];
            const Features f{
                addr,     pc,      prev_pcs, prev_delta + way_delta,
                curr_sig, pf_conf, depth};
            const int32_t sum = predict(f);

            const bool fill_l2 = (sum >= cfg.thresholdHigh);
            const bool do_pf = (sum >= cfg.thresholdLow);
            if (fill_l2) {
                stats.acceptedHigh++;
            } else if (do_pf) {
                stats.acceptedLow++;
            } else {
                stats.rejected++;
            }

            if (fill_l2 &&
                (mshr_full ||
                 pfq_occupancy + result.prefetches.size() >= cfg.queueSize)) {
                stats.blockedByQueueOrMshr++;
                continue;
            }

            const int64_t target_offset =
                page_pos + static_cast<int64_t>(way_delta);
            const bool in_page =
                (target_offset >= 0 &&
                 target_offset < static_cast<int64_t>(BlocksPerPage));

            if (do_pf) {
                step_accepted.push_back({target_offset, way_delta, f, sum});
                if (pf_conf > max_conf) {
                    max_conf = pf_conf;
                    lookahead_way = way;
                }
                num_candidates++;
                found_candidate = true;
            }

            if (num_candidates < cfg.rejectTableCandidateLimit &&
                sum < cfg.thresholdHigh && in_page) {
                const Addr pf_addr =
                    page_addr +
                    (static_cast<Addr>(target_offset) << cfg.logBlockSize);
                recordReject(pf_addr, f, sum);
            }
        }

        lookahead_conf = max_conf;
        if (found_candidate) {
            depth++;
        }

        for (const StepCandidate &cand : step_accepted) {
            const bool in_page =
                (cand.targetBlock >= 0 &&
                 cand.targetBlock < static_cast<int64_t>(BlocksPerPage));
            if (!in_page) {
                stats.pageCrossings++;
                updateGhrEntry(curr_sig, cand.features.confidence,
                               static_cast<uint32_t>(cand.targetBlock) &
                                   (BlocksPerPage - 1),
                               cand.stepDelta);
                continue;
            }
            if (cand.sum < cfg.thresholdHigh) {
                // Candidates in [thresholdLow, thresholdHigh) still advance
                // lookahead and seed the GHR above; a future downstream L3
                // prefetch-queue injection hook routes them here instead of
                // returning early (leaving them in rejTable, not prefTable).
                continue;
            }
            if (num_issued >= budget) {
                stats.overBudget++;
                continue;
            }
            if (pfq_occupancy + result.prefetches.size() >= cfg.queueSize) {
                stats.blockedByQueueOrMshr++;
                continue;
            }

            const Addr pf_addr =
                page_addr +
                (static_cast<Addr>(cand.targetBlock) << cfg.logBlockSize);
            if (inPrefetchTable(pf_addr)) {
                stats.redundantInFilter++;
                continue;
            }

            const bool dup_in_batch =
                std::find(result.prefetches.begin(), result.prefetches.end(),
                          pf_addr) != result.prefetches.end();
            if (redundancy.isPresent(pf_addr) || dup_in_batch) {
                stats.redundantInCache++;
                continue;
            }

            recordPrefetch(pf_addr, cand.features, cand.sum);
            result.prefetches.push_back(pf_addr);
            num_issued++;
            stats.issued++;
            pfIssued++;
            if (pfIssued > accuracyCounterMax) {
                pfIssued >>= 1;
                pfUseful >>= 1;
            }
        }

        if (!found_candidate || num_candidates >= cfg.maxCandidates) {
            break;
        }

        const int32_t next_delta = ps.delta[lookahead_way];
        page_pos += static_cast<int64_t>(next_delta);
        prev_delta += next_delta;
        curr_sig = updateSignature(curr_sig, next_delta);
    }

    result.lookaheadDepth = depth;
    return result;
}

} // namespace spp_ppf
} // namespace prefetch
} // namespace gem5
