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

#include "mem/cache/prefetch/pythia_feature_knowledge.hh"

#include <cassert>

#include "mem/cache/prefetch/pythia_learning_engine.hh"

namespace gem5
{

namespace prefetch
{

namespace pythia
{

namespace
{

/** XORed into the feature of each tiling so that the tilings differ. */
const uint32_t tilingOffsets[FeatureKnowledge::maxTilings] = {
    0xaca081b9, 0x666a1c67, 0xc11d6a53, 0x8e5d97c1, 0x0d1cad54, 0x874f71cb,
    0x20d2fa13, 0x73f7c4a7, 0x0b701f6c, 0x8388d86d, 0xf72ac9f2, 0xbab16d82,
    0x524ac258, 0xb5900302, 0xb48ccc72, 0x632f05bf, 0xe7111073, 0xeb602af4,
    0xf3f29ebb, 0x2a6184f2, 0x461da5da, 0x6693471d, 0x62fd0138, 0xc484efb3,
    0x81c9eeeb, 0x860f3766, 0x334faf86, 0x5e81e881, 0x14bc2195, 0xf47671a8,
    0x75414279, 0x357bc5e0};

} // anonymous namespace

// DPC4: util/util.cc HashZoo::jenkins()
uint32_t
jenkinsHash(uint32_t key)
{
    key += (key << 12);
    key ^= (key >> 22);
    key += (key << 4);
    key ^= (key >> 9);
    key += (key << 10);
    key ^= (key >> 2);
    key += (key << 7);
    key ^= (key >> 12);
    return key;
}

// DPC4: util/util.cc folded_xor() with two folds
uint32_t
foldedXor(uint64_t value)
{
    return static_cast<uint32_t>(value) ^ static_cast<uint32_t>(value >> 32);
}

// DPC4: feature_knowledge.cc FeatureKnowledge::FeatureKnowledge()
FeatureKnowledge::FeatureKnowledge(Type type, float alpha, float gamma,
                                   unsigned num_actions, unsigned num_tilings,
                                   unsigned num_tiles)
    : type(type),
      alpha(alpha),
      gamma(gamma),
      numActions(num_actions),
      numTilings(num_tilings),
      numTiles(num_tiles),
      initValue(static_cast<float>(1ul) / (1 - gamma)),
      qTable(static_cast<size_t>(num_tilings) * num_tiles * num_actions,
             initValue)
{
    assert(numTilings >= 1 && numTilings <= maxTilings);
    assert(numTiles >= 1);
    assert(numActions >= 1);
}

// DPC4: feature_knowledge.cc FeatureKnowledge::getQ()
float
FeatureKnowledge::getQ(unsigned tiling, unsigned tile_index,
                       unsigned action) const
{
    assert(tiling < numTilings);
    assert(tile_index < numTiles);
    assert(action < numActions);
    return qTable[(static_cast<size_t>(tiling) * numTiles + tile_index) *
                      numActions +
                  action];
}

// DPC4: feature_knowledge.cc FeatureKnowledge::setQ()
void
FeatureKnowledge::setQ(unsigned tiling, unsigned tile_index, unsigned action,
                       float value)
{
    assert(tiling < numTilings);
    assert(tile_index < numTiles);
    assert(action < numActions);
    qTable[(static_cast<size_t>(tiling) * numTiles + tile_index) * numActions +
           action] = value;
}

// DPC4: feature_knowledge.cc FeatureKnowledge::retrieveQ()
float
FeatureKnowledge::retrieveQ(const State &state, unsigned action) const
{
    float q_value = 0.0;

    for (unsigned tiling = 0; tiling < numTilings; ++tiling) {
        const unsigned tile_index = tileIndex(tiling, state);
        q_value += getQ(tiling, tile_index, action);
    }

    return q_value;
}

// DPC4: feature_knowledge.cc FeatureKnowledge::updateQ()
void
FeatureKnowledge::updateQ(const State &state1, unsigned action1,
                          int32_t reward, const State &state2,
                          unsigned action2)
{
    for (unsigned tiling = 0; tiling < numTilings; ++tiling) {
        const unsigned tile_index1 = tileIndex(tiling, state1);
        const unsigned tile_index2 = tileIndex(tiling, state2);
        float q_sa1 = getQ(tiling, tile_index1, action1);
        const float q_sa2 = getQ(tiling, tile_index2, action2);
        /* SARSA */
        q_sa1 = q_sa1 +
                alpha * (static_cast<float>(reward) + gamma * q_sa2 - q_sa1);
        setQ(tiling, tile_index1, action1, q_sa1);
    }
}

// DPC4: feature_knowledge.cc FeatureKnowledge::get_tile_index(),
// process_PC() and process_PC_delta()
unsigned
FeatureKnowledge::tileIndex(unsigned tiling, const State &state) const
{
    assert(tiling < numTilings);

    uint32_t raw_index = 0;
    switch (type) {
        case Type::Pc:
            raw_index = foldedXor(state.pc);
            break;
        case Type::PcDelta: {
            const uint32_t unsigned_delta =
                (state.delta < 0)
                    ? (((-1) * state.delta) + (1 << (deltaBits - 1)))
                    : state.delta;
            uint64_t tmp = state.pc;
            tmp = tmp << deltaBits;
            tmp += unsigned_delta;
            raw_index = foldedXor(tmp);
            break;
        }
    }
    raw_index = raw_index ^ tilingOffsets[tiling];
    const uint32_t hashed_index = jenkinsHash(raw_index);
    return hashed_index % numTiles;
}

} // namespace pythia
} // namespace prefetch
} // namespace gem5
