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
 * Tile-coded Q-table of one Pythia feature.
 *
 * Reproduces the DPC4 module's FeatureKnowledge (feature_knowledge.{h,cc})
 * and the hash helpers it uses (util/util.{h,cc}) for the two features of
 * the released configuration: the PC (DPC4: F_PC) and the PC with the
 * last delta of the page (DPC4: F_PC_Delta). The tile index of every
 * tiling is the Jenkins hash (hash type 2) of the 32-bit folded feature
 * XORed with a per-tiling offset, modulo the number of tiles.
 *
 * This file must stay free of gem5 SimObject, packet, request, probe and
 * statistics headers, so that it can be unit tested on its own and
 * compiled together with the DPC4 sources to check that both make the
 * same decisions.
 */

#ifndef __MEM_CACHE_PREFETCH_PYTHIA_FEATURE_KNOWLEDGE_HH__
#define __MEM_CACHE_PREFETCH_PYTHIA_FEATURE_KNOWLEDGE_HH__

#include <cstdint>
#include <vector>

namespace gem5
{

namespace prefetch
{

namespace pythia
{

struct State;

/** Robert Jenkins' 32-bit mix function (DPC4: HashZoo::jenkins()). */
uint32_t jenkinsHash(uint32_t key);

/** XOR of the two 32-bit halves (DPC4: folded_xor(value, 2)). */
uint32_t foldedXor(uint64_t value);

class FeatureKnowledge
{
  public:
    /** The features of the released configuration. */
    enum class Type
    {
        /** The PC of the access (DPC4: F_PC). */
        Pc,
        /** The PC and the last delta on the page (DPC4: F_PC_Delta). */
        PcDelta
    };

    /** Most tilings a feature may have (DPC4: FK_MAX_TILINGS). */
    static constexpr unsigned maxTilings = 32;

    /** Bits of a delta in the PC and delta feature (DPC4: DELTA_BITS). */
    static constexpr unsigned deltaBits = 7;

    /**
     * @param type The feature this table is indexed with.
     * @param alpha Learning rate.
     * @param gamma Discount factor.
     * @param num_actions Actions each tile holds a Q-value for.
     * @param num_tilings Tilings; at most maxTilings.
     * @param num_tiles Tiles per tiling.
     */
    FeatureKnowledge(Type type, float alpha, float gamma, unsigned num_actions,
                     unsigned num_tilings, unsigned num_tiles);

    /** Q-value of an action: the sum over the tilings. */
    float retrieveQ(const State &state, unsigned action) const;

    /** SARSA update of the tiles of state1 towards state2. */
    void updateQ(const State &state1, unsigned action1, int32_t reward,
                 const State &state2, unsigned action2);

    /** The tile a state falls on in one tiling. */
    unsigned tileIndex(unsigned tiling, const State &state) const;

    float getQ(unsigned tiling, unsigned tile_index, unsigned action) const;

    /** The value every Q-value starts with: 1 / (1 - gamma). */
    float
    initialQ() const
    {
        return initValue;
    }

  private:
    void setQ(unsigned tiling, unsigned tile_index, unsigned action,
              float value);

    const Type type;
    const float alpha;
    const float gamma;
    const unsigned numActions;
    const unsigned numTilings;
    const unsigned numTiles;
    const float initValue;

    /** Q-values, indexed by tiling, tile and action. */
    std::vector<float> qTable;
};

} // namespace pythia
} // namespace prefetch
} // namespace gem5

#endif // __MEM_CACHE_PREFETCH_PYTHIA_FEATURE_KNOWLEDGE_HH__
