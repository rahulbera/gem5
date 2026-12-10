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
#include <vector>

#include "mem/cache/prefetch/pythia_agent.hh"

using namespace gem5;
using namespace gem5::prefetch::pythia;

namespace
{

const Addr pageBase = 0x40000000;
const Addr pc = 0x401a2c;

/** Address of a block of the n-th page. */
Addr
block(unsigned page, unsigned offset)
{
    return pageBase + page * 4096 + offset * 64;
}

/** The released configuration without random exploration. */
AgentConfig
makeConfig()
{
    AgentConfig config;
    config.epsilon = 0.0f;
    return config;
}

/** The SARSA update of a Q-value whose state and action repeat. */
float
sarsa(float q, int reward)
{
    const float learning_rate = AgentConfig().alpha;
    const float discount_factor = AgentConfig().gamma;
    return q + learning_rate *
                   (static_cast<float>(reward) + discount_factor * q - q);
}

using Addresses = std::vector<Addr>;

} // anonymous namespace

TEST(PythiaActionTrackerTest, MovesToBackAndEvictsOldest)
{
    SignatureTableEntry entry(1, 0);
    entry.insertActionTracker(3, 2);
    entry.insertActionTracker(5, 2);
    ASSERT_EQ(entry.actionTracker.size(), 2u);
    EXPECT_EQ(entry.actionTracker[0].action, 3);
    EXPECT_EQ(entry.actionTracker[1].action, 5);

    // Tracking an action again counts a use and makes it the newest.
    entry.insertActionTracker(3, 2);
    EXPECT_EQ(entry.actionTracker[0].action, 5);
    EXPECT_EQ(entry.actionTracker[0].confidence, 0);
    EXPECT_EQ(entry.actionTracker[1].action, 3);
    EXPECT_EQ(entry.actionTracker[1].confidence, 1);

    // A new action replaces the oldest.
    entry.insertActionTracker(7, 2);
    ASSERT_EQ(entry.actionTracker.size(), 2u);
    EXPECT_EQ(entry.actionTracker[0].action, 3);
    EXPECT_EQ(entry.actionTracker[0].confidence, 1);
    EXPECT_EQ(entry.actionTracker[1].action, 7);

    int32_t conf = -1;
    EXPECT_TRUE(entry.searchActionTracker(3, conf));
    EXPECT_EQ(conf, 1);
    EXPECT_FALSE(entry.searchActionTracker(5, conf));
    EXPECT_EQ(conf, 0);
}

TEST(PythiaActionTrackerTest, OffsetsAreTrackedOnce)
{
    SignatureTableEntry entry(1, 0);
    entry.trackPrefetch(4, 4, 2);
    entry.trackPrefetch(4, 4, 2);
    ASSERT_EQ(entry.actionTracker.size(), 1u);
    EXPECT_EQ(entry.actionTracker[0].confidence, 0);
    entry.trackPrefetch(8, 4, 2);
    EXPECT_EQ(entry.actionTracker[0].confidence, 1);
}

TEST(PythiaAgentTest, FirstAccessPrefetchesTheNextBlock)
{
    Agent agent(makeConfig());

    EXPECT_EQ(agent.operate(block(0, 0), pc), Addresses{block(0, 1)});

    ASSERT_EQ(agent.getPrefetchTracker().size(), 1u);
    const TrackerEntry &entry = agent.getPrefetchTracker().front();
    EXPECT_TRUE(entry.hasAddress);
    EXPECT_EQ(entry.address, block(0, 1));
    EXPECT_EQ(entry.actionIndex, 0u);
    EXPECT_EQ(entry.state.pc, pc);
    EXPECT_EQ(entry.state.delta, 0);
    EXPECT_FALSE(entry.state.isHighBandwidth);
    EXPECT_FALSE(entry.isFilled);
    EXPECT_FALSE(entry.hasReward);

    ASSERT_EQ(agent.getSignatureTable().size(), 1u);
    const SignatureTableEntry &page = agent.getSignatureTable().front();
    EXPECT_EQ(page.page, block(0, 0) >> 12);
    EXPECT_EQ(page.lastOffset, 0u);
    EXPECT_EQ(page.lastDelta, 0);
    EXPECT_TRUE(page.predictedOffsets.test(1));
    EXPECT_EQ(page.predictedOffsets.count(), 1u);
    ASSERT_EQ(page.actionTracker.size(), 1u);
    EXPECT_EQ(page.actionTracker[0].action, 1);
    EXPECT_EQ(page.actionTracker[0].confidence, 0);

    EXPECT_EQ(agent.counters().prefetchesGenerated, 1u);
    EXPECT_EQ(agent.counters().exploited, 1u);
    EXPECT_EQ(agent.counters().explored, 0u);
    EXPECT_EQ(agent.counters().fallbacks, 0u);
}

TEST(PythiaAgentTest, DemandRewardsTimelyAndUntimelyPrefetches)
{
    Agent agent(makeConfig());

    // A prefetch that is filled before the demand is timely.
    agent.operate(block(0, 0), pc);
    agent.registerFill(block(0, 1));
    EXPECT_EQ(agent.counters().fillsMatched, 1u);
    EXPECT_TRUE(agent.getPrefetchTracker().front().isFilled);
    agent.operate(block(0, 1), pc);
    const TrackerEntry &timely = agent.getPrefetchTracker().front();
    EXPECT_TRUE(timely.hasReward);
    EXPECT_EQ(timely.rewardType, RewardType::Timely);
    EXPECT_EQ(timely.reward, 20);

    // The second access is one block after the first: its delta is 1.
    EXPECT_EQ(agent.getPrefetchTracker().back().state.delta, 1);

    // Another demand for the block does not reward it again.
    agent.operate(block(0, 1), pc);
    EXPECT_EQ(
        agent.counters().rewards[static_cast<size_t>(RewardType::Timely)], 1u);

    // One that is demanded before it is filled is untimely.
    agent.operate(block(1, 0), pc);
    agent.operate(block(1, 1), pc);
    const TrackerEntry *untimely = nullptr;
    for (const TrackerEntry &entry : agent.getPrefetchTracker()) {
        if (entry.hasAddress && entry.address == block(1, 1)) {
            untimely = &entry;
        }
    }
    ASSERT_NE(untimely, nullptr);
    EXPECT_EQ(untimely->rewardType, RewardType::Untimely);
    EXPECT_EQ(untimely->reward, 12);
    EXPECT_EQ(
        agent.counters().rewards[static_cast<size_t>(RewardType::Untimely)],
        1u);
}

TEST(PythiaAgentTest, DegreeGrowsWithConfidence)
{
    Agent agent(makeConfig());

    // The delta of the action stays the same, so its confidence on the
    // page grows by one with each access: 0, 1, 2, ...
    EXPECT_EQ(agent.operate(block(0, 0), pc), Addresses{block(0, 1)});
    EXPECT_EQ(agent.operate(block(0, 1), pc), Addresses{block(0, 2)});
    EXPECT_EQ(agent.operate(block(0, 2), pc), Addresses{block(0, 3)});
    EXPECT_EQ(agent.operate(block(0, 3), pc),
              (Addresses{block(0, 4), block(0, 5)}));
    EXPECT_EQ(agent.operate(block(0, 4), pc),
              (Addresses{block(0, 5), block(0, 6)}));
    EXPECT_EQ(agent.operate(block(0, 5), pc),
              (Addresses{block(0, 6), block(0, 7), block(0, 8), block(0, 9)}));

    const SignatureTableEntry &page = agent.getSignatureTable().front();
    ASSERT_EQ(page.actionTracker.size(), 1u);
    EXPECT_EQ(page.actionTracker[0].confidence, 5);
}

TEST(PythiaAgentTest, MultiDegreeStopsAtThePageEnd)
{
    Agent agent(makeConfig());
    for (unsigned offset = 0; offset < 5; offset++) {
        agent.operate(block(0, offset), pc);
    }
    // Confidence 4 gives a degree of 4, but only 2 blocks remain.
    EXPECT_EQ(agent.operate(block(0, 61), pc),
              (Addresses{block(0, 62), block(0, 63)}));
}

TEST(PythiaAgentTest, HighBandwidthDegrees)
{
    AgentConfig config = makeConfig();
    config.highBandwidthDegrees = {1, 1, 1, 1};
    Agent agent(config);

    agent.setBandwidthLevel(2);
    EXPECT_FALSE(agent.isHighBandwidth());
    for (unsigned offset = 0; offset < 3; offset++) {
        agent.operate(block(0, offset), pc);
    }
    EXPECT_EQ(agent.operate(block(0, 3), pc).size(), 2u);

    agent.setBandwidthLevel(3);
    EXPECT_TRUE(agent.isHighBandwidth());
    EXPECT_EQ(agent.operate(block(0, 4), pc).size(), 1u);
    EXPECT_EQ(agent.counters().highBandwidthAccesses, 1u);
}

TEST(PythiaAgentTest, HighBandwidthLevelParameter)
{
    for (unsigned threshold = 0; threshold <= 4; threshold++) {
        AgentConfig config = makeConfig();
        config.highBandwidthLevel = threshold;
        Agent agent(config);
        for (unsigned level = 0; level <= 3; level++) {
            agent.setBandwidthLevel(level);
            EXPECT_EQ(agent.isHighBandwidth(), level >= threshold)
                << "threshold " << threshold << " level " << level;
        }
    }
}

TEST(PythiaAgentTest, HighBandwidthRewardsFollowTheLevelParameter)
{
    // The only action is no prefetch, whose reward differs between the
    // levels: -4 at low bandwidth, -2 at high bandwidth. The reward is
    // computed when the second tracker entry leaves, at the third access.
    for (unsigned threshold : {2u, 3u}) {
        AgentConfig config = makeConfig();
        config.actions = {0};
        config.prefetchTrackerSize = 1;
        config.highBandwidthLevel = threshold;
        Agent agent(config);
        agent.setBandwidthLevel(2);
        for (unsigned page = 0; page < 3; page++) {
            agent.operate(block(page, 0), pc);
        }
        ASSERT_EQ(agent.counters().trainings, 1u);

        const State state{pc, 0, threshold == 2};
        const FeatureKnowledge &table = agent.getEngine().feature(0);
        const float init = table.initialQ();
        EXPECT_EQ(table.getQ(0, table.tileIndex(0, state), 0),
                  sarsa(init, threshold == 2 ? -2 : -4))
            << "threshold " << threshold;
    }
}

TEST(PythiaAgentTest, HighBandwidthDegreesFollowTheLevelParameter)
{
    for (unsigned threshold : {2u, 3u}) {
        AgentConfig config = makeConfig();
        config.highBandwidthLevel = threshold;
        config.highBandwidthDegrees = {1, 1, 1, 1};
        Agent agent(config);
        agent.setBandwidthLevel(2);
        for (unsigned offset = 0; offset < 3; offset++) {
            agent.operate(block(0, offset), pc);
        }
        // The action has confidence 2: degree 2 from the normal table,
        // degree 1 from the high-bandwidth table.
        EXPECT_EQ(agent.operate(block(0, 3), pc).size(),
                  threshold == 2 ? 1u : 2u)
            << "threshold " << threshold;
    }
}

TEST(PythiaAgentTest, StateRecordsTheLevelParameter)
{
    for (unsigned threshold : {2u, 3u}) {
        AgentConfig config = makeConfig();
        config.highBandwidthLevel = threshold;
        Agent agent(config);
        agent.setBandwidthLevel(2);
        agent.operate(block(0, 0), pc);
        EXPECT_EQ(agent.getPrefetchTracker().back().state.isHighBandwidth,
                  threshold == 2)
            << "threshold " << threshold;
    }
}

TEST(PythiaAgentTest, UntrackedActionPrefetchesOneBlock)
{
    AgentConfig config = makeConfig();
    config.degrees = {3, 3, 4, 6};
    Agent agent(config);

    // The action is not yet in the action tracker of the page: degree 1,
    // not the first entry of the degree table.
    EXPECT_EQ(agent.operate(block(0, 0), pc).size(), 1u);
    // Tracked with confidence 0: the first entry of the degree table.
    EXPECT_EQ(agent.operate(block(0, 1), pc).size(), 3u);
}

TEST(PythiaAgentTest, SignatureTableIsLru)
{
    AgentConfig config = makeConfig();
    config.signatureTableSize = 2;
    Agent agent(config);

    agent.operate(block(0, 0), pc);
    agent.operate(block(1, 0), pc);
    agent.operate(block(0, 5), pc);
    ASSERT_EQ(agent.getSignatureTable().size(), 2u);
    EXPECT_EQ(agent.getSignatureTable().back().page, block(0, 0) >> 12);
    EXPECT_EQ(agent.getSignatureTable().back().lastDelta, 5);

    agent.operate(block(0, 2), pc);
    EXPECT_EQ(agent.getSignatureTable().back().lastDelta, -3);

    // A third page evicts the least recently used one.
    agent.operate(block(2, 0), pc);
    ASSERT_EQ(agent.getSignatureTable().size(), 2u);
    EXPECT_EQ(agent.getSignatureTable().front().page, block(0, 0) >> 12);
    EXPECT_EQ(agent.getSignatureTable().back().page, block(2, 0) >> 12);
}

TEST(PythiaAgentTest, NoPrefetchAction)
{
    AgentConfig config = makeConfig();
    config.actions = {0, 1};
    Agent agent(config);

    EXPECT_TRUE(agent.operate(block(0, 0), pc).empty());
    EXPECT_EQ(agent.counters().noPrefetchActions, 1u);
    ASSERT_EQ(agent.getPrefetchTracker().size(), 1u);
    EXPECT_FALSE(agent.getPrefetchTracker().front().hasAddress);
    EXPECT_FALSE(agent.getPrefetchTracker().front().hasReward);

    // An entry without an address never matches any block.
    agent.registerFill(0);
    agent.operate(0, pc);
    EXPECT_EQ(agent.counters().fillsMatched, 0u);
    EXPECT_FALSE(agent.getPrefetchTracker().front().isFilled);
    EXPECT_FALSE(agent.getPrefetchTracker().front().hasReward);
    EXPECT_EQ(
        agent.counters().rewards[static_cast<size_t>(RewardType::Timely)], 0u);
}

TEST(PythiaAgentTest, OutOfPageAction)
{
    AgentConfig config = makeConfig();
    config.actions = {-1};
    Agent agent(config);

    // Block 0 minus one block is in the previous page: rewarded at once.
    EXPECT_TRUE(agent.operate(block(1, 0), pc).empty());
    EXPECT_EQ(agent.counters().outOfPageActions, 1u);
    ASSERT_EQ(agent.getPrefetchTracker().size(), 1u);
    const TrackerEntry &entry = agent.getPrefetchTracker().front();
    EXPECT_FALSE(entry.hasAddress);
    EXPECT_TRUE(entry.hasReward);
    EXPECT_EQ(entry.rewardType, RewardType::OutOfPage);
    EXPECT_EQ(entry.reward, -12);

    // From the second block the delta stays in the page.
    EXPECT_EQ(agent.operate(block(1, 1), pc), Addresses{block(1, 0)});
    EXPECT_EQ(agent.counters().outOfPageActions, 1u);
}

TEST(PythiaAgentTest, TrainsOnEviction)
{
    AgentConfig config = makeConfig();
    config.prefetchTrackerSize = 2;
    Agent agent(config);

    // Three accesses to three pages, each in the same state; the fourth
    // below is the first to train.
    for (unsigned page = 0; page < 3; page++) {
        agent.operate(block(page, 0), pc);
    }
    EXPECT_EQ(agent.counters().trainings, 0u);
    ASSERT_TRUE(agent.getLastEvicted());
    EXPECT_FALSE(agent.getLastEvicted()->hasReward);

    agent.operate(block(3, 0), pc);
    EXPECT_EQ(agent.counters().trainings, 1u);
    EXPECT_EQ(
        agent.counters().rewards[static_cast<size_t>(RewardType::Incorrect)],
        1u);

    // The entry that left first got the reward of an unused prefetch and
    // trained the Q-values of its action towards it.
    const State state{pc, 0, false};
    const float init = agent.getEngine().feature(0).initialQ();
    const float trained = sarsa(init, -8);
    for (unsigned feature = 0; feature < 2; feature++) {
        const FeatureKnowledge &table = agent.getEngine().feature(feature);
        for (unsigned tiling = 0; tiling < 3; tiling++) {
            const unsigned tile = table.tileIndex(tiling, state);
            EXPECT_EQ(table.getQ(tiling, tile, 0), trained);
            EXPECT_EQ(table.getQ(tiling, tile, 1), init);
        }
    }

    // Action 0 now looks worse than action 1. The action is chosen before
    // the tracker's oldest entry is trained on, so the next access also
    // trains with the unused prefetch of the entry that left before.
    EXPECT_EQ(agent.operate(block(4, 0), pc), Addresses{block(4, 3)});
    EXPECT_EQ(agent.getPrefetchTracker().back().actionIndex, 1u);
    EXPECT_EQ(agent.counters().trainings, 2u);
    const float twice = sarsa(trained, -8);

    // The reward of the next training is computed at high bandwidth.
    agent.setBandwidthLevel(3);
    const float thrice = sarsa(twice, -14);
    EXPECT_NE(thrice, sarsa(twice, -8));
    agent.operate(block(5, 0), pc);
    EXPECT_EQ(agent.counters().trainings, 3u);
    const FeatureKnowledge &table = agent.getEngine().feature(0);
    EXPECT_EQ(table.getQ(0, table.tileIndex(0, state), 0), thrice);
}

TEST(PythiaAgentTest, ExplorationIsReproducible)
{
    AgentConfig config;
    config.epsilon = 1.0f;
    Agent first(config);
    Agent second(config);
    for (unsigned i = 0; i < 2000; i++) {
        const Addr address = block(i % 7, (i * 5) % 64);
        ASSERT_EQ(first.operate(address, pc), second.operate(address, pc));
    }
    EXPECT_EQ(first.counters().explored, 2000u);
    EXPECT_EQ(first.getEngine().random().getEngine(),
              second.getEngine().random().getEngine());
}

namespace
{

/** FNV-1a, 64 bits, over 64-bit values. */
class Digest
{
  public:
    void
    add(uint64_t value)
    {
        for (unsigned byte = 0; byte < 8; byte++) {
            hash ^= (value >> (8 * byte)) & 0xff;
            hash *= 0x100000001b3ull;
        }
    }

    uint64_t
    value() const
    {
        return hash;
    }

  private:
    uint64_t hash = 0xcbf29ce484222325ull;
};

/** The splitmix64 generator: a fixed stream on every platform. */
class StreamRandom
{
  public:
    explicit StreamRandom(uint64_t seed) : state(seed) {}

    uint64_t
    next()
    {
        uint64_t z = (state += 0x9e3779b97f4a7c15ull);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        return z ^ (z >> 31);
    }

  private:
    uint64_t state;
};

/**
 * Drives a sink through a fixed pseudo-random stream of accesses, fills
 * and bandwidth changes, and digests every list of prefetch addresses the
 * sink returns. The sink has access(address, pc), fill(address) and
 * setLevel(level, 0 to 3). The streams walk pages with positive and
 * negative strides, so they reach the edges of the pages; 100 pages are
 * used, more than the signature table holds, and 20000 accesses and
 * fills, more than the prefetch tracker holds.
 */
template <typename Sink>
uint64_t
driveStream(Sink &sink)
{
    constexpr unsigned num_streams = 12;
    constexpr unsigned num_operations = 20000;
    constexpr unsigned num_pages = 100;
    constexpr uint64_t first_page = 0x40000;
    constexpr int64_t strides[num_streams] = {1,  1,  2, 3,  4, -1,
                                              -2, -3, 7, 11, 5, 32};

    struct Stream
    {
        uint64_t page;
        int64_t offset;
        uint64_t pc;
    };

    StreamRandom random(0x5eed);
    Digest digest;
    Stream streams[num_streams];
    for (unsigned i = 0; i < num_streams; i++) {
        streams[i] = {first_page + random.next() % num_pages,
                      static_cast<int64_t>(random.next() % 64),
                      0x400000 + 0x40 * i};
    }

    std::vector<uint64_t> recent_accesses;
    std::vector<uint64_t> recent_prefetches;
    auto remember = [](std::vector<uint64_t> &list, uint64_t address) {
        list.push_back(address);
        if (list.size() > 64) {
            list.erase(list.begin());
        }
    };
    auto access = [&](uint64_t page, uint64_t offset, uint64_t pc) {
        const uint64_t address = (page << 12) + (offset << 6);
        const std::vector<uint64_t> prefetches = sink.access(address, pc);
        digest.add(prefetches.size());
        for (uint64_t prefetch : prefetches) {
            digest.add(prefetch);
            remember(recent_prefetches, prefetch);
        }
        remember(recent_accesses, address);
    };

    for (unsigned op = 0; op < num_operations; op++) {
        if (op % 400 == 0) {
            sink.setLevel(random.next() % 4);
        }

        const uint64_t kind = random.next() % 20;
        if (kind < 14) {
            // The next access of a stream, which moves to another page when
            // it leaves its page.
            Stream &stream = streams[random.next() % num_streams];
            stream.offset += strides[&stream - streams];
            if (stream.offset < 0 || stream.offset >= 64) {
                stream.page = first_page + random.next() % num_pages;
                stream.offset = random.next() % 64;
            }
            // Every sixteenth access has a PC of 0, as the prefetches of an
            // upper level do, and some have a PC close to the stream's.
            const uint64_t variant = random.next() % 16;
            const uint64_t pc =
                variant == 0 ? 0 : stream.pc + 4 * (variant % 3);
            access(stream.page, stream.offset, pc);
        } else if (kind < 16) {
            // An access to a random block.
            const uint64_t page = first_page + random.next() % num_pages;
            const uint64_t offset = random.next() % 64;
            access(page, offset, 0x500000 + 4 * (random.next() % 8));
        } else if (kind < 19) {
            // A fill of a block that was prefetched lately.
            if (!recent_prefetches.empty()) {
                const uint64_t pick = random.next() % recent_prefetches.size();
                sink.fill(recent_prefetches[pick]);
            }
        } else if (!recent_accesses.empty()) {
            // A fill of a block that was demanded lately.
            const uint64_t pick = random.next() % recent_accesses.size();
            sink.fill(recent_accesses[pick]);
        }
    }
    return digest.value();
}

/** Feeds the stream to an agent. */
struct AgentSink
{
    Agent &agent;

    std::vector<uint64_t>
    access(uint64_t address, uint64_t pc)
    {
        return agent.operate(address, pc);
    }
    void
    fill(uint64_t address)
    {
        agent.registerFill(address);
    }
    void
    setLevel(unsigned level)
    {
        agent.setBandwidthLevel(level);
    }
};

/** The digest of the bits of all the Q-values of a feature. */
uint64_t
qDigest(const Agent &agent, unsigned feature)
{
    const AgentConfig &config = agent.getConfig();
    const FeatureKnowledge &table = agent.getEngine().feature(feature);
    Digest digest;
    for (unsigned tiling = 0; tiling < config.numTilings[feature]; tiling++) {
        for (unsigned tile = 0; tile < config.numTiles[feature]; tile++) {
            for (unsigned action = 0; action < config.actions.size();
                 action++) {
                const float q = table.getQ(tiling, tile, action);
                uint32_t bits;
                std::memcpy(&bits, &q, sizeof(bits));
                digest.add(bits);
            }
        }
    }
    return digest.value();
}

} // anonymous namespace

/**
 * The agent of the released configuration, with its exploration, follows
 * the DPC4 module through a fixed stream: the expected values were taken
 * from the unmodified module driven by the same stream, with the bandwidth
 * levels 0 to 3 of this agent as the levels 0, 4, 8 and 12 of the module.
 * Any change of the arithmetic, of the order of the operations or of the
 * random draws shows here.
 */
TEST(PythiaAgentTest, FollowsTheDpc4Module)
{
    Agent agent{AgentConfig()};
    AgentSink sink{agent};

    EXPECT_EQ(driveStream(sink), 0x7eb9f5b951ab833full);
    EXPECT_EQ(qDigest(agent, 0), 0xaa1c141827bc4737ull);
    EXPECT_EQ(qDigest(agent, 1), 0x24c9319392e63d60ull);

    const Agent::Counters counters = agent.counters();
    EXPECT_EQ(counters.explored, 29u);
    EXPECT_EQ(counters.exploited, 16087u);
    EXPECT_EQ(counters.fallbacks, 0u);
    EXPECT_EQ(counters.prefetchesGenerated, 31452u);
    EXPECT_EQ(counters.noPrefetchActions, 286u);
    EXPECT_EQ(counters.outOfPageActions, 1805u);
    EXPECT_EQ(counters.rewards[static_cast<size_t>(RewardType::Timely)], 572u);
    EXPECT_EQ(counters.rewards[static_cast<size_t>(RewardType::Untimely)],
              7934u);
    EXPECT_EQ(counters.rewards[static_cast<size_t>(RewardType::Incorrect)],
              4593u);
    EXPECT_EQ(counters.rewards[static_cast<size_t>(RewardType::NoPrefetch)],
              282u);
    EXPECT_EQ(counters.rewards[static_cast<size_t>(RewardType::OutOfPage)],
              1805u);
    EXPECT_EQ(counters.trainings, 15005u);
    EXPECT_EQ(counters.fillsMatched, 2269u);
    EXPECT_EQ(counters.highBandwidthAccesses, 3275u);
}
