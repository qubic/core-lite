#pragma once

// Bookkeeping of the data requests an AUX node sends while catching up.
//
// Asking again before the first answer arrives only lengthens the send queue of the peer that answers:
// on a slow link every answer then comes too late and the node stops advancing. So each piece of data
// (part of the votes of a tick, its tick data, its transactions) has at most one live request, sent to the
// peer expected to deliver it first, and is asked again only after an incomplete answer, a closed
// connection or a timeout.
//
// Main thread only, no locks. The decision what to request is in opt_future_tick_prefetch.h.

#include <atomic>

#include "network_messages/common_def.h"
#include "network_messages/header.h"
#include "network_messages/common_response.h"
#include "network_messages/tick.h"

namespace CatchupRequests
{
constexpr unsigned int MAX_OPEN_REQUESTS = 8192; // 2^N, the slot is part of the request id
constexpr unsigned int MAX_PEERS = 1024;
constexpr unsigned int TICK_STATES = 32;         // 2^N, more than the prefetch depth
constexpr unsigned short NO_PEER = 0xffff;

// First request of a tick that is far behind the network; all missing votes follow if it does not settle the tick.
constexpr unsigned int FIRST_VOTE_REQUEST = 500;
constexpr unsigned int VOTES_PER_PART = FIRST_VOTE_REQUEST / 5;
static_assert(FIRST_VOTE_REQUEST >= QUORUM && FIRST_VOTE_REQUEST <= NUMBER_OF_COMPUTORS);
// The vote counter covers this many ticks, and a node switched to MAIN has to report complete counts.
#ifndef CATCHUP_FULL_VOTES_WITHIN_TICKS
#define CATCHUP_FULL_VOTES_WITHIN_TICKS (2 * NUMBER_OF_COMPUTORS)
#endif

constexpr unsigned int VOTE_MESSAGE_SIZE = sizeof(RequestResponseHeader) + sizeof(BroadcastTick);

constexpr double INITIAL_BYTES_PER_SECOND = 256 * 1024;
constexpr double MIN_BYTES_PER_SECOND = 8 * 1024;
constexpr unsigned int MIN_SPEED_SAMPLE_BYTES = 16 * 1024; // smaller answers measure the round trip, not the speed
constexpr double SPEED_VALID_SECONDS = 10;                 // afterwards a badly rated peer gets another chance
constexpr double MIN_TIMEOUT_SECONDS = 1;
constexpr double MAX_TIMEOUT_SECONDS = 10;
constexpr double MAX_PREFETCH_WAIT_SECONDS = 3;
constexpr double LATE_REQUEST_SECONDS = 30;
constexpr double ANSWER_PROCESSING_SECONDS = 0.02;

struct VoteMask
{
    unsigned long long words[(NUMBER_OF_COMPUTORS + 63) / 64];

    bool get(unsigned int i) const
    {
        return (words[i >> 6] >> (i & 63)) & 1;
    }

    void set(unsigned int i)
    {
        words[i >> 6] |= 1ULL << (i & 63);
    }

    void add(const VoteMask& other)
    {
        for (unsigned int i = 0; i < sizeof(words) / sizeof(words[0]); i++)
        {
            words[i] |= other.words[i];
        }
    }

    unsigned int count() const
    {
        unsigned int result = 0;
        for (unsigned int i = 0; i < NUMBER_OF_COMPUTORS; i++)
        {
            result += get(i);
        }
        return result;
    }
};

enum Kind : unsigned char
{
    VOTES = 0,
    TICK_DATA,
    TRANSACTIONS,
    KIND_COUNT
};

enum RequestState : unsigned char
{
    FREE = 0,
    LIVE,     // waiting for the answer
    ANSWERED, // answer received, but it may still be in our own request queue
    LATE      // timed out: asked elsewhere, still counted as load of the peer
};

struct OpenRequest
{
    VoteMask votes;
    unsigned long long sentAt;
    unsigned long long answeredAt;
    unsigned long long timeout;
    unsigned int id;
    unsigned int tick;
    unsigned int expectedBytes;
    unsigned int receivedBytes;
    unsigned int bytesAhead;   // already expected from the same peer when this was sent
    unsigned short peer;
    unsigned short queueMark;  // position in our request queue behind the answer
    Kind kind;
    RequestState state;
};

struct PeerLoad
{
    double bytesPerSecond; // 0 = not measured yet
    unsigned long long measuredAt;
    unsigned int openBytes;
};

struct TickState
{
    VoteMask firstVotes;
    unsigned long long retryAt[KIND_COUNT];
    unsigned int tick;
    unsigned short epoch;
    unsigned short avoidPeer[KIND_COUNT]; // last peer that did not deliver
    bool firstVotesChosen;
    bool allVotesNeeded;
    bool votesSettled;
    bool transactionsComplete;
};

// What is already on its way for one tick.
struct PendingData
{
    VoteMask votes;
    bool votesLive;
    bool tickDataLive;
    bool transactionsLive;
};

struct PeerCandidate
{
    unsigned short index;
    unsigned int reportedTick;
};

static OpenRequest openRequests[MAX_OPEN_REQUESTS];
static PeerLoad peerLoads[MAX_PEERS];
static TickState tickStates[TICK_STATES];
static unsigned int nextRequestSlot = 0;

// Read by request processors to leave the transaction requests to this code.
static std::atomic<bool> gActive{false};

static void reset()
{
    setMem(openRequests, sizeof(openRequests), 0);
    setMem(peerLoads, sizeof(peerLoads), 0);
    setMem(tickStates, sizeof(tickStates), 0);
    gActive.store(false, std::memory_order_relaxed);
}

static double toSeconds(unsigned long long duration, unsigned long long frequency)
{
    return (double)duration / (double)frequency;
}

static TickState* findTickState(unsigned int tick)
{
    TickState& state = tickStates[tick & (TICK_STATES - 1)];
    return (state.epoch && state.tick == tick) ? &state : nullptr;
}

// The epoch is part of the key because the first ticks of an epoch can repeat tick numbers of the previous one.
static TickState& getTickState(unsigned int tick, unsigned short epoch)
{
    TickState& state = tickStates[tick & (TICK_STATES - 1)];
    if (state.tick != tick || state.epoch != epoch)
    {
        setMem(&state, sizeof(state), 0);
        state.tick = tick;
        state.epoch = epoch;
        for (unsigned int kind = 0; kind < KIND_COUNT; kind++)
        {
            state.avoidPeer[kind] = NO_PEER;
        }
    }
    return state;
}

static void freeRequest(OpenRequest& request)
{
    PeerLoad& load = peerLoads[request.peer];
    if (request.state == LIVE || request.state == LATE)
    {
        load.openBytes -= request.expectedBytes;
    }
    request.state = FREE;
    request.id = 0;
}

static void rateSpeed(unsigned short peer, double bytesPerSecond, unsigned long long now)
{
    peerLoads[peer].bytesPerSecond = bytesPerSecond > MIN_BYTES_PER_SECOND ? bytesPerSecond : MIN_BYTES_PER_SECOND;
    peerLoads[peer].measuredAt = now;
}

static double expectedSpeed(unsigned short peer, unsigned long long now, unsigned long long frequency)
{
    const PeerLoad& load = peerLoads[peer];
    if (load.bytesPerSecond == 0
        || (load.bytesPerSecond < INITIAL_BYTES_PER_SECOND && toSeconds(now - load.measuredAt, frequency) > SPEED_VALID_SECONDS))
    {
        return INITIAL_BYTES_PER_SECOND;
    }
    return load.bytesPerSecond;
}

static double expectedWait(unsigned short peer, unsigned int bytes, unsigned long long now, unsigned long long frequency)
{
    return ((double)peerLoads[peer].openBytes + bytes) / expectedSpeed(peer, now, frequency);
}

// Peer expected to deliver first, or NO_PEER if all need longer than maxWait. Peers known to have the tick win over
// all others, and the peer that failed last is taken only if there is no other.
static unsigned short choosePeer(const PeerCandidate* candidates, unsigned int candidateCount, unsigned int tick, unsigned int bytes,
    unsigned short avoidPeer, double maxWait, unsigned long long now, unsigned long long frequency)
{
    unsigned short best = NO_PEER;
    unsigned int bestRank = 0;
    double bestWait = 0;
    for (unsigned int i = 0; i < candidateCount; i++)
    {
        const unsigned short peer = candidates[i].index;
        const unsigned int rank = (candidates[i].reportedTick >= tick ? 2 : 0) + (peer != avoidPeer ? 1 : 0);
        const double wait = expectedWait(peer, bytes, now, frequency);
        if (wait > maxWait)
        {
            continue;
        }
        if (best == NO_PEER || rank > bestRank || (rank == bestRank && wait < bestWait))
        {
            best = peer;
            bestRank = rank;
            bestWait = wait;
        }
    }
    return best;
}

// Registers a request and returns its id, to be used as dejavu. Never fails: a full table gives up its oldest late
// request, or the oldest of all.
static unsigned int openRequest(Kind kind, unsigned int tick, unsigned short peer, unsigned int expectedBytes, const VoteMask* votes,
    unsigned int randomBits, unsigned long long now, unsigned long long frequency)
{
    unsigned int slot = MAX_OPEN_REQUESTS;
    for (unsigned int i = 0; i < MAX_OPEN_REQUESTS; i++)
    {
        const unsigned int candidate = (nextRequestSlot + i) & (MAX_OPEN_REQUESTS - 1);
        if (openRequests[candidate].state == FREE)
        {
            slot = candidate;
            break;
        }
    }
    if (slot == MAX_OPEN_REQUESTS)
    {
        slot = 0;
        for (unsigned int i = 1; i < MAX_OPEN_REQUESTS; i++)
        {
            const bool isLate = openRequests[i].state == LATE;
            const bool isSlotLate = openRequests[slot].state == LATE;
            if (isLate != isSlotLate ? isLate : openRequests[i].sentAt < openRequests[slot].sentAt)
            {
                slot = i;
            }
        }
        freeRequest(openRequests[slot]);
    }
    nextRequestSlot = slot + 1;

    double timeout = 3 * expectedWait(peer, expectedBytes, now, frequency);
    timeout = timeout < MIN_TIMEOUT_SECONDS ? MIN_TIMEOUT_SECONDS : timeout;
    timeout = timeout > MAX_TIMEOUT_SECONDS ? MAX_TIMEOUT_SECONDS : timeout;

    OpenRequest& request = openRequests[slot];
    setMem(&request, sizeof(request), 0);
    if (votes)
    {
        request.votes = *votes;
    }
    request.id = (randomBits & ~(MAX_OPEN_REQUESTS - 1)) | slot;
    if (!request.id)
    {
        request.id = MAX_OPEN_REQUESTS; // a zero dejavu would mark the answer for relaying
    }
    request.kind = kind;
    request.tick = tick;
    request.peer = peer;
    request.expectedBytes = expectedBytes;
    request.bytesAhead = peerLoads[peer].openBytes;
    request.sentAt = now;
    request.timeout = (unsigned long long)(timeout * (double)frequency);
    request.state = LIVE;
    peerLoads[peer].openBytes += expectedBytes;
    return request.id;
}

// Called for every received packet, before it is queued. queueHead = write position of our request queue.
static void onPacket(unsigned int peer, const RequestResponseHeader* header, unsigned short queueHead, unsigned long long now, unsigned long long frequency)
{
    if (header->isDejavuZero())
    {
        return;
    }
    OpenRequest& request = openRequests[header->dejavu() & (MAX_OPEN_REQUESTS - 1)];
    if (request.id != header->dejavu() || request.peer != peer || (request.state != LIVE && request.state != LATE))
    {
        return;
    }

    const unsigned char type = header->type();
    if (type == TryAgain::type())
    {
        // The peer dropped the request.
        rateSpeed(request.peer, expectedSpeed(request.peer, now, frequency) / 2, now);
        TickState* state = findTickState(request.tick);
        if (state)
        {
            state->avoidPeer[request.kind] = request.peer;
        }
        freeRequest(request);
        return;
    }
    if (type != EndResponse::type())
    {
        request.receivedBytes += header->size();
        if (request.kind != TICK_DATA || type != BroadcastFutureTickData::type())
        {
            return;
        }
    }

    if (request.receivedBytes >= MIN_SPEED_SAMPLE_BYTES)
    {
        const double duration = toSeconds(now - request.sentAt, frequency);
        const double measured = ((double)request.bytesAhead + request.receivedBytes) / (duration > 0.001 ? duration : 0.001);
        const double previous = peerLoads[request.peer].bytesPerSecond;
        rateSpeed(request.peer, previous > 0 ? (3 * previous + measured) / 4 : measured, now);
    }
    else if (request.kind == VOTES && !request.receivedBytes && request.expectedBytes >= MIN_SPEED_SAMPLE_BYTES)
    {
        // A fast but empty answer must not make the peer look fast.
        rateSpeed(request.peer, expectedSpeed(request.peer, now, frequency) / 4, now);
    }

    if (request.state == LATE)
    {
        freeRequest(request);
        return;
    }
    peerLoads[request.peer].openBytes -= request.expectedBytes;
    request.state = ANSWERED;
    request.answeredAt = now;
    request.queueMark = queueHead + 1;
}

static void onPeerClosed(unsigned int peer)
{
    for (unsigned int i = 0; i < MAX_OPEN_REQUESTS; i++)
    {
        if (openRequests[i].state != FREE && openRequests[i].peer == peer)
        {
            freeRequest(openRequests[i]);
        }
    }
    setMem(&peerLoads[peer], sizeof(peerLoads[peer]), 0);
}

// Retires answered and timed-out requests and collects what is still on its way for the ticks from firstTick on.
static void update(unsigned int firstTick, PendingData* pending, unsigned int pendingCount, unsigned short queueHead, unsigned short queueTail,
    unsigned long long now, unsigned long long frequency)
{
    setMem(pending, pendingCount * sizeof(PendingData), 0);
    for (unsigned int i = 0; i < MAX_OPEN_REQUESTS; i++)
    {
        OpenRequest& request = openRequests[i];
        if (request.state == FREE)
        {
            continue;
        }

        TickState* state = findTickState(request.tick);
        if (request.state == LATE)
        {
            if (toSeconds(now - request.sentAt, frequency) > LATE_REQUEST_SECONDS)
            {
                freeRequest(request);
            }
            continue;
        }

        if (request.state == LIVE && now - request.sentAt > request.timeout)
        {
            request.state = LATE;
            rateSpeed(request.peer, expectedSpeed(request.peer, now, frequency) / 2, now);
            if (state)
            {
                state->avoidPeer[request.kind] = request.peer;
            }
            continue;
        }

        if (request.state == ANSWERED
            && ((unsigned short)(queueTail - request.queueMark) < 0x8000 || queueTail == queueHead)
            && toSeconds(now - request.answeredAt, frequency) > ANSWER_PROCESSING_SECONDS)
        {
            if (state)
            {
                // Only matters if something is still missing now, for example because it was not valid.
                state->avoidPeer[request.kind] = request.peer;
                if (request.kind == VOTES && request.receivedBytes >= request.expectedBytes)
                {
                    // Complete: the stored votes decide what is asked next.
                }
                else if (request.kind == VOTES && !state->allVotesNeeded)
                {
                    state->allVotesNeeded = true;
                }
                else
                {
                    // The data may not exist, so do not ask for it in a loop.
                    state->retryAt[request.kind] = now + (request.tick <= firstTick + 1 ? 1 : 3) * frequency;
                }
            }
            freeRequest(request);
            continue;
        }

        if (request.tick >= firstTick && request.tick - firstTick < pendingCount)
        {
            PendingData& data = pending[request.tick - firstTick];
            if (request.kind == VOTES)
            {
                data.votes.add(request.votes);
                data.votesLive = true;
            }
            else if (request.kind == TICK_DATA)
            {
                data.tickDataLive = true;
            }
            else
            {
                data.transactionsLive = true;
            }
        }
    }
}

// Votes to ask first: up to FIRST_VOTE_REQUEST including those we have, starting at another computor every tick.
static VoteMask chooseFirstVotes(unsigned int tick, const VoteMask& stored)
{
    VoteMask chosen = stored;
    unsigned int count = stored.count();
    for (unsigned int i = 0; i < NUMBER_OF_COMPUTORS && count < FIRST_VOTE_REQUEST; i++)
    {
        const unsigned int computor = (tick * 151 + i) % NUMBER_OF_COMPUTORS;
        if (!chosen.get(computor))
        {
            chosen.set(computor);
            count++;
        }
    }
    return chosen;
}

// Moves the next part of the missing votes into part and returns its size.
static unsigned int takeVotePart(VoteMask& missing, VoteMask& part)
{
    setMem(&part, sizeof(part), 0);
    unsigned int count = 0;
    for (unsigned int i = 0; i < NUMBER_OF_COMPUTORS && count < VOTES_PER_PART; i++)
    {
        if (missing.get(i))
        {
            part.set(i);
            missing.words[i >> 6] &= ~(1ULL << (i & 63));
            count++;
        }
    }
    return count;
}

static bool votesAgree(const Tick& a, const Tick& b)
{
    return *((unsigned long long*)&a.millisecond) == *((unsigned long long*)&b.millisecond)
        && a.prevResourceTestingDigest == b.prevResourceTestingDigest
        && a.prevSpectrumDigest == b.prevSpectrumDigest
        && a.prevUniverseDigest == b.prevUniverseDigest
        && a.transactionDigest == b.transactionDigest;
}

// True if a quorum of the stored votes agrees in everything the tick processor needs to pass the tick. Also returns
// which votes are stored.
static bool areVotesSettled(const Tick* votes, unsigned short epoch, VoteMask& stored)
{
    setMem(&stored, sizeof(stored), 0);
    const Tick* majority = nullptr;
    unsigned int lead = 0;
    for (unsigned int i = 0; i < NUMBER_OF_COMPUTORS; i++)
    {
        if (votes[i].epoch != epoch)
        {
            continue;
        }
        stored.set(i);
        if (!lead)
        {
            majority = &votes[i];
            lead = 1;
        }
        else if (votesAgree(votes[i], *majority))
        {
            lead++;
        }
        else
        {
            lead--;
        }
    }
    if (!majority)
    {
        return false;
    }

    unsigned int agreeing = 0;
    for (unsigned int i = 0; i < NUMBER_OF_COMPUTORS; i++)
    {
        if (stored.get(i) && votesAgree(votes[i], *majority))
        {
            agreeing++;
        }
    }
    return agreeing >= QUORUM;
}

// Votes to request now for one tick, given what is stored and on its way.
static VoteMask chooseMissingVotes(TickState& state, const VoteMask& stored, const PendingData& pending, bool isFirstRequestLimited)
{
    if (isFirstRequestLimited && !state.allVotesNeeded && !state.firstVotesChosen)
    {
        state.firstVotes = chooseFirstVotes(state.tick, stored);
        state.firstVotesChosen = true;
    }

    const bool isLimited = isFirstRequestLimited && !state.allVotesNeeded;
    VoteMask missing;
    unsigned int count = 0;
    setMem(&missing, sizeof(missing), 0);
    for (unsigned int i = 0; i < NUMBER_OF_COMPUTORS; i++)
    {
        if (!stored.get(i) && !pending.votes.get(i) && (!isLimited || state.firstVotes.get(i)))
        {
            missing.set(i);
            count++;
        }
    }
    if (isLimited && !count && !pending.votesLive)
    {
        // The first votes are all here and did not settle the tick.
        state.allVotesNeeded = true;
        return chooseMissingVotes(state, stored, pending, isFirstRequestLimited);
    }
    return missing;
}
}
