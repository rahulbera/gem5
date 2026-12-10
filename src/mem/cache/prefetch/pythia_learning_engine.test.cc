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

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <random>

#include "mem/cache/prefetch/pythia_feature_knowledge.hh"
#include "mem/cache/prefetch/pythia_learning_engine.hh"

using namespace gem5;
using namespace gem5::prefetch::pythia;

namespace
{

// The parameters of the DPC4 module.
const float learningRate = static_cast<float>(0.006508802942367162);
const float discountFactor = static_cast<float>(0.556300959940946);
const float explorationRate = static_cast<float>(0.0018228444309622588);

uint32_t
bitsOf(float value)
{
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

State
makeState(Addr pc, int32_t delta, bool high_bandwidth = false)
{
    State state;
    state.pc = pc;
    state.delta = delta;
    state.isHighBandwidth = high_bandwidth;
    return state;
}

LearningEngine
makeEngine(float eps = 0.0f)
{
    return LearningEngine(learningRate, discountFactor, eps, 15, 200, {3, 3},
                          {128, 128});
}

} // anonymous namespace

// The values below were taken from the DPC4 sources, built with GCC.

TEST(PythiaHashTest, Jenkins)
{
    EXPECT_EQ(jenkinsHash(0), 0u);
    EXPECT_EQ(jenkinsHash(1), 0xaf227bb7u);
    EXPECT_EQ(jenkinsHash(0xdeadbeef), 0x688cd63eu);
    EXPECT_EQ(jenkinsHash(0xffffffff), 0x047d84dfu);
}

TEST(PythiaHashTest, FoldedXor)
{
    EXPECT_EQ(foldedXor(0x123456789abcdef0ull), 0x88888888u);
    EXPECT_EQ(foldedXor(0xffffffffull), 0xffffffffu);
    EXPECT_EQ(foldedXor(0xffffffffffffffffull), 0u);
}

TEST(PythiaFeatureKnowledgeTest, TileIndices)
{
    const FeatureKnowledge pc(FeatureKnowledge::Type::Pc, learningRate,
                              discountFactor, 15, 3, 128);
    const FeatureKnowledge pc_delta(FeatureKnowledge::Type::PcDelta,
                                    learningRate, discountFactor, 15, 3, 128);

    struct Case
    {
        Addr pc;
        int32_t delta;
        unsigned pcTiles[3];
        unsigned pcDeltaTiles[3];
    };
    const Case cases[] = {
        {0x401a2c, 0, {27, 112, 96}, {72, 21, 34}},
        {0x401a2c, 1, {27, 112, 96}, {62, 80, 87}},
        {0x401a2c, -1, {27, 112, 96}, {31, 30, 121}},
        {0x401a2c, 63, {27, 112, 96}, {87, 22, 7}},
        {0x401a2c, -63, {27, 112, 96}, {52, 17, 95}},
        {0x7fff12345678ull, 5, {10, 64, 118}, {73, 114, 25}},
        {0xffffffffffffffffull, -7, {21, 42, 72}, {28, 7, 3}},
        {0, 0, {21, 42, 72}, {21, 42, 72}},
    };
    for (const Case &c : cases) {
        const State state = makeState(c.pc, c.delta);
        for (unsigned tiling = 0; tiling < 3; tiling++) {
            EXPECT_EQ(pc.tileIndex(tiling, state), c.pcTiles[tiling])
                << "pc " << std::hex << c.pc << " delta " << c.delta;
            EXPECT_EQ(pc_delta.tileIndex(tiling, state),
                      c.pcDeltaTiles[tiling])
                << "pc " << std::hex << c.pc << " delta " << c.delta;
        }
    }
}

TEST(PythiaFeatureKnowledgeTest, InitialQ)
{
    const FeatureKnowledge feature(FeatureKnowledge::Type::PcDelta,
                                   learningRate, discountFactor, 15, 3, 128);
    // 1 / (1 - discountFactor), in floats.
    EXPECT_EQ(bitsOf(feature.initialQ()), 0x40103deeu);
    for (unsigned tiling = 0; tiling < 3; tiling++) {
        for (unsigned tile = 0; tile < 128; tile++) {
            for (unsigned action = 0; action < 15; action++) {
                ASSERT_EQ(feature.getQ(tiling, tile, action),
                          feature.initialQ());
            }
        }
    }

    // The sum over the tilings, left to right.
    const State state = makeState(0x401a2c, 1);
    const float q = feature.initialQ();
    EXPECT_EQ(feature.retrieveQ(state, 4), ((0.0f + q) + q) + q);
    EXPECT_EQ(bitsOf(feature.retrieveQ(state, 4)), 0x40d85ce5u);
}

TEST(PythiaFeatureKnowledgeTest, RetrieveQSumsTheTilingsInOrder)
{
    FeatureKnowledge feature(FeatureKnowledge::Type::PcDelta, learningRate,
                             discountFactor, 15, 3, 128);
    // Updates of many states leave different values in the tilings of a
    // state, so that the order of the float sum shows in its bits.
    for (unsigned i = 0; i < 600; i++) {
        const State state1 = makeState(0x401000 + 4 * (i % 23),
                                       static_cast<int32_t>(i % 9) - 4);
        const State state2 = makeState(0x401000 + 4 * ((i * 7) % 23),
                                       static_cast<int32_t>((i * 5) % 9) - 4);
        feature.updateQ(state1, i % 15, static_cast<int32_t>(i % 41) - 20,
                        state2, (i * 3) % 15);
    }

    unsigned different_sums = 0;
    for (unsigned pc = 0; pc < 23; pc++) {
        for (int32_t delta = -4; delta <= 4; delta++) {
            const State state = makeState(0x401000 + 4 * pc, delta);
            for (unsigned action = 0; action < 15; action++) {
                float sum = 0.0f;
                for (unsigned tiling = 0; tiling < 3; tiling++) {
                    sum += feature.getQ(
                        tiling, feature.tileIndex(tiling, state), action);
                }
                ASSERT_EQ(bitsOf(feature.retrieveQ(state, action)),
                          bitsOf(sum));
                float reversed = 0.0f;
                for (unsigned tiling = 3; tiling-- > 0;) {
                    reversed += feature.getQ(
                        tiling, feature.tileIndex(tiling, state), action);
                }
                different_sums += bitsOf(reversed) != bitsOf(sum);
            }
        }
    }
    // The test can tell the order, or it checks nothing.
    EXPECT_GT(different_sums, 0u);
}

TEST(PythiaFeatureKnowledgeTest, UpdateQ)
{
    FeatureKnowledge feature(FeatureKnowledge::Type::PcDelta, learningRate,
                             discountFactor, 15, 3, 128);
    const State state1 = makeState(0x401a2c, 1);
    const State state2 = makeState(0x401a2c, 2);

    feature.updateQ(state1, 3, 20, state2, 5);
    EXPECT_EQ(bitsOf(feature.retrieveQ(state1, 3)), 0x40e43c24u);
    // Only the tiles of the first state and action change.
    const unsigned tiles[3] = {62, 80, 87};
    for (unsigned tiling = 0; tiling < 3; tiling++) {
        EXPECT_EQ(feature.tileIndex(tiling, state1), tiles[tiling]);
        EXPECT_EQ(bitsOf(feature.getQ(tiling, tiles[tiling], 3)), 0x40182818u);
    }
    EXPECT_EQ(bitsOf(feature.retrieveQ(state1, 4)), 0x40d85ce5u);

    // Both states in the update fall on the same tiles of the tables.
    feature.updateQ(state1, 3, -8, state1, 3);
    EXPECT_EQ(bitsOf(feature.retrieveQ(state1, 3)), 0x40de93b8u);
}

TEST(PythiaExplorationRandomTest, GoldenStream)
{
    // Decisions (counting from 1) of the DPC4 module with the released
    // explorationRate and seed that explore, and the random action they pick.
    struct Explore
    {
        unsigned long decision;
        unsigned action;
    };
    const Explore expected[] = {{1125, 10}, {1644, 0}, {1780, 10}, {2322, 11},
                                {3260, 1},  {3464, 3}, {4005, 3},  {4283, 1}};

    ExplorationRandom random(200);
    size_t next = 0;
    for (unsigned long decision = 1; next < std::size(expected); decision++) {
        ASSERT_LE(decision, 5000ul);
        if (random.drawExplore(static_cast<double>(explorationRate))) {
            ASSERT_EQ(decision, expected[next].decision);
            ASSERT_EQ(random.drawAction(15), expected[next].action);
            next++;
        }
    }
}

TEST(PythiaExplorationRandomTest, EngineSeed)
{
    ExplorationRandom random(200);
    EXPECT_EQ(random.getEngine(), std::minstd_rand0(200));
}

#ifdef __GLIBCXX__
// The replica must draw what libstdc++ draws.
TEST(PythiaExplorationRandomTest, MatchesLibstdcxx)
{
    for (const double probability :
         {static_cast<double>(explorationRate), 0.3, 0.0, 1.0}) {
        std::minstd_rand0 engine(200);
        std::bernoulli_distribution explore(probability);
        std::uniform_int_distribution<int> pick(0, 14);

        ExplorationRandom random(200);
        for (unsigned long decision = 0; decision < 200000; decision++) {
            const bool explored = explore(engine);
            ASSERT_EQ(random.drawExplore(probability), explored)
                << "decision " << decision;
            if (explored) {
                ASSERT_EQ(static_cast<int>(random.drawAction(15)),
                          pick(engine))
                    << "decision " << decision;
            }
        }
        EXPECT_EQ(random.getEngine(), engine);
    }
}
#endif

TEST(PythiaLearningEngineTest, ExploitsTheFirstActionWhenTied)
{
    LearningEngine engine = makeEngine();
    for (bool high_bandwidth : {false, true}) {
        const State state = makeState(0x401a2c, 0, high_bandwidth);
        EXPECT_EQ(engine.chooseAction(state), 0u);
    }
    EXPECT_EQ(engine.counters().explored, 0u);
    EXPECT_EQ(engine.counters().exploited, 2u);
    // Q-values are positive, so nothing fell back.
    EXPECT_EQ(engine.counters().fallbacks, 0u);
}

TEST(PythiaLearningEngineTest, ExploresWithEpsilonOne)
{
    LearningEngine engine = makeEngine(1.0f);
    const State state = makeState(0x401a2c, 0);
    for (unsigned i = 0; i < 100; i++) {
        EXPECT_LT(engine.chooseAction(state), 15u);
    }
    EXPECT_EQ(engine.counters().explored, 100u);
    EXPECT_EQ(engine.counters().exploited, 0u);
}

TEST(PythiaLearningEngineTest, BandwidthFallback)
{
    LearningEngine engine = makeEngine();
    const State low = makeState(0x401a2c, 0, false);
    const State high = makeState(0x401a2c, 0, true);

    // Drive every Q-value negative, those of action 3 the least.
    for (unsigned action = 0; action < 15; action++) {
        engine.learn(low, action, -1000, low, action);
    }
    engine.learn(low, 3, 500, low, 3);

    EXPECT_EQ(engine.consultQ(low, 0), -12.7845955f);
    EXPECT_EQ(engine.consultQ(low, 3), -2.98446965f);

    float max_q = 1.0f;
    // At low bandwidth the maximum starts at zero and none is positive.
    EXPECT_EQ(engine.getMaxAction(low, max_q), 0u);
    EXPECT_EQ(max_q, 0.0f);
    EXPECT_EQ(engine.counters().fallbacks, 1u);
    // At high bandwidth it is a plain argmax.
    EXPECT_EQ(engine.getMaxAction(high, max_q), 3u);
    EXPECT_EQ(max_q, -2.98446965f);
    EXPECT_EQ(engine.counters().fallbacks, 1u);
}

TEST(PythiaLearningEngineTest, MaxPooling)
{
    LearningEngine engine = makeEngine();
    // The two features index their tables differently: raising the
    // Q-value of an action for one state also raises it for another
    // state that shares a tile of only one feature.
    const State trained = makeState(0x401a2c, 1);
    const State same_pc = makeState(0x401a2c, 2);
    for (unsigned i = 0; i < 20; i++) {
        engine.learn(trained, 4, 20, trained, 4);
    }
    const float pc_q = engine.feature(0).retrieveQ(same_pc, 4);
    const float pc_delta_q = engine.feature(1).retrieveQ(same_pc, 4);
    EXPECT_GT(pc_q, pc_delta_q);
    EXPECT_EQ(engine.consultQ(same_pc, 4), pc_q);
}
