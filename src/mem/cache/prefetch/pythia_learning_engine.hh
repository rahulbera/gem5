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
 * The reinforcement learning engine of Pythia.
 *
 * Reproduces the DPC4 module's LearningEngineFeaturewise
 * (learning_engine_featurewise.{h,cc}, learning_engine_base.{h,cc}) for the
 * released configuration: SARSA with an epsilon-greedy policy, one
 * tile-coded Q-table per feature (the PC and the PC with the last delta
 * of the page) and max pooling of the features' Q-values.
 *
 * This file must stay free of gem5 SimObject, packet, request, probe and
 * statistics headers, so that it can be unit tested on its own and
 * compiled together with the DPC4 sources to check that both make the
 * same decisions.
 */

#ifndef __MEM_CACHE_PREFETCH_PYTHIA_LEARNING_ENGINE_HH__
#define __MEM_CACHE_PREFETCH_PYTHIA_LEARNING_ENGINE_HH__

#include <cstdint>
#include <random>
#include <vector>

#include "base/types.hh"
#include "mem/cache/prefetch/pythia_feature_knowledge.hh"

namespace gem5
{

namespace prefetch
{

namespace pythia
{

/**
 * What the agent observes at an access (DPC4: State). Only the fields
 * the two features of the released configuration read are kept.
 */
struct State
{
    /** The PC of the access; 0 for accesses of upper-level prefetches. */
    Addr pc = 0;

    /** Block delta from the previous access to the same page. */
    int32_t delta = 0;

    /** Whether the memory bandwidth was high when the state was built. */
    bool isHighBandwidth = false;
};

/**
 * The exploration random numbers of the DPC4 module.
 *
 * The DPC4 module draws from std::default_random_engine, which is
 * std::minstd_rand0 in libstdc++, through a std::bernoulli_distribution
 * and a std::uniform_int_distribution<int>. The distributions' algorithms
 * are not fixed by the C++ standard, so those of libstdc++ are replicated
 * here and the stream does not depend on the standard library gem5 is
 * built with. gem5's own random number generators are not used, so that
 * a global reseed cannot change the stream.
 */
class ExplorationRandom
{
  public:
    explicit ExplorationRandom(uint32_t seed) : engine(seed) {}

    /**
     * Draws whether to explore: the replica of
     * std::bernoulli_distribution(probability) of libstdc++, which turns
     * two engine outputs into a double in [0, 1) and compares it with the
     * probability.
     */
    bool drawExplore(double probability);

    /**
     * Draws a random action: the replica of
     * std::uniform_int_distribution<int>(0, num_actions - 1) of libstdc++
     * for an engine range larger than the number of actions, which scales
     * an engine output down and rejects outputs past the last whole
     * multiple.
     */
    unsigned drawAction(unsigned num_actions);

    /** The state of the engine, for tests. */
    const std::minstd_rand0 &
    getEngine() const
    {
        return engine;
    }

  private:
    std::minstd_rand0 engine;
};

class LearningEngine
{
  public:
    /** The features: the PC, and the PC with the last delta of the page. */
    static constexpr unsigned numFeatures = 2;

    /** What the engine counted, for the statistics. */
    struct Counters
    {
        /** Actions chosen at random. */
        uint64_t explored = 0;
        /** Actions chosen as the best known. */
        uint64_t exploited = 0;
        /**
         * Exploitations with a best Q-value of zero when not at high
         * bandwidth, which fall back to the first action.
         */
        uint64_t fallbacks = 0;
    };

    /**
     * @param alpha Learning rate.
     * @param gamma Discount factor.
     * @param epsilon Probability of choosing a random action.
     * @param num_actions Actions the agent chooses from.
     * @param seed Seed of the exploration random numbers.
     * @param num_tilings Tilings of each feature: PC, PC and delta.
     * @param num_tiles Tiles of each tiling of each feature.
     */
    LearningEngine(float alpha, float gamma, float epsilon,
                   unsigned num_actions, uint32_t seed,
                   const std::vector<unsigned> &num_tilings,
                   const std::vector<unsigned> &num_tiles);

    /** Picks an action to take in a state: explores or exploits. */
    unsigned chooseAction(const State &state);

    /** SARSA update of the Q-tables of every feature. */
    void learn(const State &state1, unsigned action1, int32_t reward,
               const State &state2, unsigned action2);

    /**
     * The action with the largest pooled Q-value. Unless the bandwidth is
     * high, the search starts from a maximum of zero at action 0, so action
     * 0 is chosen when no Q-value is positive.
     * @param max_q The largest Q-value found.
     */
    unsigned getMaxAction(const State &state, float &max_q);

    /** Q-value of an action: the largest over the features. */
    float consultQ(const State &state, unsigned action) const;

    const Counters &
    counters() const
    {
        return stats;
    }

    /** The Q-table of one feature (0: PC, 1: PC and delta), for tests. */
    const FeatureKnowledge &
    feature(unsigned index) const
    {
        return features[index];
    }

    const ExplorationRandom &
    random() const
    {
        return explorationRandom;
    }

  private:
    /** Whether to fall back to the first action; false at high bandwidth. */
    bool doFallback(const State &state) const;

    const unsigned numActions;
    const float epsilon;

    /** The features in the order of their DPC4 feature numbers. */
    std::vector<FeatureKnowledge> features;

    ExplorationRandom explorationRandom;

    Counters stats;
};

} // namespace pythia
} // namespace prefetch
} // namespace gem5

#endif // __MEM_CACHE_PREFETCH_PYTHIA_LEARNING_ENGINE_HH__
