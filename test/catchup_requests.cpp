#define NO_UEFI

#include "gtest/gtest.h"

#ifdef __linux__
#include "platform/msvc_polyfill.h"
#endif

// workaround for name clash with stdlib
#define system qubicSystemStruct

#include "src/public_settings.h"
#include "platform/memory.h"
#include "src/optimizations/opt_catchup_requests.h"

using namespace CatchupRequests;

namespace
{
constexpr unsigned long long SECOND = 1000000; // clock ticks per second used here
constexpr unsigned short TEST_EPOCH = 244;
constexpr unsigned int TEST_TICK = 1000;

void storeVotes(Tick* votes, unsigned int begin, unsigned int end, unsigned long long digest)
{
    for (unsigned int i = begin; i < end; i++)
    {
        votes[i].epoch = TEST_EPOCH;
        votes[i].tick = TEST_TICK;
        votes[i].computorIndex = (unsigned short)i;
        votes[i].transactionDigest = m256i{ digest, 0, 0, 0 };
    }
}

unsigned int countOverlap(const VoteMask& a, const VoteMask& b)
{
    unsigned int result = 0;
    for (unsigned int i = 0; i < NUMBER_OF_COMPUTORS; i++)
    {
        result += a.get(i) && b.get(i);
    }
    return result;
}

void answer(unsigned int peer, unsigned int id, unsigned char type, unsigned int size, unsigned long long now)
{
    RequestResponseHeader header;
    header.setSize2(size);
    header.setType(type);
    header.setDejavu(id);
    onPacket(peer, &header, 0, now, SECOND);
}
}

class CatchupRequestsTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        reset();
        setMem(votes, sizeof(votes), 0);
        setMem(&noVotes, sizeof(noVotes), 0);
        setMem(&nothingPending, sizeof(nothingPending), 0);
    }

    unsigned int open(Kind kind, unsigned short peer, unsigned int bytes, unsigned long long now, unsigned int tick = TEST_TICK)
    {
        return openRequest(kind, tick, peer, bytes, kind == VOTES ? &noVotes : nullptr, 0xABCDE000, now, SECOND);
    }

    Tick votes[NUMBER_OF_COMPUTORS];
    VoteMask noVotes;
    PendingData nothingPending;
    PendingData pending[4];
};

TEST_F(CatchupRequestsTest, PartsCoverRequestedVotesWithoutOverlap)
{
    TickState& state = getTickState(TEST_TICK, TEST_EPOCH);
    VoteMask missing = chooseMissingVotes(state, noVotes, nothingPending, true);
    const VoteMask wanted = missing;
    EXPECT_EQ(wanted.count(), FIRST_VOTE_REQUEST);

    VoteMask covered = noVotes, part;
    unsigned int parts = 0;
    while (const unsigned int count = takeVotePart(missing, part))
    {
        EXPECT_EQ(count, part.count());
        EXPECT_EQ(countOverlap(covered, part), 0u);
        covered.add(part);
        parts++;
    }
    EXPECT_EQ(parts, 5u);
    EXPECT_EQ(covered.count(), wanted.count());
    EXPECT_EQ(countOverlap(covered, wanted), wanted.count());
}

TEST_F(CatchupRequestsTest, StoredAndPendingVotesAreNotRequested)
{
    TickState& state = getTickState(TEST_TICK, TEST_EPOCH);
    VoteMask stored = noVotes;
    for (unsigned int i = 0; i < 50; i++)
    {
        stored.set(i);
        nothingPending.votes.set(100 + i);
    }
    nothingPending.votesLive = true;
    const VoteMask missing = chooseMissingVotes(state, stored, nothingPending, false);
    EXPECT_EQ(missing.count(), NUMBER_OF_COMPUTORS - 100u);
    EXPECT_EQ(countOverlap(missing, stored), 0u);
    EXPECT_EQ(countOverlap(missing, nothingPending.votes), 0u);
}

TEST_F(CatchupRequestsTest, AgreeingQuorumSettlesTick)
{
    VoteMask stored;
    storeVotes(votes, 0, QUORUM - 1, 1);
    EXPECT_FALSE(areVotesSettled(votes, TEST_EPOCH, stored));
    storeVotes(votes, 0, QUORUM, 1);
    EXPECT_TRUE(areVotesSettled(votes, TEST_EPOCH, stored));
    EXPECT_EQ(stored.count(), QUORUM);
    EXPECT_FALSE(areVotesSettled(votes, TEST_EPOCH + 1, stored));

    // The majority comes last.
    storeVotes(votes, 0, NUMBER_OF_COMPUTORS - QUORUM, 2);
    storeVotes(votes, NUMBER_OF_COMPUTORS - QUORUM, NUMBER_OF_COMPUTORS, 1);
    EXPECT_TRUE(areVotesSettled(votes, TEST_EPOCH, stored));
}

TEST_F(CatchupRequestsTest, SplitVotesLeadToRequestOfAllMissing)
{
    TickState& state = getTickState(TEST_TICK, TEST_EPOCH);
    const VoteMask first = chooseMissingVotes(state, noVotes, nothingPending, true);
    unsigned int stored300 = 0;
    for (unsigned int i = 0; i < NUMBER_OF_COMPUTORS; i++)
    {
        if (first.get(i))
        {
            storeVotes(votes, i, i + 1, stored300++ < 300 ? 1 : 2);
        }
    }
    VoteMask stored;
    EXPECT_FALSE(areVotesSettled(votes, TEST_EPOCH, stored));
    EXPECT_EQ(stored.count(), FIRST_VOTE_REQUEST);

    const VoteMask rest = chooseMissingVotes(state, stored, nothingPending, true);
    EXPECT_EQ(rest.count(), NUMBER_OF_COMPUTORS - FIRST_VOTE_REQUEST);
    EXPECT_EQ(countOverlap(rest, stored), 0u);
}

TEST_F(CatchupRequestsTest, IncompleteAnswerLeadsToRequestOfAllMissing)
{
    TickState& state = getTickState(TEST_TICK, TEST_EPOCH);
    chooseMissingVotes(state, noVotes, nothingPending, true);
    const unsigned int id = open(VOTES, 3, 100 * VOTE_MESSAGE_SIZE, 0);
    answer(3, id, BroadcastTick::type(), VOTE_MESSAGE_SIZE, SECOND / 10);
    answer(3, id, EndResponse::type(), sizeof(RequestResponseHeader), SECOND / 10);
    update(TEST_TICK, pending, 4, 1, 1, SECOND / 5, SECOND);
    EXPECT_TRUE(state.allVotesNeeded);
    EXPECT_EQ(state.avoidPeer[VOTES], 3);
    EXPECT_EQ(state.retryAt[VOTES], 0u);

    // Votes nobody has are not asked for in a loop.
    const unsigned int secondId = open(VOTES, 4, 100 * VOTE_MESSAGE_SIZE, SECOND / 5);
    answer(4, secondId, EndResponse::type(), sizeof(RequestResponseHeader), SECOND / 4);
    update(TEST_TICK, pending, 4, 1, 1, SECOND / 2, SECOND);
    EXPECT_EQ(state.retryAt[VOTES], SECOND / 2 + SECOND);
}

TEST_F(CatchupRequestsTest, AnswerCountsAsPendingUntilProcessed)
{
    getTickState(TEST_TICK + 1, TEST_EPOCH);
    const unsigned int id = open(TICK_DATA, 3, 1000, 0, TEST_TICK + 1);
    update(TEST_TICK, pending, 4, 1, 0, 1, SECOND);
    EXPECT_TRUE(pending[1].tickDataLive);

    answer(3, id, BroadcastFutureTickData::type(), 1000, SECOND / 10);
    EXPECT_EQ(peerLoads[3].openBytes, 0u);
    update(TEST_TICK, pending, 4, 1, 0, SECOND / 5, SECOND);
    EXPECT_TRUE(pending[1].tickDataLive);
    update(TEST_TICK, pending, 4, 1, 1, SECOND / 5, SECOND);
    EXPECT_FALSE(pending[1].tickDataLive);

    // An answer that was never queued must not stay pending.
    const unsigned int droppedId = open(TICK_DATA, 3, 1000, 0, TEST_TICK + 1);
    answer(3, droppedId, EndResponse::type(), sizeof(RequestResponseHeader), SECOND / 10);
    update(TEST_TICK, pending, 4, 0, 0, SECOND / 5, SECOND);
    EXPECT_FALSE(pending[1].tickDataLive);
}

TEST_F(CatchupRequestsTest, FailedRequestIsFreedAndAskedElsewhere)
{
    const PeerCandidate candidates[] = { { 3, TEST_TICK }, { 4, TEST_TICK } };
    TickState& state = getTickState(TEST_TICK, TEST_EPOCH);

    // Timeout: asked elsewhere, but still load of the peer until it answers.
    const unsigned int lateId = open(VOTES, 3, 36000, 0);
    update(TEST_TICK, pending, 4, 1, 0, SECOND / 2, SECOND);
    EXPECT_TRUE(pending[0].votesLive);
    update(TEST_TICK, pending, 4, 1, 0, 2 * SECOND, SECOND);
    EXPECT_FALSE(pending[0].votesLive);
    EXPECT_EQ(peerLoads[3].openBytes, 36000u);
    EXPECT_EQ(choosePeer(candidates, 2, TEST_TICK, 36000, state.avoidPeer[VOTES], 1e9, 2 * SECOND, SECOND), 4);
    answer(3, lateId, EndResponse::type(), sizeof(RequestResponseHeader), 3 * SECOND);
    EXPECT_EQ(peerLoads[3].openBytes, 0u);

    // A lost request is forgotten after a while.
    open(VOTES, 3, 36000, 0);
    update(TEST_TICK, pending, 4, 1, 0, 11 * SECOND, SECOND);
    EXPECT_EQ(peerLoads[3].openBytes, 36000u);
    update(TEST_TICK, pending, 4, 1, 0, 31 * SECOND, SECOND);
    EXPECT_EQ(peerLoads[3].openBytes, 0u);

    // TryAgain
    state.avoidPeer[VOTES] = NO_PEER;
    const unsigned int refusedId = open(VOTES, 4, 36000, 40 * SECOND);
    answer(4, refusedId, TryAgain::type(), sizeof(RequestResponseHeader), 40 * SECOND);
    EXPECT_EQ(peerLoads[4].openBytes, 0u);
    update(TEST_TICK, pending, 4, 1, 0, 40 * SECOND, SECOND);
    EXPECT_FALSE(pending[0].votesLive);
    EXPECT_EQ(choosePeer(candidates, 2, TEST_TICK, 36000, state.avoidPeer[VOTES], 1e9, 40 * SECOND, SECOND), 3);

    // Closed connection
    open(VOTES, 3, 36000, 50 * SECOND);
    open(TICK_DATA, 3, 139000, 50 * SECOND);
    onPeerClosed(3);
    EXPECT_EQ(peerLoads[3].openBytes, 0u);
    update(TEST_TICK, pending, 4, 1, 0, 50 * SECOND, SECOND);
    EXPECT_FALSE(pending[0].votesLive);
    EXPECT_FALSE(pending[0].tickDataLive);
}

TEST_F(CatchupRequestsTest, AnswersOfOtherPeersAndOldIdsAreIgnored)
{
    const unsigned int id = open(VOTES, 3, 36000, 0);
    answer(4, id, EndResponse::type(), sizeof(RequestResponseHeader), 1);
    answer(3, id ^ 0x80000000, EndResponse::type(), sizeof(RequestResponseHeader), 1);
    EXPECT_EQ(peerLoads[3].openBytes, 36000u);
}

TEST_F(CatchupRequestsTest, FullTableStillAcceptsRequests)
{
    const unsigned int liveId = open(VOTES, 1, 10, 0, TEST_TICK);
    openRequests[liveId & (MAX_OPEN_REQUESTS - 1)].timeout = ~0ULL;
    for (unsigned int i = 1; i < MAX_OPEN_REQUESTS; i++)
    {
        open(VOTES, 2, 10, i);
    }
    update(TEST_TICK, pending, 4, 1, 0, 5 * SECOND, SECOND);
    EXPECT_EQ(peerLoads[2].openBytes, 10 * (MAX_OPEN_REQUESTS - 1));

    for (unsigned int i = 0; i < 2 * MAX_OPEN_REQUESTS; i++)
    {
        const unsigned int id = open(VOTES, 5, 10, 6 * SECOND + i);
        EXPECT_NE(id, 0u);
        EXPECT_EQ(openRequests[id & (MAX_OPEN_REQUESTS - 1)].id, id);
        if (i == 0)
        {
            // The oldest late request made room, not the older live one.
            EXPECT_EQ(openRequests[liveId & (MAX_OPEN_REQUESTS - 1)].peer, 1);
        }
    }
    EXPECT_EQ(peerLoads[1].openBytes + peerLoads[2].openBytes + peerLoads[5].openBytes, 10 * MAX_OPEN_REQUESTS);
}

TEST_F(CatchupRequestsTest, FastEmptyPeerLosesToSlowerUsefulPeer)
{
    const PeerCandidate candidates[] = { { 3, TEST_TICK }, { 4, TEST_TICK } };
    getTickState(TEST_TICK, TEST_EPOCH);
    const unsigned int emptyId = open(VOTES, 3, 36000, 0);
    const unsigned int usefulId = open(VOTES, 4, 36000, 0);
    answer(3, emptyId, EndResponse::type(), sizeof(RequestResponseHeader), SECOND / 1000);
    answer(4, usefulId, BroadcastTick::type(), 36000, SECOND / 4);
    answer(4, usefulId, EndResponse::type(), sizeof(RequestResponseHeader), SECOND / 4);
    EXPECT_EQ(choosePeer(candidates, 2, TEST_TICK, 36000, NO_PEER, 1e9, SECOND / 4, SECOND), 4);

    // It gets another chance later.
    EXPECT_GT(expectedSpeed(3, 20 * SECOND, SECOND), expectedSpeed(3, SECOND, SECOND));
}

TEST_F(CatchupRequestsTest, PeerChoice)
{
    const PeerCandidate candidates[] = { { 3, TEST_TICK - 1 }, { 4, TEST_TICK }, { 5, TEST_TICK } };
    rateSpeed(3, 1e9, 0);
    rateSpeed(4, 1e6, 0);
    rateSpeed(5, 5e5, 0);
    EXPECT_EQ(choosePeer(candidates, 3, TEST_TICK, 100000, NO_PEER, 1e9, 1, SECOND), 4);
    EXPECT_EQ(choosePeer(candidates, 3, TEST_TICK, 100000, 4, 1e9, 1, SECOND), 5);
    EXPECT_EQ(choosePeer(candidates, 1, TEST_TICK, 100000, 3, 1e9, 1, SECOND), 3);
    EXPECT_EQ(choosePeer(candidates, 0, TEST_TICK, 100000, NO_PEER, 1e9, 1, SECOND), NO_PEER);

    // Load counts, and prefetch stops when everybody is busy.
    open(TICK_DATA, 4, 5000000, 1);
    EXPECT_EQ(choosePeer(candidates, 3, TEST_TICK, 100000, NO_PEER, 1e9, 1, SECOND), 5);
    open(TICK_DATA, 5, 5000000, 1);
    EXPECT_EQ(choosePeer(candidates, 3, TEST_TICK, 100000, NO_PEER, MAX_PREFETCH_WAIT_SECONDS, 1, SECOND), 3);
    EXPECT_EQ(choosePeer(candidates + 1, 2, TEST_TICK, 100000, NO_PEER, MAX_PREFETCH_WAIT_SECONDS, 1, SECOND), NO_PEER);
}

TEST_F(CatchupRequestsTest, SameTickNumberInNextEpochStartsOver)
{
    getTickState(TEST_TICK, TEST_EPOCH).votesSettled = true;
    EXPECT_TRUE(getTickState(TEST_TICK, TEST_EPOCH).votesSettled);
    EXPECT_FALSE(getTickState(TEST_TICK, TEST_EPOCH + 1).votesSettled);
}
