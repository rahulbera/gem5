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

#include "mem/cache/prefetch/pythia_learning_engine.hh"

#include <cassert>
#include <cmath>

namespace gem5
{

namespace prefetch
{

namespace pythia
{

// DPC4: learning_engine_featurewise.cc chooseAction(), the
// std::bernoulli_distribution draw (libstdc++)
bool
ExplorationRandom::drawExplore(double probability)
{
    // generate_canonical<double, 53> takes two outputs of the engine: the
    // first is the low part, the second the high part, scaled by the
    // size of the engine's range.
    constexpr uint64_t range =
        std::minstd_rand0::max() - std::minstd_rand0::min() + 1;
    const uint64_t low = engine() - std::minstd_rand0::min();
    const uint64_t high = engine() - std::minstd_rand0::min();
    const double sum =
        static_cast<double>(low) + static_cast<double>(high * range);
    double canonical = sum / static_cast<double>(range * range);
    if (canonical >= 1.0) {
        canonical = std::nextafter(1.0, 0.0);
    }
    return canonical < probability;
}

// DPC4: learning_engine_featurewise.cc chooseAction(), the
// std::uniform_int_distribution<int> draw (libstdc++)
unsigned
ExplorationRandom::drawAction(unsigned num_actions)
{
    constexpr uint64_t engine_range =
        std::minstd_rand0::max() - std::minstd_rand0::min();
    assert(num_actions >= 1 && num_actions <= engine_range);
    const uint64_t count = num_actions;
    const uint64_t scaling = engine_range / count;
    const uint64_t past = count * scaling;
    uint64_t draw;
    do {
        draw = engine() - std::minstd_rand0::min();
    } while (draw >= past);
    return static_cast<unsigned>(draw / scaling);
}

// DPC4: learning_engine_featurewise.cc
// LearningEngineFeaturewise::LearningEngineFeaturewise()
LearningEngine::LearningEngine(float alpha, float gamma, float epsilon,
                               unsigned num_actions, uint32_t seed,
                               const std::vector<unsigned> &num_tilings,
                               const std::vector<unsigned> &num_tiles)
    : numActions(num_actions), epsilon(epsilon), explorationRandom(seed)
{
    assert(num_tilings.size() == numFeatures);
    assert(num_tiles.size() == numFeatures);

    features.reserve(numFeatures);
    features.emplace_back(FeatureKnowledge::Type::Pc, alpha, gamma,
                          num_actions, num_tilings[0], num_tiles[0]);
    features.emplace_back(FeatureKnowledge::Type::PcDelta, alpha, gamma,
                          num_actions, num_tilings[1], num_tiles[1]);
}

// DPC4: learning_engine_featurewise.cc
// LearningEngineFeaturewise::chooseAction()
unsigned
LearningEngine::chooseAction(const State &state)
{
    unsigned action = 0;

    if (explorationRandom.drawExplore(static_cast<double>(epsilon))) {
        action = explorationRandom.drawAction(numActions);
        stats.explored++;
    } else {
        float max_q = 0.0;
        action = getMaxAction(state, max_q);
        stats.exploited++;
    }

    return action;
}

// DPC4: learning_engine_featurewise.cc LearningEngineFeaturewise::learn()
void
LearningEngine::learn(const State &state1, unsigned action1, int32_t reward,
                      const State &state2, unsigned action2)
{
    for (FeatureKnowledge &feature : features) {
        feature.updateQ(state1, action1, reward, state2, action2);
    }
}

// DPC4: learning_engine_featurewise.cc
// LearningEngineFeaturewise::getMaxAction()
unsigned
LearningEngine::getMaxAction(const State &state, float &max_q)
{
    float max_q_value = 0.0, q_value = 0.0;
    unsigned selected_action = 0, init_index = 0;

    const bool fallback = doFallback(state);

    if (!fallback) {
        max_q_value = consultQ(state, 0);
        init_index = 1;
    }

    for (unsigned action = init_index; action < numActions; ++action) {
        q_value = consultQ(state, action);
        if (q_value > max_q_value) {
            max_q_value = q_value;
            selected_action = action;
        }
    }
    if (fallback && max_q_value == 0.0) {
        stats.fallbacks++;
    }

    max_q = max_q_value;
    return selected_action;
}

// DPC4: learning_engine_featurewise.cc LearningEngineFeaturewise::consultQ()
// with max pooling (le_featurewise_pooling_type 2)
float
LearningEngine::consultQ(const State &state, unsigned action) const
{
    assert(action < numActions);
    float q_value = 0.0;
    float max = -1000000000.0;

    /* pool Q-value across all feature tables */
    for (const FeatureKnowledge &feature : features) {
        const float tmp = feature.retrieveQ(state, action);
        if (tmp >= max) {
            max = tmp;
            q_value = tmp;
        }
    }
    return q_value;
}

// DPC4: learning_engine_featurewise.cc
// LearningEngineFeaturewise::do_fallback()
bool
LearningEngine::doFallback(const State &state) const
{
    return !state.isHighBandwidth;
}

} // namespace pythia
} // namespace prefetch
} // namespace gem5
