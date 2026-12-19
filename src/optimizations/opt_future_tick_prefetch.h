#pragma once

// Future-tick prefetch: when the node is behind the network, request tickData,
// votes (quorum tick), and transactions for ticks ahead of system.tick+1
// in parallel — instead of only requesting +1 and +2 (upstream behavior).
//
// During catch-up the node processes ticks in fast succession; without this
// optimization each tick stalls waiting for the next tickData/votes/txs to
// arrive (one peer RTT per tick). Requesting many ticks ahead at once lets
// the data pipeline in while the ticker is busy with earlier ticks.
//
// Prefetch depth is dynamic: scales with how far behind we are (capped at
// CATCHUP_MAX_PREFETCH). When in sync (ticksBehind < 2), behaves like
// upstream — only requests +1 and +2.
//
// Called from the main loop in place of the upstream "request +1 / +2" block.
// Requires Peer::peerReportedTick to be maintained at message-receive sites.

#if USE_FUTURE_TICK_PREFETCH

namespace opt_future_tick_prefetch {

constexpr unsigned int CATCHUP_MAX_PREFETCH = 20;
static_assert(CATCHUP_MAX_PREFETCH < CatchupRequests::TICK_STATES);
// Only an estimate for choosing a peer and a timeout.
constexpr unsigned int AVERAGE_TRANSACTION_SIZE = 400;

// Returns the highest tick number any connected peer has reported via
// votes/tickData (i.e. an estimate of the network tip).
static unsigned int estimateNetworkTip()
{
    unsigned int networkTipTick = 0;
    for (unsigned int i = 0; i < NUMBER_OF_OUTGOING_CONNECTIONS + NUMBER_OF_INCOMING_CONNECTIONS; i++)
    {
        if (peers[i].tcp4Protocol && peers[i].isConnectedAccepted && !peers[i].isClosing)
        {
            if (peers[i].peerReportedTick > networkTipTick)
            {
                networkTipTick = peers[i].peerReportedTick;
            }
        }
    }
    return networkTipTick;
}

// Compute how many ticks ahead to prefetch.
// When in sync, returns 2 (matches upstream behavior).
static unsigned int computePrefetchDepth()
{
    const unsigned int networkTipTick = estimateNetworkTip();
    const unsigned int ticksBehind = networkTipTick > system.tick
        ? (networkTipTick - system.tick) : 0;
    if (ticksBehind < 2) return 2;
    if (ticksBehind < CATCHUP_MAX_PREFETCH) return ticksBehind;
    return CATCHUP_MAX_PREFETCH;
}

// Request tickData for ticks +2..+depth that we don't have yet.
// Caller must NOT hold ts.tickData lock; this function acquires/releases it internally.
static void requestFutureTickData(unsigned int prefetchDepth)
{
    ts.tickData.acquireLock();
    for (unsigned int d = 2; d <= prefetchDepth; d++)
    {
        const unsigned int futureTick = system.tick + d;
        if (!ts.tickInCurrentEpochStorage(futureTick)) break;
        if (ts.tickData[futureTick - system.initialTick].epoch != system.epoch)
        {
            requestedTickData.header.randomizeDejavu();
            requestedTickData.requestTickData.requestedTickData.tick = futureTick;
            pushPreferringAtOrAbove(&requestedTickData.header, futureTick);
        }
    }
    ts.tickData.releaseLock();
}

// Request quorum tick (votes) for ticks +2..+depth.
static void requestFutureQuorumTicks(unsigned int prefetchDepth)
{
    for (unsigned int d = 2; d <= prefetchDepth; d++)
    {
        const unsigned int futureTick = system.tick + d;
        if (!ts.tickInCurrentEpochStorage(futureTick)) break;
        requestedQuorumTick.header.randomizeDejavu();
        requestedQuorumTick.requestQuorumTick.quorumTick.tick = futureTick;
        setMem(&requestedQuorumTick.requestQuorumTick.quorumTick.voteFlags,
               sizeof(requestedQuorumTick.requestQuorumTick.quorumTick.voteFlags), 0);
        const Tick* tsCompTicks = ts.ticks.getByTickInCurrentEpoch(futureTick);
        for (unsigned int i = 0; i < NUMBER_OF_COMPUTORS; i++)
        {
            if (tsCompTicks[i].epoch == system.epoch)
            {
                requestedQuorumTick.requestQuorumTick.quorumTick.voteFlags[i >> 3] |= (1 << (i & 7));
            }
        }
        pushPreferringAtOrAbove(&requestedQuorumTick.header, futureTick);
    }
}

// During catch-up, request all transactions for future ticks that already have tickData.
// Caller must NOT hold ts.tickData lock; this function acquires/releases it internally.
// Mutates requestedTickTransactions (resets .tick to 0 at the end).
static void requestFutureTickTransactions(unsigned int prefetchDepth)
{
    if (prefetchDepth <= 2) return;
    // Serialize all access to the shared requestedTickTransactions global with the tick
    // processor (which mutates .tick/.transactionFlags under this lock). Without it, the
    // push() copy below races a concurrent writer and emits a malformed frame. Acquire it
    // before ts.tickData to match the main loop's lock order (requestedTickTransactionsLock
    // -> ts.tickData) and avoid a deadlock.
    LockGuard rttGuard(requestedTickTransactionsLock);
    ts.tickData.acquireLock();
    for (unsigned int d = 2; d <= prefetchDepth; d++)
    {
        const unsigned int futureTick = system.tick + d;
        if (!ts.tickInCurrentEpochStorage(futureTick)) break;
        if (ts.tickData[futureTick - system.initialTick].epoch == system.epoch)
        {
            // Request only txs not yet stored (offset==0); requesting all re-sends the whole tick each round.
            const TickData& td = ts.tickData[futureTick - system.initialTick];
            const unsigned long long* offsets = ts.tickTransactionOffsets.getByTickInCurrentEpoch(futureTick);
            setMem(requestedTickTransactions.requestedTickTransactions.transactionFlags,
                   sizeof(requestedTickTransactions.requestedTickTransactions.transactionFlags), 0xff);
            bool anyMissing = false;
            for (unsigned int i = 0; i < NUMBER_OF_TRANSACTIONS_PER_TICK; i++)
            {
                if (!offsets[i] && !isZero(td.transactionDigests[i]))
                {
                    requestedTickTransactions.requestedTickTransactions.transactionFlags[i >> 3] &= ~(1 << (i & 7));
                    anyMissing = true;
                }
            }
            if (!anyMissing)
                continue;
            requestedTickTransactions.header.randomizeDejavu();
            requestedTickTransactions.requestedTickTransactions.tick = futureTick;
            pushPreferringAtOrAbove(&requestedTickTransactions.header, futureTick);
        }
    }
    ts.tickData.releaseLock();
    requestedTickTransactions.requestedTickTransactions.tick = 0;
}

// Sends one request to the peer expected to answer first. Returns false if no peer can take it now.
static bool sendCatchupRequest(CatchupRequests::Kind kind, RequestResponseHeader* header, unsigned int tick, unsigned int expectedBytes,
    const CatchupRequests::VoteMask* votes, const CatchupRequests::PeerCandidate* candidates, unsigned int candidateCount, bool isUrgent,
    unsigned short avoidPeer, unsigned long long now)
{
    const double maxWait = isUrgent ? 1e9 : CatchupRequests::MAX_PREFETCH_WAIT_SECONDS;
    const unsigned short peer = CatchupRequests::choosePeer(candidates, candidateCount, tick, expectedBytes, avoidPeer, maxWait, now, frequency);
    if (peer == CatchupRequests::NO_PEER)
    {
        return false;
    }
    header->randomizeDejavu();
    header->setDejavu(CatchupRequests::openRequest(kind, tick, peer, expectedBytes, votes, header->dejavu(), now, frequency));
    push(&peers[peer], header);
    return true;
}

// Tick data is hashed and scanned in this copy, to hold the ts.tickData lock for the copy only. Main thread only.
static TickData tickDataCopy;

static void copyStoredTickData(unsigned int tick)
{
    ts.tickData.acquireLock();
    copyMem(&tickDataCopy, &ts.tickData[tick - system.initialTick], sizeof(TickData));
    ts.tickData.releaseLock();
}

// Next tick only: true if the stored tick data is the one the quorum voted for.
static bool isNextTickDataConfirmed(unsigned int tick, const m256i& target)
{
    static unsigned int confirmedTick = 0;
    static m256i confirmedDigest = m256i::zero();

    if (confirmedTick == tick && confirmedDigest == target)
    {
        return true;
    }
    copyStoredTickData(tick);
    m256i digest;
    KangarooTwelve(&tickDataCopy, sizeof(TickData), &digest, sizeof(digest));
    if (digest != target)
    {
        return false;
    }
    confirmedTick = tick;
    confirmedDigest = target;
    return true;
}

// AUX catch-up: requests what is missing for system.tick..+depth, each piece once (see opt_catchup_requests.h).
// Replaces the periodic fan-out of the main loop while it is active.
static void requestMissingData(unsigned int prefetchDepth, unsigned int networkTipTick)
{
    using namespace CatchupRequests;

    static PendingData pending[CATCHUP_MAX_PREFETCH + 1];
    static decltype(requestedTickTransactions) transactionRequest;
    static unsigned int lastTick = 0;
    static unsigned long long lastTickChange = 0;

    const unsigned long long now = __rdtsc();
    const unsigned int currentTick = system.tick;
    const unsigned short epoch = system.epoch;
    if (lastTick != currentTick)
    {
        lastTick = currentTick;
        lastTickChange = now;
    }
    const bool isStuck = now - lastTickChange > 2 * frequency;

    update(currentTick, pending, CATCHUP_MAX_PREFETCH + 1, ::requestQueueElementHead, ::requestQueueElementTail, now, frequency);

    PeerCandidate candidates[NUMBER_OF_OUTGOING_CONNECTIONS + NUMBER_OF_INCOMING_CONNECTIONS];
    unsigned int candidateCount = 0;
    for (unsigned int i = 0; i < NUMBER_OF_OUTGOING_CONNECTIONS + NUMBER_OF_INCOMING_CONNECTIONS; i++)
    {
        if (peers[i].tcp4Protocol && peers[i].isConnectedAccepted && !peers[i].isClosing
            && (i < NUMBER_OF_REGULAR_OUTGOING_CONNECTIONS || peers[i].exchangedPublicPeers)
            && peers[i].dataToTransmitSize < BUFFER_SIZE / 2)
        {
            candidates[candidateCount++] = { (unsigned short)i, peers[i].peerReportedTick };
        }
    }

    for (unsigned int d = 0; d <= prefetchDepth; d++)
    {
        const unsigned int tick = currentTick + d;
        if (!ts.tickInCurrentEpochStorage(tick))
        {
            break;
        }
        TickState& state = getTickState(tick, epoch);
        const bool isUrgent = d <= 1;

        // Tick data
        bool isTickDataStored = false;
        if (d >= 1)
        {
            bool isTickDataNeeded = false;
            ts.tickData.acquireLock();
            const unsigned short storedEpoch = ts.tickData[tick - system.initialTick].epoch;
            ts.tickData.releaseLock();
            isTickDataStored = storedEpoch == epoch;
            if (d == 1 && targetNextTickDataDigestIsKnown)
            {
                const m256i target = targetNextTickDataDigest;
                isTickDataNeeded = !isZero(target) && storedEpoch != INVALIDATED_TICK_DATA
                    && !(isTickDataStored && isNextTickDataConfirmed(tick, target));
            }
            else
            {
                isTickDataNeeded = !isTickDataStored && storedEpoch != INVALIDATED_TICK_DATA;
            }

            if (isTickDataNeeded)
            {
                state.transactionsComplete = false;
                if (!pending[d].tickDataLive && now >= state.retryAt[TICK_DATA])
                {
                    requestedTickData.requestTickData.requestedTickData.tick = tick;
                    sendCatchupRequest(TICK_DATA, &requestedTickData.header, tick, sizeof(RequestResponseHeader) + sizeof(BroadcastFutureTickData),
                        nullptr, candidates, candidateCount, isUrgent, state.avoidPeer[TICK_DATA], now);
                }
            }
        }

        // Votes. A quorum that agrees with each other can still disagree with this node, and then every vote counts.
        const bool isTallyShort = d == 0 && gTickTotalNumberOfComputors > 0 && gTickNumberOfComputors < QUORUM;
        const bool isEveryVoteNeeded = isTallyShort || (isUrgent && isStuck);
        if (!state.votesSettled || isEveryVoteNeeded)
        {
            VoteMask stored;
            state.votesSettled = areVotesSettled(ts.ticks.getByTickInCurrentEpoch(tick), epoch, stored);
            state.allVotesNeeded |= isEveryVoteNeeded;
            if ((!state.votesSettled || isEveryVoteNeeded) && now >= state.retryAt[VOTES])
            {
                const bool isFarBehind = networkTipTick > tick + CATCHUP_FULL_VOTES_WITHIN_TICKS;
                VoteMask missing = chooseMissingVotes(state, stored, pending[d], isFarBehind);
                VoteMask part;
                while (const unsigned int count = takeVotePart(missing, part))
                {
                    requestedQuorumTick.requestQuorumTick.quorumTick.tick = tick;
                    unsigned char* voteFlags = requestedQuorumTick.requestQuorumTick.quorumTick.voteFlags;
                    setMem(voteFlags, sizeof(requestedQuorumTick.requestQuorumTick.quorumTick.voteFlags), 0xff);
                    for (unsigned int i = 0; i < NUMBER_OF_COMPUTORS; i++)
                    {
                        if (part.get(i))
                        {
                            voteFlags[i >> 3] &= ~(1 << (i & 7));
                        }
                    }
                    if (!sendCatchupRequest(VOTES, &requestedQuorumTick.header, tick, count * VOTE_MESSAGE_SIZE, &part,
                        candidates, candidateCount, isUrgent, state.avoidPeer[VOTES], now))
                    {
                        break;
                    }
                }
            }
        }

        // Transactions
        if (d >= 1)
        {
            unsigned char* transactionFlags = transactionRequest.requestedTickTransactions.transactionFlags;
            unsigned int missingCount = 0;
            {
                // The tick processor also finds stored transactions that do not match the tick data.
                LockGuard guard(requestedTickTransactionsLock);
                if (d == 1 && requestedTickTransactions.requestedTickTransactions.tick)
                {
                    if (requestedTickTransactions.requestedTickTransactions.tick == tick)
                    {
                        copyMem(transactionFlags, requestedTickTransactions.requestedTickTransactions.transactionFlags, NUMBER_OF_TRANSACTIONS_PER_TICK / 8);
                        for (unsigned int i = 0; i < NUMBER_OF_TRANSACTIONS_PER_TICK; i++)
                        {
                            missingCount += !(transactionFlags[i >> 3] & (1 << (i & 7)));
                        }
                    }
                    requestedTickTransactions.requestedTickTransactions.tick = 0;
                }
            }
            if (!missingCount && isTickDataStored && !state.transactionsComplete)
            {
                setMem(transactionFlags, NUMBER_OF_TRANSACTIONS_PER_TICK / 8, 0xff);
                copyStoredTickData(tick);
                const unsigned long long* offsets = ts.tickTransactionOffsets.getByTickInCurrentEpoch(tick);
                for (unsigned int i = 0; i < NUMBER_OF_TRANSACTIONS_PER_TICK; i++)
                {
                    if (!isZero(tickDataCopy.transactionDigests[i]) && !offsets[i]
                        && !FastTxWindow::lookup(tick, tickDataCopy.transactionDigests[i], currentTick))
                    {
                        transactionFlags[i >> 3] &= ~(1 << (i & 7));
                        missingCount++;
                    }
                }
                state.transactionsComplete = !missingCount;
            }
            if (missingCount && !pending[d].transactionsLive && now >= state.retryAt[TRANSACTIONS])
            {
                transactionRequest.header.setSize<sizeof(transactionRequest)>();
                transactionRequest.header.setType(RequestTickTransactions::type());
                transactionRequest.requestedTickTransactions.tick = tick;
                sendCatchupRequest(TRANSACTIONS, &transactionRequest.header, tick, missingCount * AVERAGE_TRANSACTION_SIZE, nullptr,
                    candidates, candidateCount, isUrgent, state.avoidPeer[TRANSACTIONS], now);
            }
        }
    }
}

} // namespace opt_future_tick_prefetch

#endif // USE_FUTURE_TICK_PREFETCH
