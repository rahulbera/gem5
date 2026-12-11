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

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <unordered_set>
#include <vector>

#include "mem/cache/prefetch/signature_path_ppf_engine.hh"

using namespace gem5;
using namespace gem5::prefetch::spp_ppf;

namespace
{

constexpr Addr pageBase = 0x40000000ULL;
constexpr Addr defaultPc = 0x401000ULL;

Addr
block(uint64_t page, unsigned offset)
{
    return pageBase + (page << 12) + (static_cast<Addr>(offset) << 6);
}

struct SetRedundancyQuery : RedundancyQuery
{
    std::unordered_set<Addr> present;

    bool
    isPresent(Addr blk_addr) const override
    {
        return present.count(blk_addr) > 0;
    }
};

void
setWeightsToSum(Engine &engine, const Features &f, int32_t target_sum,
                int8_t min_w = -16, int8_t max_w = 15)
{
    const auto indices = engine.featureIndices(f);
    int32_t remaining = target_sum;
    for (unsigned i = 0; i < Engine::NumFeatures; i++) {
        const int32_t slots_left =
            static_cast<int32_t>(Engine::NumFeatures - i);
        int32_t val = remaining / slots_left;
        if (val > max_w) {
            val = max_w;
        } else if (val < min_w) {
            val = min_w;
        }
        engine.setWeightForTest(i, indices[i], static_cast<int8_t>(val));
        remaining -= val;
    }
    ASSERT_EQ(remaining, 0);
    ASSERT_EQ(engine.predict(f), target_sum);
}

/**
 * Feeds one observation of (last_sig = 1, delta = d) into the pattern table
 * on a fresh page, leaving MSHR gating enabled when suppress_issue is true.
 */
void
feedPatternForSig1(Engine &engine, uint64_t &next_page, int32_t d,
                   bool suppress_issue = false)
{
    const uint64_t p = next_page++;
    const RedundancyQuery empty_query;
    engine.operate(block(p, 10), defaultPc, suppress_issue, 0, empty_query);
    engine.operate(block(p, 11), defaultPc, suppress_issue, 0, empty_query);
    engine.operate(block(p, static_cast<unsigned>(11 + d)), defaultPc,
                   suppress_issue, 0, empty_query);
}

/**
 * Creates a fresh engine with pattern entry (sig=1, delta=+1) observed twice
 * so cDelta=1, cSig=2, local_conf=50, while leaving weights at zero.
 */
Engine
makePrimedStride1Engine(const EngineConfig &cfg, uint64_t &next_page)
{
    Engine engine(cfg);
    feedPatternForSig1(engine, next_page, 1, /*suppress_issue=*/true);
    feedPatternForSig1(engine, next_page, 1, /*suppress_issue=*/true);
    return engine;
}

bool
inRejectTable(const Engine &engine, const EngineConfig &cfg, Addr addr,
              const FilterEntry **out_entry = nullptr)
{
    size_t idx = 0;
    uint64_t tag = 0;
    engine.tableSlot(addr, cfg.rejectTableIndexBits, cfg.rejectTableTagBits,
                     idx, tag);
    const FilterEntry &r = engine.rejectTable()[idx];
    if (out_entry != nullptr) {
        *out_entry = &r;
    }
    return r.valid && r.tag == tag;
}

bool
lookupPrefetchEntry(const Engine &engine, const EngineConfig &cfg, Addr addr,
                    const FilterEntry **out_entry)
{
    size_t idx = 0;
    uint64_t tag = 0;
    engine.tableSlot(addr, cfg.prefetchTableIndexBits,
                     cfg.prefetchTableTagBits, idx, tag);
    const FilterEntry &e = engine.prefetchTable()[idx];
    *out_entry = &e;
    return e.valid && e.tag == tag;
}

} // anonymous namespace

TEST(SignaturePathPPFEngineTest, HashAndDeltaEncoding)
{
    EXPECT_EQ(Engine::hash(0ULL), 0ULL);
    EXPECT_EQ(Engine::hash(1ULL), 0x35130d0e4bffb696ULL);
    EXPECT_EQ(Engine::hash(0x123456789abcdef0ULL), 0xae68ca478a272b1eULL);

    EXPECT_EQ(Engine::encodeDelta(0), 0ULL);
    EXPECT_EQ(Engine::encodeDelta(1), 1ULL);
    EXPECT_EQ(Engine::encodeDelta(63), 63ULL);
    EXPECT_EQ(Engine::encodeDelta(-1), 65ULL);
    EXPECT_EQ(Engine::encodeDelta(-63), 127ULL);
    EXPECT_EQ(Engine::encodeDelta(64), 64ULL);
    EXPECT_EQ(Engine::encodeDelta(100), 100ULL);
    EXPECT_EQ(Engine::encodeDelta(-64), 128ULL);
    EXPECT_EQ(Engine::encodeDelta(-100), 164ULL);

    std::unordered_set<uint64_t> encoded;
    for (int32_t d = -63; d <= 63; d++) {
        const uint64_t code = Engine::encodeDelta(d);
        EXPECT_LT(code, 128ULL);
        EXPECT_TRUE(encoded.insert(code).second) << "duplicate delta " << d;
    }

    EXPECT_EQ(Engine::updateSignature(0U, 1), 1U);
    EXPECT_EQ(Engine::updateSignature(1U, 1), 9U);
    EXPECT_EQ(Engine::updateSignature(0U, -1), 65U);
    EXPECT_EQ(Engine::updateSignature(0xFFFU, 1), 0xFF9U);
    EXPECT_EQ(Engine::updateSignature(0x123U, -5),
              (((0x123U << 3) ^ 69U) & 0xFFFU));

    EngineConfig cfg;
    Engine engine(cfg);
    const Addr aligned = block(3, 7);
    const Addr unaligned = aligned + 17;
    size_t idx1 = 0;
    size_t idx2 = 0;
    uint64_t tag1 = 0;
    uint64_t tag2 = 0;
    engine.tableSlot(aligned, cfg.prefetchTableIndexBits,
                     cfg.prefetchTableTagBits, idx1, tag1);
    engine.tableSlot(unaligned, cfg.prefetchTableIndexBits,
                     cfg.prefetchTableTagBits, idx2, tag2);
    const uint64_t h = Engine::hash(aligned >> cfg.logBlockSize);
    EXPECT_EQ(idx1, static_cast<size_t>((h >> 6) & 0x3FFULL));
    EXPECT_EQ(tag1, h & 0x3FULL);
    EXPECT_EQ(idx1, idx2);
    EXPECT_EQ(tag1, tag2);

    size_t ridx = 0;
    uint64_t rtag = 0;
    engine.tableSlot(aligned, cfg.rejectTableIndexBits, cfg.rejectTableTagBits,
                     ridx, rtag);
    EXPECT_EQ(ridx, static_cast<size_t>((h >> 8) & 0x3FFULL));
    EXPECT_EQ(rtag, h & 0xFFULL);
}

TEST(SignaturePathPPFEngineTest, AccessClassificationMatchesPythia)
{
    // Upper-level prefetch takes priority over has_pc, pt_walk, and writable.
    {
        const AccessClassification c = classifyAccess(
            /*is_read=*/true, /*is_write=*/false, /*from_cache=*/false,
            /*needs_writable=*/true, /*is_inst_fetch=*/false,
            /*is_pt_walk=*/true, /*is_pref_task=*/true,
            /*is_load_like_writable=*/false, /*has_pc=*/false);
        EXPECT_EQ(c.kind, AccessKind::UpperPrefetch);
        EXPECT_EQ(c.ignoreReason, IgnoreReason::NotRead);
    }

    // Instruction fetch is ignored even when marked as prefetch or PT walk.
    {
        const AccessClassification c = classifyAccess(
            /*is_read=*/true, /*is_write=*/false, /*from_cache=*/false,
            /*needs_writable=*/false, /*is_inst_fetch=*/true,
            /*is_pt_walk=*/true, /*is_pref_task=*/true,
            /*is_load_like_writable=*/false, /*has_pc=*/true);
        EXPECT_EQ(c.kind, AccessKind::Ignored);
        EXPECT_EQ(c.ignoreReason, IgnoreReason::InstructionFetch);
    }

    // Page-table walk (not inst fetch, not upper prefetch), both read and
    // write.
    {
        const AccessClassification c = classifyAccess(
            /*is_read=*/true, /*is_write=*/false, /*from_cache=*/false,
            /*needs_writable=*/false, /*is_inst_fetch=*/false,
            /*is_pt_walk=*/true, /*is_pref_task=*/false,
            /*is_load_like_writable=*/false, /*has_pc=*/true);
        EXPECT_EQ(c.kind, AccessKind::Ignored);
        EXPECT_EQ(c.ignoreReason, IgnoreReason::PageTableWalk);

        const AccessClassification pt_write = classifyAccess(
            /*is_read=*/false, /*is_write=*/true, /*from_cache=*/false,
            /*needs_writable=*/true, /*is_inst_fetch=*/false,
            /*is_pt_walk=*/true, /*is_pref_task=*/false,
            /*is_load_like_writable=*/false, /*has_pc=*/true);
        EXPECT_EQ(pt_write.kind, AccessKind::Ignored);
        EXPECT_EQ(pt_write.ignoreReason, IgnoreReason::PageTableWalk);
    }

    // Non-read CPU store vs cache writeback (including prefetched-block
    // writeback) vs non-write maintenance.
    {
        const AccessClassification store = classifyAccess(
            /*is_read=*/false, /*is_write=*/true, /*from_cache=*/false,
            /*needs_writable=*/true, /*is_inst_fetch=*/false,
            /*is_pt_walk=*/false, /*is_pref_task=*/false,
            /*is_load_like_writable=*/false, /*has_pc=*/true);
        EXPECT_EQ(store.kind, AccessKind::Ignored);
        EXPECT_EQ(store.ignoreReason, IgnoreReason::Store);

        const AccessClassification wb = classifyAccess(
            /*is_read=*/false, /*is_write=*/true, /*from_cache=*/true,
            /*needs_writable=*/false, /*is_inst_fetch=*/false,
            /*is_pt_walk=*/false, /*is_pref_task=*/false,
            /*is_load_like_writable=*/false, /*has_pc=*/false);
        EXPECT_EQ(wb.kind, AccessKind::Ignored);
        EXPECT_EQ(wb.ignoreReason, IgnoreReason::NotRead);

        const AccessClassification pref_wb = classifyAccess(
            /*is_read=*/false, /*is_write=*/true, /*from_cache=*/true,
            /*needs_writable=*/false, /*is_inst_fetch=*/false,
            /*is_pt_walk=*/false, /*is_pref_task=*/true,
            /*is_load_like_writable=*/false, /*has_pc=*/false);
        EXPECT_EQ(pref_wb.kind, AccessKind::Ignored);
        EXPECT_EQ(pref_wb.ignoreReason, IgnoreReason::NotRead);

        const AccessClassification maint = classifyAccess(
            /*is_read=*/false, /*is_write=*/false, /*from_cache=*/false,
            /*needs_writable=*/false, /*is_inst_fetch=*/false,
            /*is_pt_walk=*/false, /*is_pref_task=*/false,
            /*is_load_like_writable=*/false, /*has_pc=*/true);
        EXPECT_EQ(maint.kind, AccessKind::Ignored);
        EXPECT_EQ(maint.ignoreReason, IgnoreReason::NotRead);
    }

    // Writable read (ReadEx) is ignored as Store unless load-like.
    {
        const AccessClassification rfo = classifyAccess(
            /*is_read=*/true, /*is_write=*/false, /*from_cache=*/false,
            /*needs_writable=*/true, /*is_inst_fetch=*/false,
            /*is_pt_walk=*/false, /*is_pref_task=*/false,
            /*is_load_like_writable=*/false, /*has_pc=*/true);
        EXPECT_EQ(rfo.kind, AccessKind::Ignored);
        EXPECT_EQ(rfo.ignoreReason, IgnoreReason::Store);

        const AccessClassification load_like = classifyAccess(
            /*is_read=*/true, /*is_write=*/false, /*from_cache=*/false,
            /*needs_writable=*/true, /*is_inst_fetch=*/false,
            /*is_pt_walk=*/false, /*is_pref_task=*/false,
            /*is_load_like_writable=*/true, /*has_pc=*/true);
        EXPECT_EQ(load_like.kind, AccessKind::DemandLoad);
        EXPECT_EQ(load_like.ignoreReason, IgnoreReason::NotRead);
    }

    // Demand read without PC vs normal demand load.
    {
        const AccessClassification no_pc = classifyAccess(
            /*is_read=*/true, /*is_write=*/false, /*from_cache=*/false,
            /*needs_writable=*/false, /*is_inst_fetch=*/false,
            /*is_pt_walk=*/false, /*is_pref_task=*/false,
            /*is_load_like_writable=*/false, /*has_pc=*/false);
        EXPECT_EQ(no_pc.kind, AccessKind::Ignored);
        EXPECT_EQ(no_pc.ignoreReason, IgnoreReason::NoPc);

        const AccessClassification load = classifyAccess(
            /*is_read=*/true, /*is_write=*/false, /*from_cache=*/false,
            /*needs_writable=*/false, /*is_inst_fetch=*/false,
            /*is_pt_walk=*/false, /*is_pref_task=*/false,
            /*is_load_like_writable=*/false, /*has_pc=*/true);
        EXPECT_EQ(load.kind, AccessKind::DemandLoad);
        EXPECT_EQ(load.ignoreReason, IgnoreReason::NotRead);
    }
}

TEST(SignaturePathPPFEngineTest, SignatureTableZeroInitPartialTagAndLru)
{
    EngineConfig cfg;
    cfg.signatureTableEntries = 4;
    cfg.signatureTableTagBits = 8;
    Engine engine(cfg);

    ASSERT_EQ(engine.signatureTable().size(), 4u);
    for (size_t i = 0; i < 4; i++) {
        EXPECT_FALSE(engine.signatureTable()[i].valid);
        EXPECT_EQ(engine.signatureTable()[i].tag, 0u);
        EXPECT_EQ(engine.signatureTable()[i].lastOffset, 0u);
        EXPECT_EQ(engine.signatureTable()[i].sig, 0u);
        EXPECT_EQ(engine.signatureTable()[i].lru, static_cast<uint32_t>(i));
    }

    // First miss allocates slot 0 with sig = 0.
    engine.operate(block(0x10, 2), defaultPc);
    EXPECT_TRUE(engine.signatureTable()[0].valid);
    EXPECT_EQ(engine.signatureTable()[0].tag, 0x10u);
    EXPECT_EQ(engine.signatureTable()[0].lastOffset, 2u);
    EXPECT_EQ(engine.signatureTable()[0].sig, 0u);
    EXPECT_EQ(engine.signatureTable()[0].lru, 0u);

    // Second access to same page updates sig from 0 -> 3; last_sig was 0 so
    // the pattern table is not updated.
    engine.operate(block(0x10, 5), defaultPc);
    EXPECT_EQ(engine.signatureTable()[0].sig, 3u);
    EXPECT_EQ(engine.signatureTable()[0].lastOffset, 5u);
    for (const PatternSet &ps : engine.patternTable()) {
        EXPECT_EQ(ps.cSig, 0u);
    }

    // Zero-delta re-access leaves stored signature unchanged, emits no
    // prefetches, and does not update the pattern table.
    const OperateResult zero_res = engine.operate(block(0x10, 5), defaultPc);
    EXPECT_TRUE(zero_res.prefetches.empty());
    EXPECT_EQ(engine.signatureTable()[0].sig, 3u);
    EXPECT_EQ(engine.signatureTable()[0].lastOffset, 5u);
    for (const PatternSet &ps : engine.patternTable()) {
        EXPECT_EQ(ps.cSig, 0u);
    }

    // Partial-tag aliasing: page 0x110 shares lower 8 tag bits (0x10) with
    // page 0x10, hits slot 0, computes delta = 8 - 5 = +3, and updates
    // patternTable[hash(3) % sets].
    engine.operate(block(0x110, 8), defaultPc);
    EXPECT_EQ(engine.signatureTable()[0].tag, 0x10u);
    EXPECT_EQ(engine.signatureTable()[0].lastOffset, 8u);
    const uint32_t sig_after_pos = Engine::updateSignature(3u, 3);
    EXPECT_EQ(engine.signatureTable()[0].sig, sig_after_pos);
    const size_t pat_set =
        static_cast<size_t>(Engine::hash(3u) % cfg.patternTableSets);
    EXPECT_EQ(engine.patternTable()[pat_set].cSig, 1u);

    // Negative delta ST hit: moving from offset 8 to offset 5 computes
    // delta = -3, updates the stored signature with the negative delta, and
    // updates patternTable[hash(sig_after_pos) % sets].
    engine.operate(block(0x10, 5), defaultPc);
    EXPECT_EQ(engine.signatureTable()[0].lastOffset, 5u);
    EXPECT_EQ(engine.signatureTable()[0].sig,
              Engine::updateSignature(sig_after_pos, -3));
    const size_t neg_pat_set = static_cast<size_t>(
        Engine::hash(sig_after_pos) % cfg.patternTableSets);
    EXPECT_EQ(engine.patternTable()[neg_pat_set].cSig, 1u);

    // Fill slots 1, 2, 3 with distinct partial tags.
    engine.operate(block(0x11, 0), defaultPc);
    engine.operate(block(0x12, 0), defaultPc);
    engine.operate(block(0x13, 0), defaultPc);
    EXPECT_EQ(engine.signatureTable()[0].lru, 3u);
    EXPECT_EQ(engine.signatureTable()[1].lru, 2u);
    EXPECT_EQ(engine.signatureTable()[2].lru, 1u);
    EXPECT_EQ(engine.signatureTable()[3].lru, 0u);

    // Even a zero-delta hit promotes slot 0 to MRU (lru = 0); slot 1 becomes
    // the LRU victim (lru = 3).
    engine.operate(block(0x10, 5), defaultPc);
    EXPECT_EQ(engine.signatureTable()[0].lru, 0u);
    EXPECT_EQ(engine.signatureTable()[1].lru, 3u);
    EXPECT_EQ(engine.signatureTable()[2].lru, 2u);
    EXPECT_EQ(engine.signatureTable()[3].lru, 1u);

    // A 5th distinct partial tag evicts slot 1 (tag 0x11) and zero-inits sig.
    engine.operate(block(0x14, 4), defaultPc);
    EXPECT_EQ(engine.signatureTable()[1].tag, 0x14u);
    EXPECT_EQ(engine.signatureTable()[1].lastOffset, 4u);
    EXPECT_EQ(engine.signatureTable()[1].sig, 0u);
    EXPECT_EQ(engine.signatureTable()[1].lru, 0u);
    EXPECT_EQ(engine.signatureTable()[0].lru, 1u);
    EXPECT_EQ(engine.signatureTable()[2].lru, 3u);
    EXPECT_EQ(engine.signatureTable()[3].lru, 2u);

    // Even when a signature is trained in the pattern table, a zero-delta
    // re-access suppresses prefetch generation (empty prefetches).
    {
        EngineConfig trained_cfg;
        uint64_t next_page = 0;
        Engine trained_engine =
            makePrimedStride1Engine(trained_cfg, next_page);
        const uint64_t p = next_page++;
        trained_engine.operate(block(p, 0), defaultPc);
        ASSERT_EQ(trained_engine.operate(block(p, 1), defaultPc).prefetches,
                  std::vector<Addr>{block(p, 2)});
        const OperateResult repeat_res =
            trained_engine.operate(block(p, 1), defaultPc);
        EXPECT_TRUE(repeat_res.prefetches.empty());
        EXPECT_EQ(repeat_res.lookaheadDepth, 0u);
    }
}

TEST(SignaturePathPPFEngineTest,
     PatternTableTaglessZeroInitCounterHalvingAndVictim)
{
    EngineConfig cfg;
    cfg.patternTableSets = 16;
    cfg.patternTableWays = 2;
    cfg.patternCounterBits = 3; // cSigMax = 7
    Engine engine(cfg);

    const size_t set =
        static_cast<size_t>(Engine::hash(1u) % cfg.patternTableSets);
    const PatternSet &ps = engine.patternTable()[set];
    ASSERT_EQ(ps.delta.size(), 2u);
    ASSERT_EQ(ps.cDelta.size(), 2u);
    EXPECT_EQ(ps.cSig, 0u);
    EXPECT_EQ(ps.delta[0], 0);
    EXPECT_EQ(ps.cDelta[0], 0u);
    EXPECT_EQ(ps.delta[1], 0);
    EXPECT_EQ(ps.cDelta[1], 0u);

    uint64_t next_page = 0;

    // Miss #1: allocates way 0 with cDelta = 0 (zero-initialized), cSig = 1.
    feedPatternForSig1(engine, next_page, 2, /*suppress_issue=*/true);
    EXPECT_EQ(ps.cSig, 1u);
    EXPECT_EQ(ps.delta[0], 2);
    EXPECT_EQ(ps.cDelta[0], 0u);
    EXPECT_EQ(ps.delta[1], 0);
    EXPECT_EQ(ps.cDelta[1], 0u);

    // Because cDelta[0] == 0, local_conf == 0 so a probe emits no prefetch.
    const uint64_t probe_page = next_page++;
    engine.operate(block(probe_page, 10), defaultPc);
    const OperateResult zero_conf_res =
        engine.operate(block(probe_page, 11), defaultPc);
    EXPECT_TRUE(zero_conf_res.prefetches.empty());
    EXPECT_EQ(engine.counters().candidates, 0u);

    // Hit on delta +2: cDelta[0] -> 1, cSig -> 2.
    feedPatternForSig1(engine, next_page, 2, /*suppress_issue=*/true);
    EXPECT_EQ(ps.cSig, 2u);
    EXPECT_EQ(ps.delta[0], 2);
    EXPECT_EQ(ps.cDelta[0], 1u);

    // Miss #2 (delta +5): allocates way 1 with cDelta = 0 and does NOT
    // decrement sibling way 0.
    feedPatternForSig1(engine, next_page, 5, /*suppress_issue=*/true);
    EXPECT_EQ(ps.cSig, 3u);
    EXPECT_EQ(ps.delta[0], 2);
    EXPECT_EQ(ps.cDelta[0], 1u);
    EXPECT_EQ(ps.delta[1], 5);
    EXPECT_EQ(ps.cDelta[1], 0u);

    // Two hits on delta +5: cDelta[1] -> 2, cSig -> 5.
    feedPatternForSig1(engine, next_page, 5, /*suppress_issue=*/true);
    feedPatternForSig1(engine, next_page, 5, /*suppress_issue=*/true);
    EXPECT_EQ(ps.cSig, 5u);
    EXPECT_EQ(ps.cDelta[0], 1u);
    EXPECT_EQ(ps.cDelta[1], 2u);

    // Miss #3 (delta -3): victim is way 0 (cDelta 1 < 2); way 0 becomes
    // (-3, 0), way 1 stays (5, 2) untouched, cSig -> 6.
    feedPatternForSig1(engine, next_page, -3, /*suppress_issue=*/true);
    EXPECT_EQ(ps.cSig, 6u);
    EXPECT_EQ(ps.delta[0], -3);
    EXPECT_EQ(ps.cDelta[0], 0u);
    EXPECT_EQ(ps.delta[1], 5);
    EXPECT_EQ(ps.cDelta[1], 2u);

    // Hit on delta +5 reaches cSig == cSigMax (7) without halving yet.
    feedPatternForSig1(engine, next_page, 5, /*suppress_issue=*/true);
    EXPECT_EQ(ps.cSig, 7u);
    EXPECT_EQ(ps.cDelta[0], 0u);
    EXPECT_EQ(ps.cDelta[1], 3u);

    // Next hit pushes cSig to 8 > 7 and halves all counters (>>= 1):
    // cDelta[0] = 0, cDelta[1] = 4 >> 1 = 2, cSig = 8 >> 1 = 4.
    feedPatternForSig1(engine, next_page, 5, /*suppress_issue=*/true);
    EXPECT_EQ(ps.cSig, 4u);
    EXPECT_EQ(ps.cDelta[0], 0u);
    EXPECT_EQ(ps.cDelta[1], 2u);

    // Tagless aliasing: sig2 = updateSignature(0, -34) = 98 hashes to the
    // same pattern set as sig = 1 (mod 16) and hits way 1 (delta +5).
    const uint32_t alias_sig = Engine::updateSignature(0u, -34);
    ASSERT_NE(alias_sig, 1u);
    ASSERT_EQ(
        static_cast<size_t>(Engine::hash(alias_sig) % cfg.patternTableSets),
        set);
    const uint64_t alias_page = next_page++;
    const RedundancyQuery empty_query;
    engine.operate(block(alias_page, 50), defaultPc, true, 0, empty_query);
    engine.operate(block(alias_page, 16), defaultPc, true, 0, empty_query);
    engine.operate(block(alias_page, 21), defaultPc, true, 0, empty_query);
    EXPECT_EQ(ps.cSig, 5u);
    EXPECT_EQ(ps.cDelta[1], 3u);

    // Equal non-zero cDelta victim tie-break (lowest way wins) and miss-path
    // counter halving when cSig exceeds cSigMax (7).
    {
        Engine engine2(cfg);
        const PatternSet &ps2 = engine2.patternTable()[set];
        uint64_t p2 = 0;

        // Way 0 = (+2, cDelta=2), Way 1 = (+5, cDelta=2), cSig = 6.
        for (unsigned i = 0; i < 3; i++) {
            feedPatternForSig1(engine2, p2, 2, /*suppress_issue=*/true);
        }
        for (unsigned i = 0; i < 3; i++) {
            feedPatternForSig1(engine2, p2, 5, /*suppress_issue=*/true);
        }
        ASSERT_EQ(ps2.cSig, 6u);
        ASSERT_EQ(ps2.cDelta[0], 2u);
        ASSERT_EQ(ps2.cDelta[1], 2u);

        // Missing delta (-1) with equal non-zero cDelta evicts way 0 (lowest
        // index) and brings cSig to cSigMax (7) without halving.
        feedPatternForSig1(engine2, p2, -1, /*suppress_issue=*/true);
        EXPECT_EQ(ps2.cSig, 7u);
        EXPECT_EQ(ps2.delta[0], -1);
        EXPECT_EQ(ps2.cDelta[0], 0u);
        EXPECT_EQ(ps2.delta[1], 5);
        EXPECT_EQ(ps2.cDelta[1], 2u);

        // Another missing delta (+4) pushes cSig to 8 > 7 on the miss path
        // and halves all counters: cSig = 4, cDelta[0] = 0, cDelta[1] = 1.
        feedPatternForSig1(engine2, p2, 4, /*suppress_issue=*/true);
        EXPECT_EQ(ps2.cSig, 4u);
        EXPECT_EQ(ps2.delta[0], 4);
        EXPECT_EQ(ps2.cDelta[0], 0u);
        EXPECT_EQ(ps2.delta[1], 5);
        EXPECT_EQ(ps2.cDelta[1], 1u);
    }
}

TEST(SignaturePathPPFEngineTest, PerceptronFeaturesBlockAlignmentAndThresholds)
{
    const EngineConfig cfg;

    // 1. Exact 9 feature indices for a representative Features vector.
    {
        Engine engine(cfg);
        Features f;
        f.triggerAddr = block(0x123, 0x2a);
        f.pc = 0x401234ULL;
        f.pcHistory = {0x401200ULL, 0x401180ULL, 0x401100ULL};
        f.delta = -7;
        f.signature = 0x35au;
        f.confidence = 75u;
        f.depth = 3u;

        const auto idx = engine.featureIndices(f);
        const uint64_t cache_line = f.triggerAddr >> cfg.logBlockSize;
        const uint64_t page_addr = f.triggerAddr >> cfg.logPageSize;
        const uint64_t enc_delta = Engine::encodeDelta(f.delta);

        EXPECT_EQ(idx[0], static_cast<size_t>(f.triggerAddr % 2048ULL));
        EXPECT_EQ(idx[1], static_cast<size_t>(cache_line % 4096ULL));
        EXPECT_EQ(idx[2], static_cast<size_t>(page_addr % 4096ULL));
        EXPECT_EQ(idx[3],
                  static_cast<size_t>((f.confidence ^ page_addr) % 4096ULL));
        EXPECT_EQ(idx[4],
                  static_cast<size_t>((f.signature ^ enc_delta) % 1024ULL));
        EXPECT_EQ(idx[5],
                  static_cast<size_t>((f.pcHistory[0] ^ (f.pcHistory[1] >> 1) ^
                                       (f.pcHistory[2] >> 2)) %
                                      4096ULL));
        EXPECT_EQ(idx[6], static_cast<size_t>((f.pc ^ f.depth) % 1024ULL));
        EXPECT_EQ(idx[7], static_cast<size_t>((f.pc ^ enc_delta) % 2048ULL));
        EXPECT_EQ(idx[8], static_cast<size_t>(f.confidence % 128ULL));
    }

    // 2. Unaligned trigger address is block-aligned in both emitted address
    //    and stored FilterEntry::features, and pcHistory captures prior PCs.
    {
        uint64_t next_page = 0;
        Engine engine = makePrimedStride1Engine(cfg, next_page);
        const uint64_t p = next_page++;
        const Addr pc1 = 0x500100ULL;
        const Addr pc2 = 0x500200ULL;

        engine.operate(block(p, 0) + 13, pc1);
        const std::array<Addr, 3> prev_pcs = engine.pcHistoryState();
        EXPECT_EQ(prev_pcs[0], pc1);

        const OperateResult res = engine.operate(block(p, 1) + 37, pc2);
        ASSERT_EQ(res.prefetches.size(), 1u);
        EXPECT_EQ(res.prefetches[0], block(p, 2));

        const FilterEntry *entry = nullptr;
        ASSERT_TRUE(lookupPrefetchEntry(engine, cfg, block(p, 2), &entry));
        EXPECT_EQ(entry->features.triggerAddr, block(p, 1));
        EXPECT_EQ(entry->features.pc, pc2);
        EXPECT_EQ(entry->features.pcHistory, prev_pcs);
        EXPECT_EQ(entry->features.delta, 1);
        EXPECT_EQ(entry->features.signature, 1u);
        EXPECT_EQ(entry->features.confidence, 50u);
        EXPECT_EQ(entry->features.depth, 0u);
        EXPECT_EQ(engine.pcHistoryState()[0], pc2);
        EXPECT_EQ(engine.pcHistoryState()[1], pc1);

        const Addr pc3 = 0x500300ULL;
        engine.operate(block(p, 3), pc3);
        EXPECT_EQ(engine.pcHistoryState(),
                  (std::array<Addr, 3>{pc3, pc2, pc1}));
    }

    // 3. Exact boundary decisions at thresholdHigh (-5) and thresholdLow
    // (-15).
    const std::array<int32_t, 4> test_sums = {-5, -6, -15, -16};
    for (int32_t target_sum : test_sums) {
        uint64_t next_page = 0;
        Engine engine = makePrimedStride1Engine(cfg, next_page);
        const uint64_t p = next_page++;
        const Addr pc_trigger = 0x601000ULL;
        engine.operate(block(p, 0), defaultPc);

        Features expected_f;
        expected_f.triggerAddr = block(p, 1);
        expected_f.pc = pc_trigger;
        expected_f.pcHistory = engine.pcHistoryState();
        expected_f.delta = 1;
        expected_f.signature = 1u;
        expected_f.confidence = 50u;
        expected_f.depth = 0u;
        setWeightsToSum(engine, expected_f, target_sum);

        const auto before = engine.counters();
        const OperateResult res = engine.operate(block(p, 1), pc_trigger);
        const auto after = engine.counters();

        EXPECT_EQ(after.candidates - before.candidates, 1u);

        const Addr cand_addr = block(p, 2);
        const FilterEntry *rej = nullptr;
        if (target_sum >= cfg.thresholdHigh) {
            EXPECT_EQ(after.acceptedHigh - before.acceptedHigh, 1u);
            EXPECT_EQ(after.acceptedLow - before.acceptedLow, 0u);
            EXPECT_EQ(after.rejected - before.rejected, 0u);
            EXPECT_EQ(res.prefetches, std::vector<Addr>{cand_addr});
            EXPECT_EQ(res.lookaheadDepth, 1u);
            EXPECT_TRUE(engine.inPrefetchTable(cand_addr));
            EXPECT_FALSE(inRejectTable(engine, cfg, cand_addr, &rej));
        } else if (target_sum >= cfg.thresholdLow) {
            EXPECT_EQ(after.acceptedHigh - before.acceptedHigh, 0u);
            EXPECT_EQ(after.acceptedLow - before.acceptedLow, 1u);
            EXPECT_EQ(after.rejected - before.rejected, 0u);
            EXPECT_TRUE(res.prefetches.empty());
            EXPECT_EQ(res.lookaheadDepth, 1u);
            EXPECT_FALSE(engine.inPrefetchTable(cand_addr));
            ASSERT_TRUE(inRejectTable(engine, cfg, cand_addr, &rej));
            EXPECT_EQ(rej->sum, target_sum);
        } else {
            EXPECT_EQ(after.acceptedHigh - before.acceptedHigh, 0u);
            EXPECT_EQ(after.acceptedLow - before.acceptedLow, 0u);
            EXPECT_EQ(after.rejected - before.rejected, 1u);
            EXPECT_TRUE(res.prefetches.empty());
            EXPECT_EQ(res.lookaheadDepth, 0u);
            EXPECT_FALSE(engine.inPrefetchTable(cand_addr));
            ASSERT_TRUE(inRejectTable(engine, cfg, cand_addr, &rej));
            EXPECT_EQ(rej->sum, target_sum);
        }
    }
}

TEST(SignaturePathPPFEngineTest, TrainingDirectionsClampingAndSaturation)
{
    const EngineConfig cfg;

    // 1. Useful prefetch within training margin increments all 9 weights by
    //    +1 once and does not re-train on duplicate demands.
    {
        uint64_t next_page = 0;
        Engine engine = makePrimedStride1Engine(cfg, next_page);
        const uint64_t p = next_page++;
        engine.operate(block(p, 0), defaultPc);
        const OperateResult res = engine.operate(block(p, 1), defaultPc);
        ASSERT_EQ(res.prefetches, std::vector<Addr>{block(p, 2)});

        const FilterEntry *entry = nullptr;
        ASSERT_TRUE(lookupPrefetchEntry(engine, cfg, block(p, 2), &entry));
        const auto indices = engine.featureIndices(entry->features);

        engine.operate(block(p, 2), defaultPc);
        EXPECT_EQ(engine.accuracyUseful(), 1u);
        EXPECT_EQ(engine.counters().trainedUseful, 1u);
        for (unsigned i = 0; i < Engine::NumFeatures; i++) {
            EXPECT_EQ(engine.weight(i, indices[i]), 1);
        }

        // Second demand for the same block must not train again.
        engine.operate(block(p, 2), defaultPc);
        EXPECT_EQ(engine.accuracyUseful(), 1u);
        EXPECT_EQ(engine.counters().trainedUseful, 1u);
        for (unsigned i = 0; i < Engine::NumFeatures; i++) {
            EXPECT_EQ(engine.weight(i, indices[i]), 1);
        }
    }

    // 2. Useful prefetch saturates at trainingThresholdPositive (90) while
    //    sum == 89 still trains by +1.
    for (int32_t sum : {89, 90}) {
        uint64_t next_page = 0;
        Engine engine = makePrimedStride1Engine(cfg, next_page);
        const uint64_t p = next_page++;
        const Addr pc_trig = 0x701000ULL;
        engine.operate(block(p, 0), defaultPc);

        Features f;
        f.triggerAddr = block(p, 1);
        f.pc = pc_trig;
        f.pcHistory = engine.pcHistoryState();
        f.delta = 1;
        f.signature = 1u;
        f.confidence = 50u;
        f.depth = 0u;
        setWeightsToSum(engine, f, sum);
        const auto indices = engine.featureIndices(f);
        std::array<int8_t, Engine::NumFeatures> before_w{};
        for (unsigned i = 0; i < Engine::NumFeatures; i++) {
            before_w[i] = engine.weight(i, indices[i]);
        }

        const OperateResult res = engine.operate(block(p, 1), pc_trig);
        ASSERT_EQ(res.prefetches, std::vector<Addr>{block(p, 2)});

        engine.operate(block(p, 2), pc_trig);
        EXPECT_EQ(engine.counters().trainedUseful, 1u);
        const int32_t expected_step =
            (sum < cfg.trainingThresholdPositive) ? 1 : 0;
        for (unsigned i = 0; i < Engine::NumFeatures; i++) {
            EXPECT_EQ(engine.weight(i, indices[i]),
                      before_w[i] + expected_step)
                << "sum=" << sum << " feature=" << i;
        }
    }

    // 3. Useless eviction trains by -1 even when sum >= 90, clamps pfUseful
    //    at 0 (no underflow), decrements pfUseful when > 0, and clears entry.
    {
        uint64_t next_page = 0;
        Engine engine = makePrimedStride1Engine(cfg, next_page);
        const uint64_t p = next_page++;
        const Addr pc_trig = 0x702000ULL;
        engine.operate(block(p, 0), defaultPc);

        Features f;
        f.triggerAddr = block(p, 1);
        f.pc = pc_trig;
        f.pcHistory = engine.pcHistoryState();
        f.delta = 1;
        f.signature = 1u;
        f.confidence = 50u;
        f.depth = 0u;
        setWeightsToSum(engine, f, 90);
        const auto indices = engine.featureIndices(f);

        ASSERT_EQ(engine.operate(block(p, 1), pc_trig).prefetches,
                  std::vector<Addr>{block(p, 2)});
        EXPECT_EQ(engine.accuracyUseful(), 0u);

        engine.notifyEvict(block(p, 2));
        EXPECT_EQ(engine.accuracyUseful(), 0u);
        EXPECT_EQ(engine.counters().trainedUseless, 1u);
        EXPECT_FALSE(engine.inPrefetchTable(block(p, 2)));
        for (unsigned i = 0; i < Engine::NumFeatures; i++) {
            EXPECT_EQ(engine.weight(i, indices[i]), 9);
        }

        // Now verify pfUseful decrements from 1 -> 0 on a subsequent useless
        // eviction.
        const uint64_t p_good = next_page++;
        engine.operate(block(p_good, 0), defaultPc);
        ASSERT_EQ(engine.operate(block(p_good, 1), defaultPc).prefetches,
                  std::vector<Addr>{block(p_good, 2)});
        engine.operate(block(p_good, 2), defaultPc);
        EXPECT_EQ(engine.accuracyUseful(), 1u);

        const uint64_t p_bad = next_page++;
        engine.operate(block(p_bad, 0), defaultPc);
        ASSERT_EQ(engine.operate(block(p_bad, 1), defaultPc).prefetches,
                  std::vector<Addr>{block(p_bad, 2)});
        engine.notifyEvict(block(p_bad, 2));
        EXPECT_EQ(engine.accuracyUseful(), 0u);
        EXPECT_EQ(engine.counters().trainedUseless, 2u);
    }

    // 4. False-negative reject-table demand trains by +1 even when sum == -80
    //    (at trainingThresholdNegative) and clears the reject-table entry.
    {
        uint64_t next_page = 0;
        Engine engine = makePrimedStride1Engine(cfg, next_page);
        const uint64_t p = next_page++;
        const Addr pc_trig = 0x703000ULL;
        engine.operate(block(p, 0), defaultPc);

        Features f;
        f.triggerAddr = block(p, 1);
        f.pc = pc_trig;
        f.pcHistory = engine.pcHistoryState();
        f.delta = 1;
        f.signature = 1u;
        f.confidence = 50u;
        f.depth = 0u;
        setWeightsToSum(engine, f, cfg.trainingThresholdNegative);
        const auto indices = engine.featureIndices(f);
        std::array<int8_t, Engine::NumFeatures> before_w{};
        for (unsigned i = 0; i < Engine::NumFeatures; i++) {
            before_w[i] = engine.weight(i, indices[i]);
        }

        EXPECT_TRUE(engine.operate(block(p, 1), pc_trig).prefetches.empty());
        ASSERT_TRUE(inRejectTable(engine, cfg, block(p, 2)));

        engine.operate(block(p, 2), pc_trig);
        EXPECT_EQ(engine.counters().trainedRejected, 1u);
        EXPECT_FALSE(inRejectTable(engine, cfg, block(p, 2)));
        for (unsigned i = 0; i < Engine::NumFeatures; i++) {
            EXPECT_EQ(engine.weight(i, indices[i]), before_w[i] + 1);
        }

        // Repeat demand for the same block must not double-train.
        engine.operate(block(p, 2), pc_trig);
        EXPECT_EQ(engine.counters().trainedRejected, 1u);
        for (unsigned i = 0; i < Engine::NumFeatures; i++) {
            EXPECT_EQ(engine.weight(i, indices[i]), before_w[i] + 1);
        }
    }

    // 4b. Accepted-low candidate (thresholdLow <= sum < thresholdHigh) is
    //     recorded in rejectTable, trains by +1 on demand, and does not
    //     double-train on repeat demand.
    {
        uint64_t next_page = 0;
        Engine engine = makePrimedStride1Engine(cfg, next_page);
        const uint64_t p = next_page++;
        const Addr pc_low = 0x703500ULL;
        engine.operate(block(p, 0), defaultPc);

        Features f;
        f.triggerAddr = block(p, 1);
        f.pc = pc_low;
        f.pcHistory = engine.pcHistoryState();
        f.delta = 1;
        f.signature = 1u;
        f.confidence = 50u;
        f.depth = 0u;
        setWeightsToSum(engine, f, -10);
        const auto indices = engine.featureIndices(f);
        std::array<int8_t, Engine::NumFeatures> before_w{};
        for (unsigned i = 0; i < Engine::NumFeatures; i++) {
            before_w[i] = engine.weight(i, indices[i]);
        }

        const auto before = engine.counters();
        EXPECT_TRUE(engine.operate(block(p, 1), pc_low).prefetches.empty());
        const auto after = engine.counters();
        EXPECT_EQ(after.acceptedLow - before.acceptedLow, 1u);
        const FilterEntry *rej = nullptr;
        ASSERT_TRUE(inRejectTable(engine, cfg, block(p, 2), &rej));
        EXPECT_EQ(rej->sum, -10);

        engine.operate(block(p, 2), pc_low);
        EXPECT_EQ(engine.counters().trainedRejected, 1u);
        EXPECT_FALSE(inRejectTable(engine, cfg, block(p, 2)));
        for (unsigned i = 0; i < Engine::NumFeatures; i++) {
            EXPECT_EQ(engine.weight(i, indices[i]), before_w[i] + 1);
        }

        engine.operate(block(p, 2), pc_low);
        EXPECT_EQ(engine.counters().trainedRejected, 1u);
        for (unsigned i = 0; i < Engine::NumFeatures; i++) {
            EXPECT_EQ(engine.weight(i, indices[i]), before_w[i] + 1);
        }
    }

    // 5. Weight clamping at +15 (weightMax) and -16 (weightMin) for 5-bit
    //    signed weights.
    {
        uint64_t next_page = 0;
        Engine engine = makePrimedStride1Engine(cfg, next_page);
        const uint64_t p1 = next_page++;
        const Addr pc_hi = 0x704000ULL;
        engine.operate(block(p1, 0), defaultPc);

        Features f_hi;
        f_hi.triggerAddr = block(p1, 1);
        f_hi.pc = pc_hi;
        f_hi.pcHistory = engine.pcHistoryState();
        f_hi.delta = 1;
        f_hi.signature = 1u;
        f_hi.confidence = 50u;
        f_hi.depth = 0u;
        const auto idx_hi = engine.featureIndices(f_hi);
        engine.setWeightForTest(0, idx_hi[0], 15);
        ASSERT_EQ(engine.predict(f_hi), 15);

        ASSERT_EQ(engine.operate(block(p1, 1), pc_hi).prefetches,
                  std::vector<Addr>{block(p1, 2)});
        engine.operate(block(p1, 2), pc_hi);
        EXPECT_EQ(engine.weight(0, idx_hi[0]), 15);
        for (unsigned i = 1; i < Engine::NumFeatures; i++) {
            EXPECT_EQ(engine.weight(i, idx_hi[i]), 1);
        }

        const uint64_t p2 = next_page++;
        const Addr pc_lo = 0x705000ULL;
        engine.operate(block(p2, 0), defaultPc);

        Features f_lo;
        f_lo.triggerAddr = block(p2, 1);
        f_lo.pc = pc_lo;
        f_lo.pcHistory = engine.pcHistoryState();
        f_lo.delta = 1;
        f_lo.signature = 1u;
        f_lo.confidence = 66u;
        f_lo.depth = 0u;
        const auto idx_lo = engine.featureIndices(f_lo);
        engine.setWeightForTest(0, idx_lo[0], -16);
        for (unsigned i = 1; i < Engine::NumFeatures; i++) {
            engine.setWeightForTest(i, idx_lo[i], 2);
        }
        ASSERT_EQ(engine.predict(f_lo), 0);

        ASSERT_EQ(engine.operate(block(p2, 1), pc_lo).prefetches,
                  std::vector<Addr>{block(p2, 2)});
        engine.notifyEvict(block(p2, 2));
        EXPECT_EQ(engine.weight(0, idx_lo[0]), -16);
        for (unsigned i = 1; i < Engine::NumFeatures; i++) {
            EXPECT_EQ(engine.weight(i, idx_lo[i]), 1);
        }
    }
}

TEST(SignaturePathPPFEngineTest,
     LookaheadDepthConsistencyAcrossPredictPrefetchAndReject)
{
    const EngineConfig cfg;
    Engine engine(cfg);

    // Train signatures 1, 9, 73 with stride +1 twice so each reaches
    // cDelta = 1, cSig = 2 (while signature 585 remains empty).
    for (uint64_t p = 0; p < 2; p++) {
        for (unsigned off = 0; off <= 4; off++) {
            engine.operate(block(p, off), defaultPc);
        }
    }

    // Walk page 2 so three issued prefetches become useful -> pfIssued = 3,
    // pfUseful = 3 (global_accuracy = 100), and pat[1, 9, 73] reach
    // cDelta = 2, cSig = 3 (local_conf = 66).
    for (unsigned off = 0; off <= 4; off++) {
        engine.operate(block(2, off), defaultPc);
    }
    ASSERT_EQ(engine.accuracyIssued(), 3u);
    ASSERT_EQ(engine.accuracyUseful(), 3u);

    // Prepare page 3 with a fresh PC so depth 0 (acceptedHigh), depth 1
    // (acceptedLow -> rejectTable, continues lookahead), and depth 2
    // (acceptedHigh) all evaluate in one operate() call.
    const Addr pc_probe = 0x501000ULL;
    engine.operate(block(3, 0), 0x500000ULL);
    const std::array<Addr, 3> prev_pcs = engine.pcHistoryState();

    // Expected confidences:
    //   depth 0: (100 * 2) / 3 = 66
    //   depth 1: (((100 * 2) / 3) * 66) / 100 = 43
    //   depth 2: (((100 * 2) / 3) * 43) / 100 = 28
    const Features f0{block(3, 1), pc_probe, prev_pcs, 1, 1u, 66u, 0u};
    const Features f1{block(3, 1), pc_probe, prev_pcs, 2, 9u, 43u, 1u};
    const Features f2{block(3, 1), pc_probe, prev_pcs, 3, 73u, 28u, 2u};

    // Feature 8 indexes solely by confidence (66, 43, 28 are all distinct),
    // so we can tune each hop's perceptron sum independently.
    const auto tune_sum = [&](const Features &f, int32_t target) {
        const auto indices = engine.featureIndices(f);
        const int32_t diff = target - engine.predict(f);
        const int32_t cur = static_cast<int32_t>(engine.weight(8, indices[8]));
        ASSERT_GE(cur + diff, -16);
        ASSERT_LE(cur + diff, 15);
        engine.setWeightForTest(8, indices[8],
                                static_cast<int8_t>(cur + diff));
        ASSERT_EQ(engine.predict(f), target);
    };
    tune_sum(f0, 0);
    tune_sum(f1, -10);
    tune_sum(f2, 2);

    const OperateResult res = engine.operate(block(3, 1), pc_probe);
    EXPECT_EQ(res.lookaheadDepth, 3u);
    ASSERT_EQ(res.prefetches, (std::vector<Addr>{block(3, 2), block(3, 4)}));

    // Depth 0 stored in prefetchTable with depth == 0 and matching sum.
    const FilterEntry *e0 = nullptr;
    ASSERT_TRUE(lookupPrefetchEntry(engine, cfg, block(3, 2), &e0));
    EXPECT_EQ(e0->features.depth, 0u);
    EXPECT_EQ(e0->features.delta, 1);
    EXPECT_EQ(e0->features.signature, 1u);
    EXPECT_EQ(e0->features.confidence, 66u);
    EXPECT_EQ(e0->sum, 0);
    EXPECT_EQ(engine.predict(e0->features), e0->sum);

    // Depth 1 stored in rejectTable with depth == 1 and matching sum.
    const FilterEntry *r1 = nullptr;
    ASSERT_TRUE(inRejectTable(engine, cfg, block(3, 3), &r1));
    EXPECT_EQ(r1->features.depth, 1u);
    EXPECT_EQ(r1->features.delta, 2);
    EXPECT_EQ(r1->features.signature, 9u);
    EXPECT_EQ(r1->features.confidence, 43u);
    EXPECT_EQ(r1->sum, -10);
    EXPECT_EQ(engine.predict(r1->features), r1->sum);
    EXPECT_FALSE(engine.inPrefetchTable(block(3, 3)));

    // Depth 2 stored in prefetchTable with depth == 2 and matching sum.
    const FilterEntry *e2 = nullptr;
    ASSERT_TRUE(lookupPrefetchEntry(engine, cfg, block(3, 4), &e2));
    EXPECT_EQ(e2->features.depth, 2u);
    EXPECT_EQ(e2->features.delta, 3);
    EXPECT_EQ(e2->features.signature, 73u);
    EXPECT_EQ(e2->features.confidence, 28u);
    EXPECT_EQ(e2->sum, 2);
    EXPECT_EQ(engine.predict(e2->features), e2->sum);

    // Rejected candidate (< thresholdLow) at depth 1 stops lookahead at
    // depth 1 while still recording the depth-1 candidate in rejectTable.
    {
        Engine stop_engine(cfg);
        for (uint64_t p = 0; p < 3; p++) {
            for (unsigned off = 0; off <= 4; off++) {
                stop_engine.operate(block(p, off), defaultPc);
            }
        }
        ASSERT_EQ(stop_engine.accuracyIssued(), 3u);
        ASSERT_EQ(stop_engine.accuracyUseful(), 3u);

        const Addr pc_stop = 0x503000ULL;
        stop_engine.operate(block(3, 0), 0x502000ULL);
        const std::array<Addr, 3> stop_pcs = stop_engine.pcHistoryState();

        const Features sf0{block(3, 1), pc_stop, stop_pcs, 1, 1u, 66u, 0u};
        const Features sf1{block(3, 1), pc_stop, stop_pcs, 2, 9u, 43u, 1u};

        const auto idx0 = stop_engine.featureIndices(sf0);
        const int32_t diff0 = 0 - stop_engine.predict(sf0);
        stop_engine.setWeightForTest(
            8, idx0[8],
            static_cast<int8_t>(stop_engine.weight(8, idx0[8]) + diff0));
        ASSERT_EQ(stop_engine.predict(sf0), 0);

        // Adjust sf1 using features 3 and 8 (both distinct from sf0 because
        // confidence 43 != 66) to reach -16 (< thresholdLow = -15).
        const auto idx1 = stop_engine.featureIndices(sf1);
        ASSERT_NE(idx1[3], idx0[3]);
        ASSERT_NE(idx1[8], idx0[8]);
        const int32_t diff1 = -16 - stop_engine.predict(sf1);
        const int32_t part_a = diff1 / 2;
        const int32_t part_b = diff1 - part_a;
        stop_engine.setWeightForTest(
            3, idx1[3],
            static_cast<int8_t>(stop_engine.weight(3, idx1[3]) + part_a));
        stop_engine.setWeightForTest(
            8, idx1[8],
            static_cast<int8_t>(stop_engine.weight(8, idx1[8]) + part_b));
        ASSERT_EQ(stop_engine.predict(sf0), 0);
        ASSERT_EQ(stop_engine.predict(sf1), -16);

        const OperateResult stop_res =
            stop_engine.operate(block(3, 1), pc_stop);
        EXPECT_EQ(stop_res.lookaheadDepth, 1u);
        EXPECT_EQ(stop_res.prefetches, std::vector<Addr>{block(3, 2)});

        const FilterEntry *sr1 = nullptr;
        ASSERT_TRUE(inRejectTable(stop_engine, cfg, block(3, 3), &sr1));
        EXPECT_EQ(sr1->features.depth, 1u);
        EXPECT_EQ(sr1->sum, -16);
        EXPECT_FALSE(stop_engine.inPrefetchTable(block(3, 4)));
        EXPECT_FALSE(inRejectTable(stop_engine, cfg, block(3, 4)));
    }
}

TEST(SignaturePathPPFEngineTest,
     GhrPageCrossingBootstrapAndAll100ConfidenceSafety)
{
    // Part A: Page crossing populates GHR and bootstraps the next page's
    //         very first access with immediate prefetch generation.
    {
        const EngineConfig cfg;
        Engine engine(cfg);
        const RedundancyQuery empty_query;

        // Train pat[1] and pat[9] for delta +1 twice (local_conf = 50).
        for (uint64_t p = 0; p < 2; p++) {
            for (unsigned off = 0; off <= 3; off++) {
                engine.operate(block(p, off), defaultPc, true, 0, empty_query);
            }
        }

        // Cross page 2 boundary: off 62 -> off 63 predicts target offset 64
        // (next page offset 0).
        engine.operate(block(2, 62), defaultPc);
        const OperateResult cross_res =
            engine.operate(block(2, 63), defaultPc);
        EXPECT_TRUE(cross_res.prefetches.empty());
        EXPECT_EQ(engine.counters().pageCrossings, 1u);
        ASSERT_FALSE(engine.historyRegister().empty());
        const HistoryEntry &h0 = engine.historyRegister()[0];
        EXPECT_TRUE(h0.valid);
        EXPECT_EQ(h0.sig, 1u);
        EXPECT_EQ(h0.confidence, 50u);
        EXPECT_EQ(h0.offset, 0u);
        EXPECT_EQ(h0.delta, 1);

        // First access to brand-new page 3 at offset 0 seeds signature from
        // GHR (updateSignature(1, 1) == 9) and immediately emits block(3, 1).
        const OperateResult boot_res = engine.operate(block(3, 0), defaultPc);
        EXPECT_EQ(engine.counters().historySeeds, 1u);
        EXPECT_EQ(boot_res.prefetches, std::vector<Addr>{block(3, 1)});
    }

    // Part B: Filling all 8 GHR entries with identical peak confidence
    //         (99 with 7-bit pattern counters) and inserting a 9th distinct
    //         offset replaces way 0 cleanly without crashing; in-place update
    //         preserves other entries.
    {
        EngineConfig cfg;
        cfg.patternCounterBits = 7; // cSigMax = 127 -> max local_conf = 99
        Engine engine(cfg);
        const RedundancyQuery empty_query;

        // Saturate pat[9] (sig = 9, delta = +9) to cDelta = 126, cSig = 127.
        for (uint64_t p = 0; p < 127; p++) {
            engine.operate(block(p, 0), defaultPc, true, 0, empty_query);
            engine.operate(block(p, 9), defaultPc, true, 0, empty_query);
            engine.operate(block(p, 18), defaultPc, true, 0, empty_query);
        }

        // Fill all 8 GHR slots with distinct crossing offsets 0..7 at conf 99.
        for (unsigned k = 0; k < cfg.ghrEntries; k++) {
            const uint64_t p = 130 + k;
            engine.operate(block(p, 46 + k), defaultPc);
            const OperateResult res =
                engine.operate(block(p, 55 + k), defaultPc);
            EXPECT_TRUE(res.prefetches.empty());
        }

        ASSERT_EQ(engine.historyRegister().size(), 8u);
        for (unsigned k = 0; k < 8; k++) {
            const HistoryEntry &h = engine.historyRegister()[k];
            EXPECT_TRUE(h.valid);
            EXPECT_EQ(h.offset, k);
            EXPECT_EQ(h.confidence, 99u);
            EXPECT_EQ(h.sig, 9u);
            EXPECT_EQ(h.delta, 9);
        }

        // 9th distinct crossing offset (offset = 8) must deterministically
        // evict way 0 (lowest index tie-break) with zero out-of-bounds access.
        engine.operate(block(138, 54), defaultPc);
        engine.operate(block(138, 63), defaultPc);
        EXPECT_EQ(engine.historyRegister()[0].offset, 8u);
        EXPECT_EQ(engine.historyRegister()[0].confidence, 99u);
        for (unsigned k = 1; k < 8; k++) {
            EXPECT_EQ(engine.historyRegister()[k].offset, k);
        }

        // In-place update on an existing offset (offset = 3) with a different
        // signature, delta, and confidence must overwrite slot 3 while leaving
        // all other GHR slots intact.
        ASSERT_NE(Engine::hash(4u) % cfg.patternTableSets,
                  Engine::hash(9u) % cfg.patternTableSets);
        for (uint64_t p = 140; p < 142; p++) {
            engine.operate(block(p, 0), defaultPc, true, 0, empty_query);
            engine.operate(block(p, 4), defaultPc, true, 0, empty_query);
            engine.operate(block(p, 8), defaultPc, true, 0, empty_query);
        }
        engine.operate(block(142, 59), defaultPc);
        engine.operate(block(142, 63), defaultPc);
        EXPECT_EQ(engine.historyRegister()[3].offset, 3u);
        EXPECT_EQ(engine.historyRegister()[3].sig, 4u);
        EXPECT_EQ(engine.historyRegister()[3].delta, 4);
        EXPECT_EQ(engine.historyRegister()[3].confidence, 50u);
        EXPECT_EQ(engine.historyRegister()[0].offset, 8u);
        EXPECT_EQ(engine.historyRegister()[0].sig, 9u);
        EXPECT_EQ(engine.historyRegister()[0].delta, 9);
        EXPECT_EQ(engine.historyRegister()[0].confidence, 99u);
        for (unsigned k = 1; k < 8; k++) {
            if (k == 3) {
                continue;
            }
            EXPECT_EQ(engine.historyRegister()[k].offset, k);
            EXPECT_EQ(engine.historyRegister()[k].sig, 9u);
            EXPECT_EQ(engine.historyRegister()[k].delta, 9);
            EXPECT_EQ(engine.historyRegister()[k].confidence, 99u);
        }
    }

    // Part C: When GHR is full with unequal confidences, the lowest-confidence
    //         entry is evicted.
    {
        EngineConfig cfg;
        cfg.ghrEntries = 2;
        Engine engine(cfg);
        const RedundancyQuery empty_query;
        uint64_t p = 0;

        auto train_stride = [&](unsigned stride, unsigned count) {
            for (unsigned i = 0; i < count; i++) {
                engine.operate(block(p, 0), defaultPc, true, 0, empty_query);
                engine.operate(block(p, stride), defaultPc, true, 0,
                               empty_query);
                engine.operate(block(p, 2 * stride), defaultPc, true, 0,
                               empty_query);
                p++;
            }
        };

        // sig 1 (+1): 4 obs -> cDelta=3, cSig=4 -> conf=75
        train_stride(1, 4);
        // sig 2 (+2): 2 obs -> cDelta=1, cSig=2 -> conf=50
        train_stride(2, 2);
        // sig 3 (+3): 3 obs -> cDelta=2, cSig=3 -> conf=66
        train_stride(3, 3);

        // Slot 0: offset 0, conf 75
        engine.operate(block(p, 62), defaultPc);
        engine.operate(block(p, 63), defaultPc);
        p++;
        // Slot 1: offset 1, conf 50
        engine.operate(block(p, 61), defaultPc);
        engine.operate(block(p, 63), defaultPc);
        p++;
        ASSERT_EQ(engine.historyRegister()[0].confidence, 75u);
        ASSERT_EQ(engine.historyRegister()[1].confidence, 50u);

        // 3rd crossing (offset 2, conf 66) must evict slot 1 (conf 50 < 75).
        engine.operate(block(p, 60), defaultPc);
        engine.operate(block(p, 63), defaultPc);
        EXPECT_EQ(engine.historyRegister()[0].offset, 0u);
        EXPECT_EQ(engine.historyRegister()[0].confidence, 75u);
        EXPECT_EQ(engine.historyRegister()[1].offset, 2u);
        EXPECT_EQ(engine.historyRegister()[1].confidence, 66u);
    }

    // Part D: Global accuracy clamps to 100 when post-halving pfUseful
    //         exceeds pfIssued, keeping lookahead confidence <= 99 and
    //         strictly decaying across depths.
    {
        EngineConfig cfg;
        cfg.accuracyCounterBits = 2; // accuracyCounterMax = 3
        cfg.patternCounterBits = 7;  // cSigMax = 127
        Engine engine(cfg);
        const RedundancyQuery empty_query;

        // Prime pat[1], pat[9], pat[73] to (15, 16) and pat[0x249] to
        // (31, 32) without issuing prefetches.
        for (uint64_t p = 0; p < 16; p++) {
            for (unsigned off = 0; off <= 6; off++) {
                engine.operate(block(p, off), defaultPc, true, 0, empty_query);
            }
        }
        ASSERT_EQ(engine.accuracyIssued(), 0u);
        ASSERT_EQ(engine.accuracyUseful(), 0u);

        // Pick 4 pages whose offset-2 blocks map to distinct prefetch-table
        // indices so all 4 remain tracked across halving.
        std::vector<uint64_t> pages;
        std::unordered_set<size_t> used_idx;
        for (uint64_t p = 20; pages.size() < 4; p++) {
            size_t idx = 0;
            uint64_t tag = 0;
            engine.tableSlot(block(p, 2), cfg.prefetchTableIndexBits,
                             cfg.prefetchTableTagBits, idx, tag);
            if (used_idx.insert(idx).second) {
                pages.push_back(p);
            }
        }

        // Issue 4 single-hop prefetches (pfUseful == 0 so depth-1 conf == 0);
        // the 4th exceeds accuracyCounterMax (3) and halves pfIssued: 4 -> 2.
        for (uint64_t p : pages) {
            engine.operate(block(p, 0), defaultPc);
            const OperateResult r = engine.operate(block(p, 1), defaultPc);
            ASSERT_EQ(r.prefetches, std::vector<Addr>{block(p, 2)});
        }
        ASSERT_EQ(engine.accuracyIssued(), 2u);
        ASSERT_EQ(engine.accuracyUseful(), 0u);

        // Demand all 4 prefetched blocks -> pfUseful == 4 > pfIssued == 2.
        for (uint64_t p : pages) {
            engine.operate(block(p, 2), defaultPc, true, 0, empty_query);
        }
        ASSERT_EQ(engine.accuracyIssued(), 2u);
        ASSERT_EQ(engine.accuracyUseful(), 4u);

        // Pick a collision-free probe page for depths 0..3 (offsets 2..5).
        uint64_t p_probe = 100;
        while (true) {
            std::unordered_set<size_t> probe_idx = used_idx;
            bool ok = true;
            for (unsigned off = 2; off <= 5; off++) {
                size_t idx = 0;
                uint64_t tag = 0;
                engine.tableSlot(block(p_probe, off),
                                 cfg.prefetchTableIndexBits,
                                 cfg.prefetchTableTagBits, idx, tag);
                if (!probe_idx.insert(idx).second) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                break;
            }
            p_probe++;
        }

        engine.operate(block(p_probe, 0), defaultPc);
        const OperateResult probe_res =
            engine.operate(block(p_probe, 1), defaultPc);
        ASSERT_GE(probe_res.prefetches.size(), 4u);

        // pat[1] = (19, 20) -> 95; pat[9], pat[73] = (15, 16) -> 93;
        // pat[0x249] = (31, 32) -> 96. With global_accuracy clamped to 100:
        // depth 0: 95, depth 1: 88, depth 2: 81, depth 3: 77.
        const std::array<uint32_t, 4> expected_conf = {95u, 88u, 81u, 77u};
        uint32_t prev_conf = 100u;
        for (unsigned d = 0; d < 4; d++) {
            const FilterEntry *e = nullptr;
            ASSERT_TRUE(
                lookupPrefetchEntry(engine, cfg, block(p_probe, 2 + d), &e));
            EXPECT_EQ(e->features.confidence, expected_conf[d]);
            EXPECT_LE(e->features.confidence, 99u);
            EXPECT_LT(e->features.confidence, prev_conf);
            prev_conf = e->features.confidence;
        }
    }
}

TEST(SignaturePathPPFEngineTest, RecentPagesWarmupBudgetAndAccuracyHalving)
{
    // Part A: Unfilled recentPagesBuf slots must not count as page 0 during
    //         warmup, and budget = ceil(queueSize / distinct_pages).
    {
        EngineConfig cfg;
        cfg.recentPages = 30;
        cfg.queueSize = 6;
        Engine engine(cfg);
        const RedundancyQuery empty_query;

        EXPECT_EQ(engine.recentPagesFilledCount(), 0u);

        // Walk page 10 sequentially to reach the 0x249 stride-+1 fixed point.
        for (unsigned off = 0; off <= 7; off++) {
            engine.operate(block(10, off), defaultPc);
        }
        EXPECT_EQ(engine.recentPagesFilledCount(), 8u);

        // At off 8: recentPagesFilled == 9 < 30, distinct == 1 -> budget = 6.
        // Lookahead emits 5 prefetches (9..13). Counting unfilled zero slots
        // as page 0 would wrongly shrink budget to ceil(6/2) = 3.
        const OperateResult warmup_res =
            engine.operate(block(10, 8), defaultPc);
        EXPECT_EQ(engine.recentPagesFilledCount(), 9u);
        EXPECT_EQ(warmup_res.prefetches.size(), 5u);
        EXPECT_EQ(engine.counters().overBudget, 0u);

        // Demand blocks 9..13 with MSHR gated so pfUseful == pfIssued == 7
        // (global_accuracy = 100) while staying on page 10.
        for (unsigned off = 9; off <= 13; off++) {
            engine.operate(block(10, off), defaultPc, true, 0, empty_query);
        }
        ASSERT_EQ(engine.accuracyIssued(), 7u);
        ASSERT_EQ(engine.accuracyUseful(), 7u);

        // At off 14: still 1 distinct page -> budget = 6, emits all 6 blocks
        // (15..20).
        const OperateResult single_page_res =
            engine.operate(block(10, 14), defaultPc);
        EXPECT_EQ(engine.recentPagesFilledCount(), 15u);
        EXPECT_EQ(single_page_res.prefetches.size(), 6u);

        // Mark blocks 15..20 useful (MSHR gated) -> pfUseful == pfIssued
        // == 13.
        for (unsigned off = 15; off <= 20; off++) {
            engine.operate(block(10, off), defaultPc, true, 0, empty_query);
        }
        ASSERT_EQ(engine.accuracyIssued(), 13u);
        ASSERT_EQ(engine.accuracyUseful(), 13u);

        // Touch a 2nd distinct page (page 11): budget = ceil(6 / 2) = 3.
        engine.operate(block(11, 0), defaultPc);
        const uint64_t over_before_2 = engine.counters().overBudget;
        const OperateResult two_page_res =
            engine.operate(block(10, 21), defaultPc);
        EXPECT_EQ(
            two_page_res.prefetches,
            (std::vector<Addr>{block(10, 22), block(10, 23), block(10, 24)}));
        EXPECT_GT(engine.counters().overBudget, over_before_2);

        // Mark blocks 22..24 useful (MSHR gated) -> global_accuracy = 100.
        for (unsigned off = 22; off <= 24; off++) {
            engine.operate(block(10, off), defaultPc, true, 0, empty_query);
        }

        // Touch a 3rd distinct page (page 12): budget = ceil(6 / 3) = 2.
        engine.operate(block(12, 0), defaultPc);
        const uint64_t over_before_3 = engine.counters().overBudget;
        const OperateResult three_page_res =
            engine.operate(block(10, 25), defaultPc);
        EXPECT_EQ(three_page_res.prefetches,
                  (std::vector<Addr>{block(10, 26), block(10, 27)}));
        EXPECT_GT(engine.counters().overBudget, over_before_3);

        // Mark blocks 26..27 useful (MSHR gated).
        for (unsigned off = 26; off <= 27; off++) {
            engine.operate(block(10, off), defaultPc, true, 0, empty_query);
        }
        EXPECT_EQ(engine.recentPagesFilledCount(), cfg.recentPages);

        // Touch a 4th distinct page (page 13): ceiling division yields
        // budget = ceil(6 / 4) = 2 (whereas floor division would yield 1).
        engine.operate(block(13, 0), defaultPc);
        const uint64_t over_before_4 = engine.counters().overBudget;
        const OperateResult four_page_res =
            engine.operate(block(10, 28), defaultPc);
        EXPECT_EQ(four_page_res.prefetches,
                  (std::vector<Addr>{block(10, 29), block(10, 30)}));
        EXPECT_GT(engine.counters().overBudget, over_before_4);

        // Age pages 11..13 completely out of the 30-entry recentPages window
        // (off 28 was 1st consecutive page-10 access; offs 29..56 add 28 more;
        // off 57 is the 30th) so budget recovers back to full queueSize (6).
        for (unsigned off = 29; off <= 56; off++) {
            engine.operate(block(10, off), defaultPc, true, 0, empty_query);
        }
        const OperateResult aged_res =
            engine.operate(block(10, 57), defaultPc);
        EXPECT_EQ(aged_res.prefetches.size(), cfg.queueSize);
        EXPECT_EQ(engine.recentPagesFilledCount(), cfg.recentPages);
    }

    // Part B: Accuracy counter halving when pfIssued exceeds
    //         (1 << accuracyCounterBits) - 1.
    {
        EngineConfig cfg;
        cfg.accuracyCounterBits = 3; // accuracyCounterMax = 7
        uint64_t next_page = 0;
        Engine engine = makePrimedStride1Engine(cfg, next_page);

        // Issue 7 prefetches across 7 pages; mark 5 of them useful.
        for (unsigned i = 0; i < 7; i++) {
            const uint64_t p = next_page++;
            engine.operate(block(p, 0), defaultPc);
            const OperateResult res = engine.operate(block(p, 1), defaultPc);
            ASSERT_EQ(res.prefetches, std::vector<Addr>{block(p, 2)});
            if (i < 5) {
                engine.operate(block(p, 2), defaultPc);
            }
        }
        EXPECT_EQ(engine.accuracyIssued(), 7u);
        EXPECT_EQ(engine.accuracyUseful(), 5u);

        // The 8th issued prefetch exceeds accuracyCounterMax (7) and halves
        // both counters: 8 >> 1 = 4, 5 >> 1 = 2.
        const uint64_t p_halve = next_page++;
        engine.operate(block(p_halve, 0), defaultPc);
        const OperateResult res = engine.operate(block(p_halve, 1), defaultPc);
        ASSERT_EQ(res.prefetches, std::vector<Addr>{block(p_halve, 2)});
        EXPECT_EQ(engine.accuracyIssued(), 4u);
        EXPECT_EQ(engine.accuracyUseful(), 2u);
    }
}

TEST(SignaturePathPPFEngineTest, RejectTableCandidateLimit32)
{
    const EngineConfig cfg;
    ASSERT_EQ(cfg.rejectTableCandidateLimit, 32u);
    Engine engine(cfg);
    const RedundancyQuery empty_query;

    // Build fixed-point signature 0x249 on page 0 and get pfIssued=1,
    // pfUseful=1 (global_accuracy=100) with pat[0x249] saturated at
    // cDelta=14, cSig=15 (local_conf=93).
    for (unsigned off = 0; off <= 6; off++) {
        engine.operate(block(0, off), defaultPc);
    }
    ASSERT_EQ(engine.accuracyIssued(), 1u);
    ASSERT_EQ(engine.accuracyUseful(), 0u);

    // Offsets 7..19 with MSHR gated mark block(0, 7) useful and ramp
    // pat[0x249] to cDelta=14, cSig=15 without issuing or rejecting anything.
    for (unsigned off = 7; off <= 19; off++) {
        engine.operate(block(0, off), defaultPc, true, 0, empty_query);
    }
    ASSERT_EQ(engine.accuracyIssued(), 1u);
    ASSERT_EQ(engine.accuracyUseful(), 1u);

    // Prime page 10 (offsets 5..39 are collision-free in the 1024-entry
    // reject table) up to sig = 0x049 at offset 3.
    for (unsigned off = 0; off <= 3; off++) {
        engine.operate(block(10, off), defaultPc, true, 0, empty_query);
    }

    // Verify reject table starts completely empty.
    for (const FilterEntry &r : engine.rejectTable()) {
        ASSERT_FALSE(r.valid);
    }

    // Set feature 0 weight for trigger block(10, 4) to -11 so every hop
    // evaluates to sum in [-11, -8] (between thresholdLow=-15 and
    // thresholdHigh=-5): lookahead continues across all 35 hops while every
    // hop is eligible for reject-table insertion until the limit of 32.
    const Addr pc_test = 0x701124ULL;
    const size_t feat0_idx = static_cast<size_t>(block(10, 4) % 2048ULL);
    engine.setWeightForTest(0, feat0_idx, -11);

    const OperateResult res = engine.operate(block(10, 4), pc_test);
    EXPECT_TRUE(res.prefetches.empty());
    ASSERT_EQ(res.lookaheadDepth, 35u);

    // Candidates 0..30 increment num_candidates to 1..31 (< 32) and ARE
    // recorded in the reject table.
    for (unsigned off = 5; off <= 35; off++) {
        EXPECT_TRUE(inRejectTable(engine, cfg, block(10, off)))
            << "expected reject-table entry at offset " << off;
    }

    // Candidates 31..34 increment num_candidates to 32..35 (>= 32) and must
    // NOT be recorded in the reject table.
    for (unsigned off = 36; off <= 39; off++) {
        EXPECT_FALSE(inRejectTable(engine, cfg, block(10, off)))
            << "unexpected reject-table entry at offset " << off;
    }

    size_t valid_rejects = 0;
    for (const FilterEntry &r : engine.rejectTable()) {
        if (r.valid) {
            valid_rejects++;
        }
    }
    EXPECT_EQ(valid_rejects, 31u);

    // Out-of-page (!in_page) candidates below thresholdHigh (both acceptedLow
    // and rejected) must NOT be recorded in the reject table.
    for (int32_t target_sum : {-10, -16}) {
        uint64_t next_page = 0;
        Engine cross_engine = makePrimedStride1Engine(cfg, next_page);
        const uint64_t p = next_page++;
        const Addr pc_cross = 0x702000ULL;
        cross_engine.operate(block(p, 62), defaultPc);

        Features f;
        f.triggerAddr = block(p, 63);
        f.pc = pc_cross;
        f.pcHistory = cross_engine.pcHistoryState();
        f.delta = 1;
        f.signature = 1u;
        f.confidence = 50u;
        f.depth = 0u;
        setWeightsToSum(cross_engine, f, target_sum);

        const OperateResult cross_res =
            cross_engine.operate(block(p, 63), pc_cross);
        EXPECT_TRUE(cross_res.prefetches.empty());
        EXPECT_FALSE(inRejectTable(cross_engine, cfg, block(p + 1, 0)));
        for (const FilterEntry &r : cross_engine.rejectTable()) {
            EXPECT_FALSE(r.valid);
        }
    }
}

TEST(SignaturePathPPFEngineTest,
     FullCacheMshrAndPfqGatingPreventsGhostFilterEntries)
{
    const EngineConfig cfg;
    const SetRedundancyQuery empty_query;

    // 1. MSHR-full gating blocks high-confidence candidates before filter
    //    insertion and does not create ghost entries in prefetchTable or
    //    rejectTable.
    {
        uint64_t next_page = 0;
        Engine engine = makePrimedStride1Engine(cfg, next_page);
        const uint64_t p = next_page++;
        engine.operate(block(p, 0), defaultPc);

        const auto before = engine.counters();
        const OperateResult res = engine.operate(
            block(p, 1), defaultPc, /*mshr_full=*/true, 0, empty_query);
        const auto after = engine.counters();

        EXPECT_TRUE(res.prefetches.empty());
        EXPECT_EQ(res.lookaheadDepth, 0u);
        EXPECT_EQ(after.blockedByQueueOrMshr - before.blockedByQueueOrMshr,
                  1u);
        EXPECT_EQ(after.issued - before.issued, 0u);
        EXPECT_EQ(engine.accuracyIssued(), 0u);
        EXPECT_FALSE(engine.inPrefetchTable(block(p, 2)));
        EXPECT_FALSE(inRejectTable(engine, cfg, block(p, 2)));
    }

    // 2. Full PFQ gating (pfq_occupancy == queueSize) blocks emission and
    //    prevents ghost entries.
    {
        uint64_t next_page = 0;
        Engine engine = makePrimedStride1Engine(cfg, next_page);
        const uint64_t p = next_page++;
        engine.operate(block(p, 0), defaultPc);

        const auto before = engine.counters();
        const OperateResult res = engine.operate(block(p, 1), defaultPc, false,
                                                 cfg.queueSize, empty_query);
        const auto after = engine.counters();

        EXPECT_TRUE(res.prefetches.empty());
        EXPECT_EQ(after.blockedByQueueOrMshr - before.blockedByQueueOrMshr,
                  1u);
        EXPECT_EQ(engine.accuracyIssued(), 0u);
        EXPECT_FALSE(engine.inPrefetchTable(block(p, 2)));
    }

    // 3. Partial PFQ gating (queueSize - 1 occupied) with two high-confidence
    //    ways emits exactly one prefetch and blocks the second without a
    //    ghost filter entry.
    {
        uint64_t next_page = 0;
        Engine engine = makePrimedStride1Engine(cfg, next_page);
        // Add a second trained delta (+2) to pat[1].
        feedPatternForSig1(engine, next_page, 2, /*suppress_issue=*/true);
        feedPatternForSig1(engine, next_page, 2, /*suppress_issue=*/true);

        const uint64_t p = next_page++;
        engine.operate(block(p, 0), defaultPc);
        const auto before = engine.counters();
        const OperateResult res = engine.operate(
            block(p, 1), defaultPc, false, cfg.queueSize - 1, empty_query);
        const auto after = engine.counters();

        ASSERT_EQ(res.prefetches, std::vector<Addr>{block(p, 2)});
        EXPECT_EQ(after.issued - before.issued, 1u);
        EXPECT_EQ(after.blockedByQueueOrMshr - before.blockedByQueueOrMshr,
                  1u);
        EXPECT_TRUE(engine.inPrefetchTable(block(p, 2)));
        EXPECT_FALSE(engine.inPrefetchTable(block(p, 3)));
    }

    // 4. Cache/MSHR/PFQ residency gating (redundancy.isPresent) suppresses
    //    emission without creating a ghost prefetch-table entry; filter-table
    //    redundancy suppresses duplicate emission on a later trigger.
    {
        uint64_t next_page = 0;
        Engine engine = makePrimedStride1Engine(cfg, next_page);
        const uint64_t p = next_page++;
        engine.operate(block(p, 0), defaultPc);

        SetRedundancyQuery query;
        query.present.insert(block(p, 2));
        const auto before = engine.counters();
        const OperateResult res =
            engine.operate(block(p, 1), defaultPc, false, 0, query);
        const auto after = engine.counters();

        EXPECT_TRUE(res.prefetches.empty());
        EXPECT_EQ(after.redundantInCache - before.redundantInCache, 1u);
        EXPECT_EQ(after.issued - before.issued, 0u);
        EXPECT_EQ(engine.accuracyIssued(), 0u);
        EXPECT_FALSE(engine.inPrefetchTable(block(p, 2)));

        // Verify prefetch-table redundancy suppresses duplicate emission when
        // the same block is triggered again after signature-table eviction.
        EngineConfig small_st_cfg = cfg;
        small_st_cfg.signatureTableEntries = 2;
        uint64_t sp = 0;
        Engine small_engine = makePrimedStride1Engine(small_st_cfg, sp);
        const uint64_t target_p = sp++;
        small_engine.operate(block(target_p, 0), defaultPc);
        ASSERT_EQ(
            small_engine.operate(block(target_p, 1), defaultPc).prefetches,
            std::vector<Addr>{block(target_p, 2)});
        EXPECT_TRUE(small_engine.inPrefetchTable(block(target_p, 2)));
        // Evict target_p from the 2-entry ST so it restarts from sig = 0.
        small_engine.operate(block(sp++, 0), defaultPc);
        small_engine.operate(block(sp++, 0), defaultPc);
        small_engine.operate(block(target_p, 0), defaultPc);
        const auto filt_before = small_engine.counters();
        const OperateResult dup_res =
            small_engine.operate(block(target_p, 1), defaultPc);
        const auto filt_after = small_engine.counters();
        EXPECT_TRUE(dup_res.prefetches.empty());
        EXPECT_EQ(filt_after.redundantInFilter - filt_before.redundantInFilter,
                  1u);
    }

    // 5. MSHR-full gating blocks only high-threshold candidates; an
    //    acceptedLow candidate still advances lookahead and records in
    //    rejectTable while a subsequent acceptedHigh hop is blocked.
    {
        Engine engine(cfg);
        for (uint64_t p = 0; p < 2; p++) {
            for (unsigned off = 0; off <= 3; off++) {
                engine.operate(block(p, off), defaultPc, true, 0, empty_query);
            }
        }
        // Obtain pfIssued == 1, pfUseful == 1 (global_accuracy = 100) and
        // bump pat[1] to (2, 3 -> local_conf = 66) while pat[9] stays (1, 2).
        engine.operate(block(2, 0), defaultPc);
        ASSERT_EQ(engine.operate(block(2, 1), defaultPc).prefetches,
                  std::vector<Addr>{block(2, 2)});
        engine.operate(block(2, 2), defaultPc, true, 0, empty_query);
        ASSERT_EQ(engine.accuracyIssued(), 1u);
        ASSERT_EQ(engine.accuracyUseful(), 1u);

        const Addr pc_gate = 0x801000ULL;
        engine.operate(block(3, 0), 0x800000ULL);
        const std::array<Addr, 3> prev_pcs = engine.pcHistoryState();

        const Features f0{block(3, 1), pc_gate, prev_pcs, 1, 1u, 66u, 0u};
        const Features f1{block(3, 1), pc_gate, prev_pcs, 2, 9u, 33u, 1u};
        const auto idx0 = engine.featureIndices(f0);
        const auto idx1 = engine.featureIndices(f1);
        ASSERT_NE(idx0[8], idx1[8]);
        engine.setWeightForTest(
            8, idx0[8],
            static_cast<int8_t>(engine.weight(8, idx0[8]) +
                                (-10 - engine.predict(f0))));
        engine.setWeightForTest(8, idx1[8],
                                static_cast<int8_t>(engine.weight(8, idx1[8]) +
                                                    (0 - engine.predict(f1))));
        ASSERT_EQ(engine.predict(f0), -10);
        ASSERT_EQ(engine.predict(f1), 0);

        const auto before = engine.counters();
        const OperateResult res = engine.operate(
            block(3, 1), pc_gate, /*mshr_full=*/true, 0, empty_query);
        const auto after = engine.counters();

        EXPECT_TRUE(res.prefetches.empty());
        EXPECT_EQ(res.lookaheadDepth, 1u);
        EXPECT_EQ(after.acceptedLow - before.acceptedLow, 1u);
        EXPECT_EQ(after.acceptedHigh - before.acceptedHigh, 1u);
        EXPECT_EQ(after.blockedByQueueOrMshr - before.blockedByQueueOrMshr,
                  1u);
        EXPECT_TRUE(inRejectTable(engine, cfg, block(3, 2)));
        EXPECT_FALSE(engine.inPrefetchTable(block(3, 3)));
        EXPECT_FALSE(inRejectTable(engine, cfg, block(3, 3)));
    }
}

TEST(SignaturePathPPFEngineTest, ExactCandidateAccountingInvariant)
{
    auto drive_workload = [](Engine &engine, const EngineConfig &cfg) {
        constexpr unsigned num_pages = 6;
        uint64_t total_emitted = 0;
        std::vector<Addr> pending_evict;
        unsigned step = 0;

        for (unsigned pass = 0; pass < 2; pass++) {
            for (unsigned off = 0; off < Engine::BlocksPerPage; off++) {
                for (unsigned p = 0; p < num_pages; p++) {
                    const Addr addr = block(p, off);
                    const Addr pc = defaultPc + 0x10ULL * p;
                    const bool mshr_full = (step % 11 == 0);
                    const size_t pfq_occ =
                        (step % 13 == 0) ? cfg.queueSize : 0u;

                    SetRedundancyQuery query;
                    if (step % 7 == 0) {
                        for (unsigned k = 1;
                             k <= 4 && off + k < Engine::BlocksPerPage; k++) {
                            query.present.insert(block(p, off + k));
                        }
                    }

                    const OperateResult res =
                        engine.operate(addr, pc, mshr_full, pfq_occ, query);
                    total_emitted += res.prefetches.size();

                    if (res.prefetches.size() >= 2) {
                        if (step % 17 == 0) {
                            engine.notifyEvict(res.prefetches.back());
                        } else if (pending_evict.size() < 8) {
                            pending_evict.push_back(res.prefetches.back());
                        }
                    } else if (step % 17 == 0 && !pending_evict.empty()) {
                        engine.notifyEvict(pending_evict.back());
                        pending_evict.pop_back();
                    }
                    step++;
                }
            }
        }
        if (!pending_evict.empty()) {
            engine.notifyEvict(pending_evict.back());
        }

        // Trigger a fresh page access at offset 0 so GHR seeds at least once.
        const OperateResult seed_res = engine.operate(block(10, 0), defaultPc);
        total_emitted += seed_res.prefetches.size();
        return total_emitted;
    };

    // Subtest A: thresholdLow == thresholdHigh (acceptedLow == 0) gives an
    // exact partition of acceptedHigh across all 6 disposition counters.
    {
        EngineConfig cfg;
        cfg.thresholdLow = cfg.thresholdHigh;
        cfg.maxCandidates = 1000;
        cfg.queueSize = 8;
        Engine engine(cfg);

        // Push page 5's feature-2 and feature-6 weights negative so candidates
        // on page 5 are rejected and subsequently trained via the reject
        // table.
        const size_t page5_idx =
            static_cast<size_t>((block(5, 0) >> cfg.logPageSize) % 4096ULL);
        const size_t pc5_idx =
            static_cast<size_t>((defaultPc + 0x50ULL) % 1024ULL);
        engine.setWeightForTest(2, page5_idx, -16);
        engine.setWeightForTest(6, pc5_idx, -16);

        const uint64_t total_emitted = drive_workload(engine, cfg);
        const Engine::Counters &c = engine.counters();

        EXPECT_EQ(c.candidates, c.acceptedHigh + c.acceptedLow + c.rejected);
        EXPECT_EQ(c.acceptedLow, 0u);
        EXPECT_EQ(c.issued, total_emitted);
        EXPECT_EQ(c.acceptedHigh,
                  c.issued + c.redundantInFilter + c.redundantInCache +
                      c.overBudget + c.blockedByQueueOrMshr + c.pageCrossings);

        EXPECT_GT(c.candidates, 0u);
        EXPECT_GT(c.acceptedHigh, 0u);
        EXPECT_GT(c.rejected, 0u);
        EXPECT_GT(c.issued, 0u);
        EXPECT_GT(c.redundantInFilter, 0u);
        EXPECT_GT(c.redundantInCache, 0u);
        EXPECT_GT(c.overBudget, 0u);
        EXPECT_GT(c.blockedByQueueOrMshr, 0u);
        EXPECT_GT(c.pageCrossings, 0u);
        EXPECT_GT(c.historySeeds, 0u);
        EXPECT_GT(c.trainedUseful, 0u);
        EXPECT_GT(c.trainedUseless, 0u);
        EXPECT_GT(c.trainedRejected, 0u);
        EXPECT_LE(c.trainedUseful + c.trainedUseless, c.issued);
    }

    // Subtest B: Default dual-threshold configuration (-5 / -15) exercising
    // all three classification buckets (acceptedHigh, acceptedLow, rejected).
    {
        EngineConfig cfg;
        cfg.maxCandidates = 1000;
        cfg.queueSize = 8;
        Engine engine(cfg);

        const size_t page4_idx =
            static_cast<size_t>((block(4, 0) >> cfg.logPageSize) % 4096ULL);
        const size_t page5_idx =
            static_cast<size_t>((block(5, 0) >> cfg.logPageSize) % 4096ULL);
        const size_t pc5_idx =
            static_cast<size_t>((defaultPc + 0x50ULL) % 1024ULL);
        engine.setWeightForTest(2, page4_idx, -10);
        engine.setWeightForTest(2, page5_idx, -16);
        engine.setWeightForTest(6, pc5_idx, -16);

        const uint64_t total_emitted = drive_workload(engine, cfg);
        const Engine::Counters &c = engine.counters();

        EXPECT_EQ(c.candidates, c.acceptedHigh + c.acceptedLow + c.rejected);
        EXPECT_EQ(c.issued, total_emitted);
        EXPECT_GT(c.acceptedHigh, 0u);
        EXPECT_GT(c.acceptedLow, 0u);
        EXPECT_GT(c.rejected, 0u);
        EXPECT_LE(c.trainedUseful + c.trainedUseless, c.issued);

        const uint64_t in_page_dispositions =
            c.issued + c.redundantInFilter + c.redundantInCache +
            c.overBudget + c.blockedByQueueOrMshr;
        EXPECT_LE(in_page_dispositions, c.acceptedHigh);
        EXPECT_LE(c.acceptedHigh, in_page_dispositions + c.pageCrossings);
        EXPECT_LE(in_page_dispositions + c.pageCrossings,
                  c.acceptedHigh + c.acceptedLow);
    }

    // Subtest C: Small maxCandidates (2) stops mid-way through a 4-way set
    // without dropping evaluated candidates, and preserves exact accounting.
    {
        EngineConfig cfg;
        cfg.maxCandidates = 2;
        cfg.thresholdLow = cfg.thresholdHigh;
        cfg.queueSize = 8;
        Engine engine(cfg);
        uint64_t next_page = 0;

        // Train all 4 ways of pat[1] with deltas +1, +2, +3, +4 (2 obs each).
        for (int32_t d = 1; d <= 4; d++) {
            feedPatternForSig1(engine, next_page, d, /*suppress_issue=*/true);
            feedPatternForSig1(engine, next_page, d, /*suppress_issue=*/true);
        }

        const uint64_t p = next_page++;
        engine.operate(block(p, 0), defaultPc);
        const auto before = engine.counters();
        const OperateResult res = engine.operate(block(p, 1), defaultPc);
        const auto after = engine.counters();

        EXPECT_EQ(after.candidates - before.candidates, 2u);
        EXPECT_EQ(res.prefetches,
                  (std::vector<Addr>{block(p, 2), block(p, 3)}));
        EXPECT_EQ(res.lookaheadDepth, 1u);

        Engine workload_engine(cfg);
        const uint64_t total_emitted = drive_workload(workload_engine, cfg);
        const Engine::Counters &c = workload_engine.counters();
        EXPECT_EQ(c.candidates, c.acceptedHigh + c.acceptedLow + c.rejected);
        EXPECT_EQ(c.issued, total_emitted);
        EXPECT_EQ(c.acceptedHigh,
                  c.issued + c.redundantInFilter + c.redundantInCache +
                      c.overBudget + c.blockedByQueueOrMshr + c.pageCrossings);
        EXPECT_LE(c.trainedUseful + c.trainedUseless, c.issued);
    }

    // Subtest D: Alternating +1 / -1 ping-pong signature cycle terminates
    // within maxCandidates while preserving exact accounting.
    {
        EngineConfig cfg;
        cfg.maxCandidates = 10;
        cfg.thresholdLow = cfg.thresholdHigh;
        cfg.patternCounterBits = 7;
        Engine engine(cfg);

        for (unsigned i = 0; i < 40; i++) {
            engine.operate(block(0, 10), defaultPc);
            engine.operate(block(0, 11), defaultPc);
        }

        engine.operate(block(1, 10), defaultPc);
        engine.operate(block(1, 11), defaultPc);
        engine.operate(block(1, 10), defaultPc);
        engine.operate(block(1, 11), defaultPc);
        engine.operate(block(1, 10), defaultPc);

        const auto before = engine.counters();
        const OperateResult ping_res = engine.operate(block(1, 11), defaultPc);
        const auto after = engine.counters();

        EXPECT_LE(ping_res.lookaheadDepth, cfg.maxCandidates);
        EXPECT_LE(after.candidates - before.candidates, cfg.maxCandidates);

        const Engine::Counters &c = engine.counters();
        EXPECT_EQ(c.candidates, c.acceptedHigh + c.acceptedLow + c.rejected);
        EXPECT_EQ(c.acceptedHigh,
                  c.issued + c.redundantInFilter + c.redundantInCache +
                      c.overBudget + c.blockedByQueueOrMshr + c.pageCrossings);
        EXPECT_LE(c.trainedUseful + c.trainedUseless, c.issued);
    }
}

TEST(SignaturePathPPFEngineTest,
     FilterTableTagZeroEmptySlotAndRecordRejectGuard)
{
    // Part A: observeDemand() on an empty prefetch-table slot whose tag is 0
    //         sets useful = true without incrementing pfUseful/trainedUseful,
    //         still falls through to train on rejTable, and then causes
    //         inPrefetchTable() to block future recordReject() calls.
    {
        EngineConfig cfg;
        cfg.signatureTableEntries = 2;
        uint64_t next_page = 0;
        Engine engine = makePrimedStride1Engine(cfg, next_page);

        uint64_t p_tag0 = next_page;
        size_t target_idx = 0;
        while (true) {
            size_t idx0 = 0;
            size_t idx1 = 0;
            size_t idx2 = 0;
            uint64_t tag0 = 0;
            uint64_t tag1 = 0;
            uint64_t tag2 = 0;
            engine.tableSlot(block(p_tag0, 0), cfg.prefetchTableIndexBits,
                             cfg.prefetchTableTagBits, idx0, tag0);
            engine.tableSlot(block(p_tag0, 1), cfg.prefetchTableIndexBits,
                             cfg.prefetchTableTagBits, idx1, tag1);
            engine.tableSlot(block(p_tag0, 2), cfg.prefetchTableIndexBits,
                             cfg.prefetchTableTagBits, idx2, tag2);
            if (tag2 == 0 && idx2 != idx0 && idx2 != idx1 &&
                !engine.prefetchTable()[idx2].valid &&
                !engine.prefetchTable()[idx2].useful) {
                target_idx = idx2;
                break;
            }
            p_tag0++;
        }
        next_page = p_tag0 + 1;

        const Addr pc_rej1 = 0x901000ULL;
        engine.operate(block(p_tag0, 0), defaultPc);

        Features f1{block(p_tag0, 1),
                    pc_rej1,
                    engine.pcHistoryState(),
                    1,
                    1u,
                    50u,
                    0u};
        setWeightsToSum(engine, f1, -16);
        EXPECT_TRUE(
            engine.operate(block(p_tag0, 1), pc_rej1).prefetches.empty());
        ASSERT_TRUE(inRejectTable(engine, cfg, block(p_tag0, 2)));
        ASSERT_FALSE(engine.prefetchTable()[target_idx].valid);
        ASSERT_FALSE(engine.prefetchTable()[target_idx].useful);

        // Demanding block(p_tag0, 2) hits e.tag == 0 on the !valid slot:
        // marks useful = true without useful training, and falls through to
        // train positively from rejTable.
        engine.operate(block(p_tag0, 2), pc_rej1);
        EXPECT_FALSE(engine.prefetchTable()[target_idx].valid);
        EXPECT_TRUE(engine.prefetchTable()[target_idx].useful);
        EXPECT_EQ(engine.accuracyUseful(), 0u);
        EXPECT_EQ(engine.counters().trainedUseful, 0u);
        EXPECT_EQ(engine.counters().trainedRejected, 1u);
        EXPECT_FALSE(inRejectTable(engine, cfg, block(p_tag0, 2)));
        EXPECT_TRUE(engine.inPrefetchTable(block(p_tag0, 2)));

        // Evict p_tag0 from the 2-entry ST and re-trigger a rejected candidate
        // for block(p_tag0, 2): inPrefetchTable() is now true (via useful),
        // blocking recordReject().
        engine.operate(block(next_page++, 0), defaultPc);
        engine.operate(block(next_page++, 0), defaultPc);
        engine.operate(block(p_tag0, 0), defaultPc);

        const Addr pc_rej2 = 0x902000ULL;
        // pat[1] was updated to (2, 3 -> local_conf = 66) by block(p_tag0, 2).
        Features f2{block(p_tag0, 1),
                    pc_rej2,
                    engine.pcHistoryState(),
                    1,
                    1u,
                    66u,
                    0u};
        setWeightsToSum(engine, f2, -16);
        const uint64_t rej_before = engine.counters().rejected;
        EXPECT_TRUE(
            engine.operate(block(p_tag0, 1), pc_rej2).prefetches.empty());
        EXPECT_EQ(engine.counters().rejected, rej_before + 1u);
        EXPECT_FALSE(inRejectTable(engine, cfg, block(p_tag0, 2)));
    }

    // Part B: A valid prefetch-table entry blocks recordReject() when the
    //         same target address is later rejected.
    {
        EngineConfig cfg;
        cfg.signatureTableEntries = 2;
        uint64_t next_page = 0;
        Engine engine = makePrimedStride1Engine(cfg, next_page);

        const uint64_t p = next_page++;
        engine.operate(block(p, 0), defaultPc);
        ASSERT_EQ(engine.operate(block(p, 1), defaultPc).prefetches,
                  std::vector<Addr>{block(p, 2)});
        ASSERT_TRUE(engine.inPrefetchTable(block(p, 2)));

        // Evict p from the 2-entry ST so block(p, 0) -> block(p, 1) re-runs
        // sig = 1 with a rejecting perceptron sum.
        engine.operate(block(next_page++, 0), defaultPc);
        engine.operate(block(next_page++, 0), defaultPc);
        engine.operate(block(p, 0), defaultPc);

        const Addr pc_rej = 0x903000ULL;
        Features f{block(p, 1), pc_rej, engine.pcHistoryState(), 1, 1u,
                   50u,         0u};
        setWeightsToSum(engine, f, -16);
        const uint64_t rej_before = engine.counters().rejected;
        EXPECT_TRUE(engine.operate(block(p, 1), pc_rej).prefetches.empty());
        EXPECT_EQ(engine.counters().rejected, rej_before + 1u);
        EXPECT_TRUE(engine.inPrefetchTable(block(p, 2)));
        EXPECT_FALSE(inRejectTable(engine, cfg, block(p, 2)));
    }
}

TEST(SignaturePathPPFEngineTest,
     NegativePageCrossingPageZeroUnderflowAndHighBit63Address)
{
    const EngineConfig cfg;
    const RedundancyQuery empty_query;

    auto make_neg3_engine = [&]() {
        Engine engine(cfg);
        // Start at page 1 (partial tag 1, avoiding tag 0 alias with physical
        // page 0) and prime (sig = encodeDelta(-3) = 67, delta = -3) twice.
        for (uint64_t p = 1; p <= 2; p++) {
            engine.operate(block(p, 10), defaultPc, true, 0, empty_query);
            engine.operate(block(p, 7), defaultPc, true, 0, empty_query);
            engine.operate(block(p, 4), defaultPc, true, 0, empty_query);
        }
        return engine;
    };

    // Part A: Negative page crossing (offset 1 + delta -3 -> GHR offset 62)
    //         and GHR bootstrap on a fresh page at offset 62.
    {
        Engine engine = make_neg3_engine();
        engine.operate(block(5, 4), defaultPc);
        const OperateResult res = engine.operate(block(5, 1), defaultPc);
        EXPECT_TRUE(res.prefetches.empty());
        EXPECT_EQ(engine.counters().pageCrossings, 1u);
        EXPECT_TRUE(engine.historyRegister()[0].valid);
        EXPECT_EQ(engine.historyRegister()[0].offset, 62u);
        EXPECT_EQ(engine.historyRegister()[0].delta, -3);
        EXPECT_EQ(engine.historyRegister()[0].sig, 67u);
        EXPECT_EQ(engine.historyRegister()[0].confidence, 50u);

        engine.operate(block(6, 62), defaultPc);
        EXPECT_EQ(engine.counters().historySeeds, 1u);
    }

    // Part B: Physical page 0 underflow (addr = 0x40, delta = -3) must report
    //         in_page == false and record GHR offset 62 without wrapping.
    {
        Engine engine = make_neg3_engine();
        engine.operate(Addr{0x100}, defaultPc);
        const OperateResult res = engine.operate(Addr{0x40}, defaultPc);
        EXPECT_TRUE(res.prefetches.empty());
        EXPECT_EQ(engine.counters().pageCrossings, 1u);
        EXPECT_TRUE(engine.historyRegister()[0].valid);
        EXPECT_EQ(engine.historyRegister()[0].offset, 62u);
        EXPECT_EQ(engine.historyRegister()[0].delta, -3);
    }

    // Part C: High bit-63 address (0xFFFFFFFFFFFFF000ULL) generates valid
    //         in-page prefetches and detects top-of-address-space crossing
    //         without signed overflow or wraparound.
    {
        uint64_t next_page = 0;
        Engine engine = makePrimedStride1Engine(cfg, next_page);
        constexpr Addr high_page = 0xFFFFFFFFFFFFF000ULL;

        engine.operate(high_page + (0ULL << 6), defaultPc);
        const OperateResult in_page_res =
            engine.operate(high_page + (1ULL << 6), defaultPc);
        EXPECT_EQ(in_page_res.prefetches,
                  std::vector<Addr>{high_page + (2ULL << 6)});

        // Fresh engine for top-of-page crossing at offset 63 + 1 -> offset 0.
        uint64_t next_page2 = 0;
        Engine cross_engine = makePrimedStride1Engine(cfg, next_page2);
        cross_engine.operate(high_page + (62ULL << 6), defaultPc);
        const OperateResult cross_res =
            cross_engine.operate(high_page + (63ULL << 6), defaultPc);
        EXPECT_TRUE(cross_res.prefetches.empty());
        EXPECT_EQ(cross_engine.counters().pageCrossings, 1u);
        EXPECT_TRUE(cross_engine.historyRegister()[0].valid);
        EXPECT_EQ(cross_engine.historyRegister()[0].offset, 0u);
        EXPECT_EQ(cross_engine.historyRegister()[0].delta, 1);
    }
}

TEST(SignaturePathPPFEngineTest,
     EvictionUsefulEntryRejectClearTaglessAliasingAndAlignment)
{
    const EngineConfig cfg;

    // Part A: Evicting an already-useful prefetch-table entry clears the slot
    //         without decrementing pfUseful, incrementing trainedUseless, or
    //         changing perceptron weights.
    {
        uint64_t next_page = 0;
        Engine engine = makePrimedStride1Engine(cfg, next_page);
        const uint64_t p = next_page++;
        engine.operate(block(p, 0), defaultPc);
        ASSERT_EQ(engine.operate(block(p, 1), defaultPc).prefetches,
                  std::vector<Addr>{block(p, 2)});

        const FilterEntry *entry = nullptr;
        ASSERT_TRUE(lookupPrefetchEntry(engine, cfg, block(p, 2), &entry));
        const auto indices = engine.featureIndices(entry->features);

        engine.operate(block(p, 2), defaultPc);
        ASSERT_EQ(engine.accuracyUseful(), 1u);
        ASSERT_EQ(engine.counters().trainedUseful, 1u);

        engine.notifyEvict(block(p, 2));
        EXPECT_EQ(engine.accuracyUseful(), 1u);
        EXPECT_EQ(engine.counters().trainedUseless, 0u);
        EXPECT_FALSE(engine.inPrefetchTable(block(p, 2)));
        EXPECT_FALSE(entry->valid);
        EXPECT_FALSE(entry->useful);
        EXPECT_EQ(entry->tag, 0u);
        for (unsigned i = 0; i < Engine::NumFeatures; i++) {
            EXPECT_EQ(engine.weight(i, indices[i]), 1);
        }
    }

    // Part B: notifyEvict() clears the reject-table entry so a subsequent
    //         demand does not trigger trainedRejected.
    {
        uint64_t next_page = 0;
        Engine engine = makePrimedStride1Engine(cfg, next_page);
        const uint64_t p = next_page++;
        const Addr pc_rej = 0x910000ULL;
        engine.operate(block(p, 0), defaultPc);

        Features f{block(p, 1), pc_rej, engine.pcHistoryState(), 1, 1u,
                   50u,         0u};
        setWeightsToSum(engine, f, -16);
        EXPECT_TRUE(engine.operate(block(p, 1), pc_rej).prefetches.empty());
        ASSERT_TRUE(inRejectTable(engine, cfg, block(p, 2)));

        engine.notifyEvict(block(p, 2));
        EXPECT_FALSE(inRejectTable(engine, cfg, block(p, 2)));

        engine.operate(block(p, 2), pc_rej);
        EXPECT_EQ(engine.counters().trainedRejected, 0u);
    }

    // Part C: Tagless eviction aliasing: evicting a distinct address sharing
    //         the same prefetch-table index (but different tag) triggers
    //         useless training and clears the slot.
    {
        uint64_t next_page = 0;
        Engine engine = makePrimedStride1Engine(cfg, next_page);
        const uint64_t p = next_page++;
        engine.operate(block(p, 0), defaultPc);
        ASSERT_EQ(engine.operate(block(p, 1), defaultPc).prefetches,
                  std::vector<Addr>{block(p, 2)});

        size_t target_idx = 0;
        uint64_t target_tag = 0;
        engine.tableSlot(block(p, 2), cfg.prefetchTableIndexBits,
                         cfg.prefetchTableTagBits, target_idx, target_tag);

        Addr alias_addr = 0;
        for (uint64_t cand_p = next_page;; cand_p++) {
            const Addr cand = block(cand_p, 0);
            size_t idx = 0;
            uint64_t tag = 0;
            engine.tableSlot(cand, cfg.prefetchTableIndexBits,
                             cfg.prefetchTableTagBits, idx, tag);
            if (idx == target_idx && tag != target_tag) {
                alias_addr = cand;
                break;
            }
        }

        const FilterEntry *entry = nullptr;
        ASSERT_TRUE(lookupPrefetchEntry(engine, cfg, block(p, 2), &entry));
        const auto indices = engine.featureIndices(entry->features);

        engine.notifyEvict(alias_addr);
        EXPECT_EQ(engine.counters().trainedUseless, 1u);
        EXPECT_FALSE(engine.inPrefetchTable(block(p, 2)));
        for (unsigned i = 0; i < Engine::NumFeatures; i++) {
            EXPECT_EQ(engine.weight(i, indices[i]), -1);
        }
    }

    // Part D: Unaligned eviction address is block-aligned before lookup.
    {
        uint64_t next_page = 0;
        Engine engine = makePrimedStride1Engine(cfg, next_page);
        const uint64_t p = next_page++;
        engine.operate(block(p, 0), defaultPc);
        ASSERT_EQ(engine.operate(block(p, 1), defaultPc).prefetches,
                  std::vector<Addr>{block(p, 2)});

        engine.notifyEvict(block(p, 2) + 37);
        EXPECT_EQ(engine.counters().trainedUseless, 1u);
        EXPECT_FALSE(engine.inPrefetchTable(block(p, 2)));
    }
}
