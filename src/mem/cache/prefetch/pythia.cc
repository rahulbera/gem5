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

#include "mem/cache/prefetch/pythia.hh"

#include <algorithm>
#include <cmath>
#include <iterator>

#include "base/intmath.hh"
#include "base/logging.hh"
#include "mem/packet.hh"
#include "mem/request.hh"
#include "params/PythiaPrefetcher.hh"

namespace gem5
{

namespace prefetch
{

namespace
{

/** Largest block delta an action may have: a page has 64 blocks. */
constexpr int maxActionDelta = pythia::SignatureTableEntry::blocksPerPage - 1;

/**
 * Largest prefetch degree. The degree d prefetches the block d * action
 * blocks away, which is outside the page when d is 64 or more.
 */
constexpr int maxDegree = pythia::SignatureTableEntry::blocksPerPage;

constexpr unsigned numFeatures = pythia::LearningEngine::numFeatures;

const char *const ignoreReasonNames[] = {"instructionFetch", "notRead",
                                         "pageTableWalk", "store", "noPc"};

const char *const rewardNames[] = {"timely", "untimely", "incorrect",
                                   "noPrefetch", "outOfPage"};

/** Checks that there is a degree for each range the thresholds make. */
void
checkDegrees(const std::string &name, const char *what,
             const std::vector<int> &thresholds,
             const std::vector<int> &degrees)
{
    fatal_if(degrees.size() != thresholds.size() + 1,
             "%s: %s degrees must have one entry more than the thresholds",
             name, what);
    fatal_if(!std::is_sorted(thresholds.begin(), thresholds.end()),
             "%s: %s degree thresholds must be ascending", name, what);
    for (int degree : degrees) {
        fatal_if(degree < 1 || degree > maxDegree,
                 "%s: %s degrees must be between 1 and %d", name, what,
                 maxDegree);
    }
}

} // anonymous namespace

Pythia::Pythia(const PythiaPrefetcherParams &p) : Queued(p), stats(*this)
{
    static_assert(std::size(ignoreReasonNames) == NumIgnoreReasons,
                  "every reason an access is ignored needs a name");
    static_assert(std::size(rewardNames) ==
                      static_cast<size_t>(pythia::RewardType::NumRewardTypes),
                  "every outcome that is rewarded needs a name");

    fatal_if(useVirtualAddresses,
             "%s: Pythia matches fills with the physical addresses of its "
             "prefetches, use_virtual_addresses must be False",
             name());

    // The agent uses the values as floats, so those are the ones checked.
    // The negated tests also reject NaN.
    const float alpha = static_cast<float>(p.alpha);
    const float gamma = static_cast<float>(p.gamma);
    const float epsilon = static_cast<float>(p.epsilon);
    fatal_if(!(epsilon >= 0 && epsilon <= 1),
             "%s: epsilon must be between 0 and 1", name());
    fatal_if(!(alpha > 0 && std::isfinite(alpha)),
             "%s: alpha must be positive and finite as a float", name());
    fatal_if(!(gamma >= 0 && gamma < 1),
             "%s: gamma must be at least 0 and below 1 as a float", name());

    fatal_if(p.actions.empty(), "%s: actions must not be empty", name());
    for (int action : p.actions) {
        fatal_if(action < -maxActionDelta || action > maxActionDelta,
                 "%s: actions must be between -%d and %d blocks", name(),
                 maxActionDelta, maxActionDelta);
    }

    fatal_if(p.signature_table_size < 1 || p.prefetch_tracker_size < 1 ||
                 p.action_tracker_size < 1,
             "%s: the sizes of the signature table, the prefetch tracker "
             "and the action tracker must be at least 1",
             name());

    checkDegrees(name(), "normal", p.degree_thresholds, p.degrees);
    checkDegrees(name(), "high-bandwidth", p.high_bandwidth_degree_thresholds,
                 p.high_bandwidth_degrees);

    fatal_if(p.num_tilings.size() != numFeatures ||
                 p.num_tiles.size() != numFeatures,
             "%s: num_tilings and num_tiles need one entry for each of the "
             "PC and the PC and delta features",
             name());
    for (unsigned feature = 0; feature < numFeatures; feature++) {
        fatal_if(p.num_tilings[feature] < 1 ||
                     p.num_tilings[feature] >
                         pythia::FeatureKnowledge::maxTilings,
                 "%s: num_tilings must be between 1 and %d", name(),
                 pythia::FeatureKnowledge::maxTilings);
        fatal_if(p.num_tiles[feature] < 1, "%s: num_tiles must be at least 1",
                 name());
    }

    fatal_if(p.high_bandwidth_level > 4,
             "%s: high_bandwidth_level must be between 0 and 4", name());

    agentConfig.alpha = alpha;
    agentConfig.gamma = gamma;
    agentConfig.epsilon = epsilon;
    agentConfig.seed = p.seed;
    agentConfig.actions.assign(p.actions.begin(), p.actions.end());
    agentConfig.signatureTableSize = p.signature_table_size;
    agentConfig.prefetchTrackerSize = p.prefetch_tracker_size;
    agentConfig.actionTrackerSize = p.action_tracker_size;
    agentConfig.rewards = {p.reward_correct_timely, p.reward_correct_untimely,
                           p.reward_incorrect, p.reward_none,
                           p.reward_out_of_bounds};
    agentConfig.highBandwidthRewards = {
        p.high_bandwidth_reward_correct_timely,
        p.high_bandwidth_reward_correct_untimely,
        p.high_bandwidth_reward_incorrect, p.high_bandwidth_reward_none,
        p.high_bandwidth_reward_out_of_bounds};
    agentConfig.degreeThresholds.assign(p.degree_thresholds.begin(),
                                        p.degree_thresholds.end());
    agentConfig.degrees.assign(p.degrees.begin(), p.degrees.end());
    agentConfig.highBandwidthDegreeThresholds.assign(
        p.high_bandwidth_degree_thresholds.begin(),
        p.high_bandwidth_degree_thresholds.end());
    agentConfig.highBandwidthDegrees.assign(p.high_bandwidth_degrees.begin(),
                                            p.high_bandwidth_degrees.end());
    agentConfig.numTilings.assign(p.num_tilings.begin(), p.num_tilings.end());
    agentConfig.numTiles.assign(p.num_tiles.begin(), p.num_tiles.end());
    agentConfig.highBandwidthLevel = p.high_bandwidth_level;
}

void
Pythia::init()
{
    Queued::init();

    // The cache may have replaced the block size of the parameters in
    // setParentInfo(), so the geometry is checked here, not above.
    fatal_if(!isPowerOf2(blkSize) || !isPowerOf2(pageBytes) ||
                 pageBytes / blkSize !=
                     pythia::SignatureTableEntry::blocksPerPage,
             "%s: Pythia needs pages of exactly %d blocks (the block size "
             "is %d bytes and the page size %d bytes): its 7-bit delta "
             "encoding and its in-page bound assume it",
             name(), pythia::SignatureTableEntry::blocksPerPage, blkSize,
             pageBytes);

    agentConfig.logBlockSize = lBlkSize;
    agentConfig.logPageSize = floorLog2(pageBytes);
    agent = std::make_unique<pythia::Agent>(agentConfig);
    agent->setBandwidthLevel(bandwidthLevel);
}

std::optional<Pythia::IgnoreReason>
Pythia::ignoreReason(const PacketPtr &pkt) const
{
    const RequestPtr &req = pkt->req;

    if (req->isInstFetch()) {
        return InstructionFetch;
    }
    // Tested before the command: the walkers of some ISAs write back the
    // accessed and dirty bits of a page-table entry with a write command
    if (req->isPTWalk()) {
        return PageTableWalk;
    }
    // What is not a read is a write, which the base prefetcher passes on
    // (on_write). A write that a core makes is a store: the stores that
    // Ruby reports as write commands and the writes that a classic L1D
    // sees (a classic L1 turns a full-line write into an InvalidateReq
    // or UpgradeReq, which the base prefetcher drops). What a cache makes
    // (writebacks and the like) is not a demand access. The command is
    // tested, not the packet: Ruby reports hits with response packets,
    // which must not be asked whether they need a writable block.
    if (!pkt->cmd.isRead()) {
        return pkt->cmd.isWrite() && !pkt->cmd.fromCache() ? Store : NotRead;
    }
    // A store that reads the block for ownership (classic caches). The
    // load half of an atomic or locked operation, a swap and a software
    // prefetch need a writable block too but are loads in the traces the
    // module is run on.
    const bool load = req->isAtomic() || req->isLockedRMW() || req->isSwap() ||
                      req->isPrefetch();
    if (pkt->cmd.needsWritable() && !load) {
        return Store;
    }
    if (!req->hasPC()) {
        return NoPc;
    }
    return std::nullopt;
}

void
Pythia::notify(const CacheAccessProbeArg &acc, const PrefetchInfo &pfi)
{
    const PacketPtr &pkt = acc.pkt;

    // Requests made by a prefetcher of an upper level. A writeback of a
    // block that such a prefetcher brought in carries the same task id,
    // so only data reads count.
    const bool upper_prefetch =
        pkt->cmd.isRead() && !pkt->req->isInstFetch() &&
        pkt->req->taskId() == context_switch_task_id::Prefetcher;

    Observing kind;
    if (upper_prefetch) {
        stats.upperLevelPrefetchesObserved++;
        kind = Observing::UpperPrefetch;
    } else if (const auto reason = ignoreReason(pkt)) {
        stats.ignoredAccesses[*reason]++;
        kind = Observing::Ignored;
    } else {
        stats.demandLoadsObserved++;
        kind = Observing::DemandLoad;
    }

    // Every access that the base prefetcher passes on goes through
    // Queued::notify, which squashes the queued prefetches of the block
    // being accessed: the ignored ones too, writebacks included, which
    // are only hidden from the agent.
    observing = kind;
    Queued::notify(acc, pfi);
    observing = Observing::Nothing;
}

void
Pythia::calculatePrefetch(const PrefetchInfo &pfi,
                          std::vector<AddrPriority> &addresses,
                          const CacheAccessor &)
{
    if (observing == Observing::Ignored) {
        return;
    }

    const Addr address = blockAddress(pfi.getAddr());
    // ChampSim prefetch requests carry no PC, so the module sees the
    // prefetches of an upper level with a PC of 0, tagged or not.
    const Addr pc = observing == Observing::UpperPrefetch ? 0 : pfi.getPC();

    for (Addr pf_addr : agent->operate(address, pc)) {
        addresses.push_back(AddrPriority(pf_addr, 0));
    }
    updateStats();
}

void
Pythia::notifyFill(const CacheAccessProbeArg &arg)
{
    // Only fills that bring data are fills for the module: instruction
    // fills are skipped, and an upgrade response brings none.
    if (arg.pkt->req->isInstFetch() || arg.pkt->cmd == MemCmd::UpgradeResp) {
        return;
    }
    agent->registerFill(blockAddress(arg.pkt->getAddr()));
    updateStats();
}

void
Pythia::setBandwidthLevel(unsigned level)
{
    panic_if(level > 3, "%s: bandwidth level %d is not between 0 and 3",
             name(), level);
    bandwidthLevel = level;
    if (agent) {
        agent->setBandwidthLevel(level);
    }
}

void
Pythia::updateStats()
{
    const pythia::Agent::Counters now = agent->counters();

    stats.actionsExplored += now.explored - countersSeen.explored;
    stats.actionsExploited += now.exploited - countersSeen.exploited;
    stats.fallbacks += now.fallbacks - countersSeen.fallbacks;
    stats.prefetchesGenerated +=
        now.prefetchesGenerated - countersSeen.prefetchesGenerated;
    stats.noPrefetchActions +=
        now.noPrefetchActions - countersSeen.noPrefetchActions;
    stats.outOfPageActions +=
        now.outOfPageActions - countersSeen.outOfPageActions;
    for (size_t type = 0; type < now.rewards.size(); type++) {
        stats.rewards[type] += now.rewards[type] - countersSeen.rewards[type];
    }
    stats.trainings += now.trainings - countersSeen.trainings;
    stats.fillsMatched += now.fillsMatched - countersSeen.fillsMatched;
    stats.highBandwidthAccesses +=
        now.highBandwidthAccesses - countersSeen.highBandwidthAccesses;

    countersSeen = now;
}

Pythia::PythiaStats::PythiaStats(Pythia &parent)
    : statistics::Group(&parent),
      ADD_STAT(demandLoadsObserved, statistics::units::Count::get(),
               "demand loads shown to the agent"),
      ADD_STAT(upperLevelPrefetchesObserved, statistics::units::Count::get(),
               "prefetches of an upper level shown to the agent with a PC "
               "of 0"),
      ADD_STAT(ignoredAccesses, statistics::units::Count::get(),
               "accesses that the base prefetcher passed on but that were not "
               "shown to the agent, by reason: instruction fetches, accesses "
               "that are not reads (writebacks and the like), page-table "
               "walks, stores and accesses without a PC"),
      ADD_STAT(actionsExplored, statistics::units::Count::get(),
               "actions chosen at random"),
      ADD_STAT(actionsExploited, statistics::units::Count::get(),
               "actions chosen as the best known"),
      ADD_STAT(fallbacks, statistics::units::Count::get(),
               "best known actions chosen as the first action because no "
               "Q-value was positive, at low bandwidth"),
      ADD_STAT(prefetchesGenerated, statistics::units::Count::get(),
               "prefetch addresses returned by the agent"),
      ADD_STAT(noPrefetchActions, statistics::units::Count::get(),
               "actions that chose not to prefetch"),
      ADD_STAT(outOfPageActions, statistics::units::Count::get(),
               "actions that pointed outside the page"),
      ADD_STAT(rewards, statistics::units::Count::get(),
               "rewards given, by outcome"),
      ADD_STAT(trainings, statistics::units::Count::get(),
               "training steps of the learning engine"),
      ADD_STAT(fillsMatched, statistics::units::Count::get(),
               "fills of a block with a tracked prefetch"),
      ADD_STAT(highBandwidthAccesses, statistics::units::Count::get(),
               "accesses shown to the agent at high bandwidth")
{
    ignoredAccesses.init(NumIgnoreReasons);
    for (unsigned reason = 0; reason < NumIgnoreReasons; reason++) {
        ignoredAccesses.subname(reason, ignoreReasonNames[reason]);
    }

    rewards.init(static_cast<size_t>(pythia::RewardType::NumRewardTypes));
    for (unsigned type = 0; type < rewards.size(); type++) {
        rewards.subname(type, rewardNames[type]);
    }
}

} // namespace prefetch
} // namespace gem5
