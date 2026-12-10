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

#include "mem/cache/prefetch/pythia_agent.hh"

#include <algorithm>
#include <cassert>
#include <utility>

namespace gem5
{

namespace prefetch
{

namespace pythia
{

// DPC4: pythia_helper.cc Scooby_STEntry::update()
void
SignatureTableEntry::update(unsigned offset)
{
    /* insert deltas */
    lastDelta =
        static_cast<int32_t>(offset) - static_cast<int32_t>(lastOffset);

    /* insert offset */
    lastOffset = offset;
}

// DPC4: pythia_helper.cc Scooby_STEntry::track_prefetch()
void
SignatureTableEntry::trackPrefetch(unsigned pred_offset, int32_t action,
                                   unsigned action_tracker_size)
{
    if (!predictedOffsets[pred_offset]) {
        predictedOffsets[pred_offset] = true;

        insertActionTracker(action, action_tracker_size);
    }
}

// DPC4: pythia_helper.cc Scooby_STEntry::insert_action_tracker()
void
SignatureTableEntry::insertActionTracker(int32_t action,
                                         unsigned action_tracker_size)
{
    auto it = std::find_if(actionTracker.begin(), actionTracker.end(),
                           [action](const ActionTrackerEntry &entry) {
                               return entry.action == action;
                           });
    if (it != actionTracker.end()) {
        it->confidence++;
        /* maintain the recency order */
        const ActionTrackerEntry entry = *it;
        actionTracker.erase(it);
        actionTracker.push_back(entry);
    } else {
        if (actionTracker.size() >= action_tracker_size) {
            actionTracker.pop_front();
        }
        actionTracker.push_back({action, 0});
    }
}

// DPC4: pythia_helper.cc Scooby_STEntry::search_action_tracker()
bool
SignatureTableEntry::searchActionTracker(int32_t action, int32_t &conf) const
{
    conf = 0;
    auto it = std::find_if(actionTracker.begin(), actionTracker.end(),
                           [action](const ActionTrackerEntry &entry) {
                               return entry.action == action;
                           });
    if (it != actionTracker.end()) {
        conf = it->confidence;
        return true;
    } else {
        return false;
    }
}

// DPC4: pythia.cc pythia::prefetcher_initialize() and
// pythia_aux.cc pythia::init_knobs()
Agent::Agent(const AgentConfig &config)
    : config(config),
      engine(config.alpha, config.gamma, config.epsilon,
             static_cast<unsigned>(config.actions.size()), config.seed,
             config.numTilings, config.numTiles)
{
    assert(!config.actions.empty());
    assert(config.signatureTableSize >= 1);
    assert(config.prefetchTrackerSize >= 1);
    assert(config.actionTrackerSize >= 1);
    assert(config.degreeThresholds.size() + 1 == config.degrees.size());
    assert(config.highBandwidthDegreeThresholds.size() + 1 ==
           config.highBandwidthDegrees.size());
    assert(std::is_sorted(config.degreeThresholds.begin(),
                          config.degreeThresholds.end()));
    assert(std::is_sorted(config.highBandwidthDegreeThresholds.begin(),
                          config.highBandwidthDegreeThresholds.end()));
    [[maybe_unused]] const auto valid_degree = [](int32_t degree) {
        return degree >= 1 &&
               degree <=
                   static_cast<int32_t>(SignatureTableEntry::blocksPerPage);
    };
    assert(std::all_of(config.degrees.begin(), config.degrees.end(),
                       valid_degree));
    assert(std::all_of(config.highBandwidthDegrees.begin(),
                       config.highBandwidthDegrees.end(), valid_degree));
    assert(config.highBandwidthLevel <= 4);
    assert((1u << (config.logPageSize - config.logBlockSize)) ==
           SignatureTableEntry::blocksPerPage);
}

// DPC4: pythia.cc pythia::prefetcher_cache_operate()
std::vector<Addr>
Agent::operate(Addr address, Addr pc)
{
    const Addr page = address >> config.logPageSize;
    const unsigned offset =
        static_cast<unsigned>(address >> config.logBlockSize) &
        (SignatureTableEntry::blocksPerPage - 1);

    std::vector<Addr> prefetches; // generated addresses to prefetch

    /* compute reward on demand */
    rewardDemand(address);

    /* per page state tracking */
    const SignatureTableEntry &entry = updateLocalState(page, offset);

    State state;
    state.pc = pc;
    state.delta = entry.lastDelta;
    state.isHighBandwidth = isHighBandwidth();
    if (state.isHighBandwidth) {
        stats.highBandwidthAccesses++;
    }

    // generate prefetch predictions
    predict(page, offset, state, prefetches);

    return prefetches;
}

// DPC4: pythia.cc pythia::prefetcher_cache_fill() and
// pythia_aux.cc pythia::register_fill()
void
Agent::registerFill(Addr address)
{
    TrackerEntry *entry = searchTracker(address);
    if (entry) {
        stats.fillsMatched++;
        entry->isFilled = true;
    }
}

void
Agent::setBandwidthLevel(unsigned level)
{
    assert(level <= 3);
    bandwidthLevel = level;
}

// DPC4: pythia_aux.cc pythia::is_high_bw(get_dram_bw())
bool
Agent::isHighBandwidth() const
{
    return bandwidthLevel >= config.highBandwidthLevel;
}

Agent::Counters
Agent::counters() const
{
    Counters all = stats;
    all.explored = engine.counters().explored;
    all.exploited = engine.counters().exploited;
    all.fallbacks = engine.counters().fallbacks;
    return all;
}

Addr
Agent::blockAddress(Addr page, unsigned offset) const
{
    return (page << config.logPageSize) +
           (static_cast<Addr>(offset) << config.logBlockSize);
}

// DPC4: pythia_aux.cc pythia::update_local_state()
SignatureTableEntry &
Agent::updateLocalState(Addr page, unsigned offset)
{
    auto page_it = std::find_if(signatureTable.begin(), signatureTable.end(),
                                [page](const SignatureTableEntry &entry) {
                                    return entry.page == page;
                                });
    if (page_it != signatureTable.end()) {
        SignatureTableEntry entry = std::move(*page_it);
        entry.update(offset);
        signatureTable.erase(page_it);
        signatureTable.push_back(std::move(entry));
    } else {
        if (signatureTable.size() >= config.signatureTableSize) {
            signatureTable.pop_front();
        }

        signatureTable.emplace_back(page, offset);
    }
    return signatureTable.back();
}

//----------------------------------------------------//
// Main predict function. Does four broader tasks:
// 1. Asks the RL engine to select an action
// 2. Decides on prefetch degree
// 3. Generates corresponding prefetch addresses and
//    inserts into the prefetch tracker.
// 4. Assigns the reward of an out-of-page action at once (a
//    no-prefetch action is rewarded when it leaves the tracker)
//----------------------------------------------------//
// DPC4: pythia_aux.cc pythia::predict()
void
Agent::predict(Addr page, unsigned offset, const State &state,
               std::vector<Addr> &prefetches)
{
    /* query learning engine to get the next prediction */
    unsigned action_index = 0;
    unsigned pref_degree = 1;

    // take an action
    action_index = engine.chooseAction(state);
    assert(action_index < config.actions.size());
    const int32_t action = config.actions[action_index];

    // select a prefetch degree
    pref_degree = getDynamicPrefetchDegree(page, action);

    TrackerEntry *entry = nullptr;
    int32_t predicted_offset = 0;
    if (action != 0) {
        predicted_offset = static_cast<int32_t>(offset) + action;
        if (predicted_offset >= 0 &&
            predicted_offset <
                static_cast<int32_t>(SignatureTableEntry::blocksPerPage)) {
            /* falls within the page */
            const Addr addr = blockAddress(page, predicted_offset);

            entry = track(true, addr, state, action_index); /* track */
            if (entry) {
                prefetches.push_back(addr);
                trackInSignatureTable(page, predicted_offset, action);
                if (pref_degree > 1) {
                    genMultiDegreePrefetches(page, offset, action, pref_degree,
                                             prefetches);
                }
            }
        } else {
            stats.outOfPageActions++;
            entry = track(false, 0, state, action_index);
            assert(entry);
            assignReward(*entry, RewardType::OutOfPage);
        }
    } else {
        /* agent decided not to prefetch */
        stats.noPrefetchActions++;
        /* track no prefetch */
        track(false, 0, state, action_index);
    }

    stats.prefetchesGenerated += prefetches.size();
}

//----------------------------------------------------//
// Returns the new entry if the address is
// not already present in the prefetch tracker, or
// if there is no address (no prefetch, out of page).
// Otherwise, returns nullptr.
//----------------------------------------------------//
// DPC4: pythia_aux.cc pythia::track()
TrackerEntry *
Agent::track(bool has_address, Addr address, const State &state,
             unsigned action_index)
{
    if (has_address && searchTracker(address)) {
        return nullptr;
    }

    /* track the action; the oldest entry leaves when the tracker is full */
    if (prefetchTracker.size() >= config.prefetchTrackerSize) {
        TrackerEntry victim = std::move(prefetchTracker.front());
        prefetchTracker.pop_front();
        if (lastEvicted) {
            /* train the agent */
            train(victim, *lastEvicted);
        }
        lastEvicted = std::move(victim);
    }

    TrackerEntry entry;
    entry.hasAddress = has_address;
    entry.address = has_address ? address : 0;
    entry.state = state;
    entry.actionIndex = action_index;
    prefetchTracker.push_back(entry);
    assert(prefetchTracker.size() <= config.prefetchTrackerSize);

    return &prefetchTracker.back();
}

//----------------------------------------------------//
// Computes the prefetch degree dynamically.
// Should be called when Pythia makes a prediction.
//----------------------------------------------------//
// DPC4: pythia_aux.cc pythia::get_dyn_pref_degree()
unsigned
Agent::getDynamicPrefetchDegree(Addr page, int32_t action) const
{
    bool counted = false;
    unsigned degree = 1;
    const bool high_bw = isHighBandwidth();

    auto page_it = std::find_if(signatureTable.begin(), signatureTable.end(),
                                [page](const SignatureTableEntry &entry) {
                                    return entry.page == page;
                                });
    if (page_it != signatureTable.end()) {
        int32_t conf = 0;
        const bool found = page_it->searchActionTracker(action, conf);

        const std::vector<int32_t> &thresholds =
            high_bw ? config.highBandwidthDegreeThresholds
                    : config.degreeThresholds;
        const std::vector<int32_t> &degrees =
            high_bw ? config.highBandwidthDegrees : config.degrees;

        if (found) {
            for (unsigned index = 0; index < thresholds.size(); ++index) {
                /* the thresholds are sorted in ascending order */
                if (conf <= thresholds[index]) {
                    degree = degrees[index];
                    counted = true;
                    break;
                }
            }
            if (!counted) {
                degree = degrees.back();
            }
        } else {
            degree = 1;
        }
    }

    return degree;
}

//----------------------------------------------------//
// Generates an array of prefetch candidates based on
// the given page, offset, and prefetch degree.
// Again, should be called from the predict function,
// after the prefetch degree has been decided.
//----------------------------------------------------//
// DPC4: pythia_aux.cc pythia::gen_multi_degree_pref()
void
Agent::genMultiDegreePrefetches(Addr page, unsigned offset, int32_t action,
                                unsigned degree,
                                std::vector<Addr> &prefetches) const
{
    int32_t predicted_offset = 0;
    if (action != 0) {
        for (unsigned deg = 2; deg <= degree; ++deg) {
            predicted_offset = static_cast<int32_t>(offset) +
                               static_cast<int32_t>(deg) * action;
            if (predicted_offset >= 0 &&
                predicted_offset <
                    static_cast<int32_t>(SignatureTableEntry::blocksPerPage)) {
                prefetches.push_back(blockAddress(page, predicted_offset));
            }
        }
    }
}

//----------------------------------------------------//
// This reward function is called after seeing
// a demand access to the address. It rewards the
// oldest tracked prefetch of the address.
//----------------------------------------------------//
// DPC4: pythia_aux.cc pythia::reward(uint64_t)
void
Agent::rewardDemand(Addr address)
{
    TrackerEntry *entry = searchTracker(address);

    if (!entry) {
        return;
    }

    /* Do not compute reward if already has a reward.
     * This can happen when a prefetch access sees multiple demand reuse */
    if (entry->hasReward) {
        return;
    }

    if (entry->isFilled) { /* timely */
        assignReward(*entry, RewardType::Timely);
    } else {
        assignReward(*entry, RewardType::Untimely);
    }
}

//----------------------------------------------------//
// This is another reward function.
// This variant is called during eviction from the prefetch tracker.
//----------------------------------------------------//
// DPC4: pythia_aux.cc pythia::reward(Scooby_PTEntry*)
void
Agent::rewardEviction(TrackerEntry &entry)
{
    assert(!entry.hasReward);
    /* this is called during eviction from the prefetch tracker
     * that means, this address doesn't see a demand reuse.
     * hence it either can be incorrect, or no prefetch */
    if (!entry.hasAddress) { /* no prefetch */
        assignReward(entry, RewardType::NoPrefetch);
    } else { /* incorrect prefetch */
        assignReward(entry, RewardType::Incorrect);
    }
}

//----------------------------------------------------//
// Assigns reward to a given prefetch tracker entry.
// Can be called from one of the following four places:
// 1. prefetch goes out of page (inside predict())
// 2. no prefetch (inside rewardEviction())
// 3. entry sees a demand reuse (inside rewardDemand())
// 4. entry gets evicted without seeing a reuse (inside rewardEviction())
//----------------------------------------------------//
// DPC4: pythia_aux.cc pythia::assign_reward()
void
Agent::assignReward(TrackerEntry &entry, RewardType type)
{
    assert(!entry.hasReward);

    /* compute the reward */
    const int32_t reward = computeReward(type);

    /* assign */
    entry.reward = reward;
    entry.rewardType = type;
    entry.hasReward = true;

    /* maintain stats */
    stats.rewards[static_cast<size_t>(type)]++;
}

// DPC4: pythia_aux.cc pythia::compute_reward()
int32_t
Agent::computeReward(RewardType type) const
{
    const bool high_bw = isHighBandwidth();
    const Rewards &rewards =
        high_bw ? config.highBandwidthRewards : config.rewards;

    switch (type) {
        case RewardType::Timely:
            return rewards.timely;
        case RewardType::Untimely:
            return rewards.untimely;
        case RewardType::Incorrect:
            return rewards.incorrect;
        case RewardType::NoPrefetch:
            return rewards.noPrefetch;
        case RewardType::OutOfPage:
            return rewards.outOfPage;
        default:
            assert(false);
            return 0;
    }
}

//----------------------------------------------------//
// Main training function.
// Invokes the RL engine training.
//----------------------------------------------------//
// DPC4: pythia_aux.cc pythia::train()
void
Agent::train(const TrackerEntry &curr_evicted, TrackerEntry &last_evicted)
{
    stats.trainings++;
    if (!last_evicted.hasReward) {
        rewardEviction(last_evicted);
    }
    assert(last_evicted.hasReward);

    /* RL engine training */
    engine.learn(last_evicted.state, last_evicted.actionIndex,
                 last_evicted.reward, curr_evicted.state,
                 curr_evicted.actionIndex);
}

// DPC4: pythia_aux.cc pythia::search_pt() with search_all false: the oldest
// tracked prefetch of the address; entries without an address never match.
TrackerEntry *
Agent::searchTracker(Addr address)
{
    for (TrackerEntry &entry : prefetchTracker) {
        if (entry.hasAddress && entry.address == address) {
            return &entry;
        }
    }
    return nullptr;
}

// DPC4: pythia_aux.cc pythia::track_in_st()
void
Agent::trackInSignatureTable(Addr page, unsigned pred_offset, int32_t action)
{
    auto page_it = std::find_if(signatureTable.begin(), signatureTable.end(),
                                [page](const SignatureTableEntry &entry) {
                                    return entry.page == page;
                                });
    if (page_it != signatureTable.end()) {
        page_it->trackPrefetch(pred_offset, action, config.actionTrackerSize);
    }
}

} // namespace pythia
} // namespace prefetch
} // namespace gem5
