#pragma once

// AVX-512 mutation walk for bpp9000 networks of up to 128 neurons. Eight walk steps run side by side, one per bit of a
// byte, so a trit plane of all neurons and lanes is two zmm registers and one byte permute fetches 64 sources for every
// lane. The few links that differ between lanes are fetched apart and permuted into place. A lane that finishes takes
// the next step at once. Ratings and networks equal those of the one-step-at-a-time walk.

#ifdef __AVX512F__

namespace score_engine
{

template<typename Params>
struct Bpp9000LaneWalk
{
    static constexpr unsigned int population = (unsigned int)Params::populationThreshold;
    static constexpr unsigned int windowWidth = (unsigned int)Params::windowWidth;
    static constexpr unsigned int lutSize = 9;
    static constexpr unsigned int slots = 2;
    static constexpr unsigned int halves = population / 64;
    static constexpr unsigned int lanes = 8;
    static constexpr unsigned int allLanes = (1u << lanes) - 1;
    static constexpr unsigned int blockTicks = 64;
    // The last tick whose emit still counts.
    static constexpr unsigned int lastTick = (unsigned int)Params::maxNumberOfTicks - 1;
    static constexpr unsigned int numberOfSteps = (unsigned int)Params::numberOfMutations;
    static constexpr unsigned int numberOfLinks = population * slots;
    static constexpr unsigned int outputNeuron = 0;  // the low byte of a plane's first register
    static constexpr unsigned int advanceThreshold = BPP9000_ADVANCE_THRESHOLD;
    static constexpr unsigned int noBound = 0xFFFFFFFFU;
    // One block can run up to 63 emits past the last graded one.
    static constexpr unsigned int streamWords = (unsigned int)(Params::sequenceLength / 64 + 3);

    static constexpr bool supported = population <= 128 && population % 64 == 0 && Params::numberOfNeighbors == slots;

    struct Lane
    {
        bool sliding;
        bool guessed;              // accepted in advance, undone if the lane times out
        unsigned int step;
        unsigned int frame;        // frame being graded, the first one until sliding is set
        unsigned int ticks;
        unsigned int emits;
        unsigned int wrong;        // wrong emits of the frame so far
        unsigned int doomBound;    // a first frame with more wrong emits than this is rejected
        unsigned int anchorTicks;  // where the copy in anchor0 / anchor1 was taken
        unsigned int anchorEmits;
        unsigned int nextAnchor;
        Rating cur;                // rating the step is judged against
    };

    // Everything below is loaded 64 bytes at a time, so the struct is placed on a cache-line start.
    unsigned char plane0[128];
    unsigned char plane1[128];
    unsigned char anchor0[128];
    unsigned char anchor1[128];
    // Bit l of byte n: neuron n can reach the output neuron in lane l.
    unsigned char reach[128];
    // Entry e, plane p of each neuron's LUT, 0x00 or 0xFF.
    unsigned char lut[halves][lutSize][2][64];
    // 1 << value for each LUT entry.
    unsigned char lutValue[halves][lutSize][64];
    unsigned char baseWire[slots][128];

    // Patched links, one byte each: the source in baseWire, then per alternate source the lanes using it.
    static constexpr unsigned int maxPatches = population * slots;
    static constexpr unsigned int maxPatchRegs = maxPatches / 64;
    static constexpr unsigned int maxAlternates = 8;
    unsigned char patchBase[maxPatches];
    unsigned char patchWire[maxAlternates][maxPatches];
    unsigned char patchMask[maxAlternates][maxPatches];
    // Moves a register of patched links to their place in a slot: own index keeps the byte, 64 + i takes patch i.
    unsigned char patchPlace[maxPatchRegs][slots][128];
    unsigned char identityBytes[64];
    unsigned int patchRegs;
    unsigned int patchAlternates;

    unsigned char laneWire[lanes][slots][128];
    // baseWire as it was when the lane started.
    unsigned char laneBase[lanes][slots][128];
    unsigned long long laneReach[lanes][2];
    // Output neuron per tick of a block, 4 bytes written per tick.
    unsigned char out0[128];
    unsigned char out1[128];
    unsigned long long emitBits[lanes][streamWords];
    unsigned long long targetBits[streamWords];
    // Targets no emit can match.
    unsigned long long targetNever[streamWords];

    Lane lane[lanes];
    unsigned int activeLanes;

    // The network in baseWire and the step to start next, every running lane assumed rejected unless guessed.
    Rating cur;
    unsigned int nextStep;
    unsigned int shiftLimit;

    static __m512i load(const void* p)
    {
        return _mm512_loadu_si512(p);
    }

    static void store(void* p, __m512i v)
    {
        _mm512_storeu_si512(p, v);
    }

    static unsigned int popcount(unsigned long long v)
    {
        return (unsigned int)_mm_popcnt_u64(v);
    }

    // One block of ticks for all lanes.
    template<unsigned int regs, unsigned int alternates>
    void runBlock()
    {
        __m512i p0[2];
        __m512i p1[2];
        for (unsigned int h = 0; h < 2; ++h)
        {
            p0[h] = load(plane0 + 64 * h);
            p1[h] = load(plane1 + 64 * h);
        }
        for (unsigned int t = 0; t < blockTicks; ++t)
        {
            __m512i patched0[regs];
            __m512i patched1[regs];
            for (unsigned int r = 0; r < regs; ++r)
            {
                const __m512i wire = load(patchBase + 64 * r);
                patched0[r] = _mm512_permutex2var_epi8(p0[0], wire, p0[1]);
                patched1[r] = _mm512_permutex2var_epi8(p1[0], wire, p1[1]);
                for (unsigned int k = 0; k < alternates; ++k)
                {
                    const __m512i alt = load(patchWire[k] + 64 * r);
                    const __m512i mask = load(patchMask[k] + 64 * r);
                    patched0[r] = _mm512_ternarylogic_epi64(patched0[r], _mm512_permutex2var_epi8(p0[0], alt, p0[1]), mask, 0xD8);
                    patched1[r] = _mm512_ternarylogic_epi64(patched1[r], _mm512_permutex2var_epi8(p1[0], alt, p1[1]), mask, 0xD8);
                }
            }
            __m512i n[2][2];
            for (unsigned int h = 0; h < halves; ++h)
            {
                __m512i s0[slots];
                __m512i s1[slots];
                for (unsigned int j = 0; j < slots; ++j)
                {
                    const __m512i wire = load(baseWire[j] + 64 * h);
                    s0[j] = _mm512_permutex2var_epi8(p0[0], wire, p0[1]);
                    s1[j] = _mm512_permutex2var_epi8(p1[0], wire, p1[1]);
                    for (unsigned int r = 0; r < regs; ++r)
                    {
                        const __m512i place = load(patchPlace[r][j] + 64 * h);
                        s0[j] = _mm512_permutex2var_epi8(s0[j], place, patched0[r]);
                        s1[j] = _mm512_permutex2var_epi8(s1[j], place, patched1[r]);
                    }
                }
                for (unsigned int p = 0; p < 2; ++p)
                {
                    __m512i v;
                    for (unsigned int b = 0; b < 3; ++b)
                    {
                        const __m512i x = load(lut[h][3 * b][p]);
                        const __m512i y = load(lut[h][3 * b + 1][p]);
                        const __m512i z = load(lut[h][3 * b + 2][p]);
                        // A source's plane 0 and plane 1 are never both set.
                        const __m512i e = _mm512_ternarylogic_epi64(_mm512_ternarylogic_epi64(s0[0], y, x, 0xCA), s1[0], z, 0xB8);
                        if (b == 0)
                        {
                            v = e;
                        }
                        else
                        {
                            v = _mm512_ternarylogic_epi64((b == 1) ? s0[1] : s1[1], e, v, 0xCA);
                        }
                    }
                    n[p][h] = v;
                }
            }
            for (unsigned int h = 0; h < halves; ++h)
            {
                p0[h] = n[0][h];
                p1[h] = n[1][h];
            }
            _mm_storeu_si32(out0 + t, _mm512_castsi512_si128(p0[0]));
            _mm_storeu_si32(out1 + t, _mm512_castsi512_si128(p1[0]));
        }
        for (unsigned int h = 0; h < 2; ++h)
        {
            store(plane0 + 64 * h, p0[h]);
            store(plane1 + 64 * h, p1[h]);
        }
    }

    static unsigned long long lowBits(unsigned int n)
    {
        return (n >= 64) ? ~0ULL : ((1ULL << n) - 1ULL);
    }

    static unsigned long long bitsAt(const unsigned long long* words, unsigned int pos)
    {
        const unsigned int w = pos >> 6;
        const unsigned int s = pos & 63;
        return (words[w] >> s) | ((words[w + 1] << 1) << (63 - s));
    }

    // Appends bits at the end pos of a stream, clears what follows in both words.
    static void putBits(unsigned long long* words, unsigned int pos, unsigned long long bits)
    {
        const unsigned int w = pos >> 6;
        const unsigned int s = pos & 63;
        words[w] = (words[w] & ((1ULL << s) - 1ULL)) | (bits << s);
        words[w + 1] = (bits >> 1) >> (63 - s);
    }

    // Wrong emits among emits [from, to) of a lane.
    unsigned int wrongEmits(unsigned int l, unsigned int from, unsigned int to) const
    {
        unsigned int sum = 0;
        while (from < to)
        {
            const unsigned long long wrong = (bitsAt(emitBits[l], from) ^ bitsAt(targetBits, from)) | bitsAt(targetNever, from);
            sum += popcount(wrong & lowBits(to - from));
            from += 64;
        }
        return sum;
    }

    template<typename Engine>
    void buildTables(const Engine& e)
    {
        setMem(lut, sizeof(lut), 0);
        for (unsigned int n = 0; n < population; ++n)
        {
            for (unsigned int i = 0; i < lutSize; ++i)
            {
                const unsigned char v = e.curLut[n * lutSize + i];
                lut[n >> 6][i][0][n & 63] = (v & 1) ? 0xFF : 0;
                lut[n >> 6][i][1][n & 63] = (v & 2) ? 0xFF : 0;
                lutValue[n >> 6][i][n & 63] = (unsigned char)(1u << v);
            }
        }
        setMem(targetBits, sizeof(targetBits), 0);
        setMem(targetNever, sizeof(targetNever), 0);
        for (unsigned int i = 0; i < (unsigned int)Params::sequenceLength; ++i)
        {
            targetBits[i >> 6] |= (unsigned long long)(e.targetOutputs[i] & 1) << (i & 63);
            targetNever[i >> 6] |= (unsigned long long)(e.targetOutputs[i] > 1) << (i & 63);
        }
        setMem(baseWire, sizeof(baseWire), 0);
        for (unsigned int i = 0; i < 64; ++i)
        {
            identityBytes[i] = (unsigned char)i;
        }
        for (unsigned int n = 0; n < population; ++n)
        {
            baseWire[0][n] = (unsigned char)e.neighborIndices[n * slots];
            baseWire[1][n] = (unsigned char)e.neighborIndices[n * slots + 1];
        }
    }

    // Neurons the output neuron depends on, directly or through others.
    static void findReach(unsigned char (*wire)[128], unsigned long long* out)
    {
        unsigned char stack[population];
        unsigned int top = 0;
        out[0] = 0;
        out[1] = 0;
        out[outputNeuron >> 6] |= 1ULL << (outputNeuron & 63);
        stack[top++] = (unsigned char)outputNeuron;
        while (top > 0)
        {
            const unsigned int n = stack[--top];
            for (unsigned int j = 0; j < slots; ++j)
            {
                const unsigned int src = wire[j][n];
                const unsigned long long bit = 1ULL << (src & 63);
                stack[top] = (unsigned char)src;
                top += (out[src >> 6] & bit) ? 0 : 1;
                out[src >> 6] |= bit;
            }
        }
    }

    // Every value the output neuron can ever take, as bits 1 << value. Never misses one, may name too many.
    unsigned int possibleOutputs(unsigned char (*wire)[128])
    {
        __m512i can[2];
        can[0] = can[1] = _mm512_set1_epi8(1 << 2);
        for (;;)
        {
            __m512i next[2] = { can[0], can[1] };
            for (unsigned int h = 0; h < halves; ++h)
            {
                const __m512i a = _mm512_permutex2var_epi8(can[0], load(wire[0] + 64 * h), can[1]);
                const __m512i b = _mm512_permutex2var_epi8(can[0], load(wire[1] + 64 * h), can[1]);
                for (unsigned int i = 0; i < lutSize; ++i)
                {
                    const __mmask64 canA = _mm512_test_epi8_mask(a, _mm512_set1_epi8((char)(1u << (i % 3))));
                    const __mmask64 both = _mm512_mask_test_epi8_mask(canA, b, _mm512_set1_epi8((char)(1u << (i / 3))));
                    next[h] = _mm512_or_si512(next[h], _mm512_maskz_loadu_epi8(both, lutValue[h][i]));
                }
            }
            const __m512i grown = _mm512_or_si512(_mm512_xor_si512(next[0], can[0]), _mm512_xor_si512(next[1], can[1]));
            can[0] = next[0];
            can[1] = next[1];
            if (_mm512_test_epi64_mask(grown, grown) == 0)
            {
                return (unsigned int)_mm_cvtsi128_si32(_mm512_castsi512_si128(can[0])) & 7;
            }
        }
    }

    // Wrong emits of a frame whose emits all have the same value.
    unsigned int wrongIfConstant(unsigned int value, unsigned int frame) const
    {
        const unsigned long long emits = (value != 0) ? ~0ULL : 0ULL;
        unsigned int sum = 0;
        for (unsigned int i = 0; i < windowWidth; i += 64)
        {
            const unsigned long long wrong = (emits ^ bitsAt(targetBits, frame + i)) | bitsAt(targetNever, frame + i);
            sum += popcount(wrong & lowBits(windowWidth - i));
        }
        return sum;
    }

    static bool sameWiring(unsigned char (*a)[128], unsigned char (*b)[128], const unsigned long long* where)
    {
        unsigned long long diff = 0;
        for (unsigned int h = 0; h < halves; ++h)
        {
            for (unsigned int j = 0; j < slots; ++j)
            {
                diff |= _mm512_cmpneq_epi8_mask(load(a[j] + 64 * h), load(b[j] + 64 * h)) & where[h];
            }
        }
        return diff == 0;
    }

    template<typename Engine>
    void mutate(const Engine& e, unsigned int step, unsigned int L, unsigned char (*wire)[128])
    {
        constexpr unsigned long long seedsPerStep = Engine::mutationSeedCount / Engine::numberOfMutations;
        for (unsigned int i = 0; i < L; ++i)
        {
            const unsigned long long seed = e.mutationSeed[step * seedsPerStep + i];
            const unsigned int link = (unsigned int)(seed % numberOfLinks);
            unsigned int target = (unsigned int)((seed / numberOfLinks) % population);
            unsigned char& source = wire[link % slots][link / slots];
            if (target == source)
            {
                target = (target + 1) % population;
            }
            source = (unsigned char)target;
        }
    }

    static __m512i laneBit(unsigned int l)
    {
        return _mm512_set1_epi8((char)(1u << l));
    }

    // Replaces the bits of p selected by bit with those of v.
    static void setLane(void* p, __m512i bit, __m512i v)
    {
        store(p, _mm512_ternarylogic_epi64(bit, v, load(p), 0xCA));
    }

    // Starts lane l on the wiring in laneWire[l] from every neuron UNKNOWN.
    void startLane(unsigned int l, unsigned int step, unsigned int doomBound)
    {
        const __m512i bit = laneBit(l);
        for (unsigned int h = 0; h < halves; ++h)
        {
            setLane(plane0 + 64 * h, bit, _mm512_setzero_si512());
            setLane(plane1 + 64 * h, bit, bit);
            setLane(reach + 64 * h, bit, _mm512_maskz_mov_epi8(laneReach[l][h], bit));
        }
        Lane& a = lane[l];
        a.sliding = false;
        a.guessed = false;
        a.step = step;
        a.frame = cur.shift;
        a.ticks = 0;
        a.emits = 0;
        a.wrong = 0;
        a.doomBound = doomBound;
        a.anchorTicks = 0;
        a.anchorEmits = 0;
        a.nextAnchor = blockTicks;
        a.cur = cur;
        activeLanes |= 1u << l;
        takeAnchor(l);
    }

    void takeAnchor(unsigned int l)
    {
        const __m512i bit = laneBit(l);
        for (unsigned int h = 0; h < halves; ++h)
        {
            setLane(anchor0 + 64 * h, bit, load(plane0 + 64 * h));
            setLane(anchor1 + 64 * h, bit, load(plane1 + 64 * h));
        }
    }

    // Lanes whose neurons that matter are all back at their anchor.
    unsigned int loopedLanes() const
    {
        __m512i diff = _mm512_setzero_si512();
        for (unsigned int h = 0; h < halves; ++h)
        {
            const __m512i d0 = _mm512_xor_si512(load(plane0 + 64 * h), load(anchor0 + 64 * h));
            const __m512i d1 = _mm512_xor_si512(load(plane1 + 64 * h), load(anchor1 + 64 * h));
            diff = _mm512_or_si512(diff, _mm512_ternarylogic_epi64(d0, d1, load(reach + 64 * h), 0xA8));
        }
        unsigned long long d = (unsigned long long)_mm512_reduce_or_epi64(diff);
        d |= d >> 32;
        d |= d >> 16;
        d |= d >> 8;
        return ~(unsigned int)d & activeLanes;
    }

    // Rebuilds the patches of the running lanes against baseWire.
    void buildPatches()
    {
        patchRegs = 1;
        patchAlternates = 1;
        setMem(patchMask, sizeof(patchMask), 0);
        const __m512i identity = load(identityBytes);
        unsigned char patchOf[slots][128];
        unsigned char alternates[maxPatches];
        for (unsigned int i = 0; i < maxPatchRegs * slots * 2; ++i)
        {
            store(patchPlace[0][0] + 64 * i, identity);
        }
        unsigned long long known[slots][2] = {};
        unsigned int count = 0;
        for (unsigned int m = activeLanes; m != 0; m &= m - 1)
        {
            const unsigned int l = (unsigned int)_tzcnt_u32(m);
            for (unsigned int i = 0; i < slots * halves; ++i)
            {
                const unsigned int j = i / halves;
                const unsigned int h = i % halves;
                unsigned long long diff = _mm512_cmpneq_epi8_mask(load(laneWire[l][j] + 64 * h), load(baseWire[j] + 64 * h))
                    & laneReach[l][h];
                for (; diff != 0; diff &= diff - 1)
                {
                    const unsigned int n = 64 * h + (unsigned int)_tzcnt_u64(diff);
                    const unsigned char source = laneWire[l][j][n];
                    if (((known[j][h] >> (n & 63)) & 1) == 0)
                    {
                        known[j][h] |= 1ULL << (n & 63);
                        patchOf[j][n] = (unsigned char)count;
                        patchBase[count] = baseWire[j][n];
                        patchPlace[count >> 6][j][n] = (unsigned char)(64 + (count & 63));
                        alternates[count] = 0;
                        ++count;
                    }
                    const unsigned int e = patchOf[j][n];
                    unsigned int k = 0;
                    while (k < alternates[e] && patchWire[k][e] != source)
                    {
                        ++k;
                    }
                    if (k == alternates[e])
                    {
                        patchWire[k][e] = source;
                        alternates[e] = (unsigned char)(k + 1);
                        patchAlternates = (k + 1 > patchAlternates) ? (k + 1) : patchAlternates;
                    }
                    patchMask[k][e] |= (unsigned char)(1u << l);
                }
            }
        }
        const unsigned int regs = (count + 63) / 64;
        patchRegs = (regs > patchRegs) ? regs : patchRegs;
    }

    void runPatchedBlock()
    {
        if (patchRegs == 1)
        {
            switch (patchAlternates)
            {
            case 1: runBlock<1, 1>(); break;
            case 2: runBlock<1, 2>(); break;
            case 3: runBlock<1, 3>(); break;
            default: runBlock<1, maxAlternates>(); break;
            }
        }
        else if (patchRegs == 2 && patchAlternates <= 3)
        {
            runBlock<2, 3>();
        }
        else
        {
            runBlock<maxPatchRegs, maxAlternates>();
        }
    }

    // Skips whole periods of a looped lane while the first frame fills. Returns false if the lane times out.
    bool skipPeriods(unsigned int l)
    {
        Lane& a = lane[l];
        const unsigned int periodTicks = a.ticks - a.anchorTicks;
        const unsigned int periodEmits = a.emits - a.anchorEmits;
        if (periodEmits == 0)
        {
            return false;
        }
        const unsigned int need = a.frame + windowWidth;
        const unsigned int periods = (need - 1 - a.emits) / periodEmits;
        if ((unsigned long long)a.ticks + (unsigned long long)periods * periodTicks >= lastTick)
        {
            return false;
        }
        const unsigned int from = a.emits;
        const unsigned int to = from + periods * periodEmits;
        unsigned int back = periodEmits;
        for (unsigned int pos = from; pos < to;)
        {
            unsigned int n = (to - pos < 64) ? (to - pos) : 64;
            n = (n < back) ? n : back;
            putBits(emitBits[l], pos, bitsAt(emitBits[l], pos - back) & lowBits(n));
            pos += n;
            // Any multiple of the period works as distance, a long one copies whole words.
            if (back < 64 && pos - a.anchorEmits >= 2 * back)
            {
                back *= 2;
            }
        }
        const unsigned int graded = (from > a.frame) ? from : a.frame;
        a.wrong += wrongEmits(l, graded, to);
        a.emits = to;
        a.ticks += periods * periodTicks;
        return true;
    }

    // Takes a block's emits of lane l. Returns true with its rating once the lane is done.
    bool gradeBlock(unsigned int l, bool looped, Rating& r)
    {
        Lane& a = lane[l];
        const __m512i bit = laneBit(l);
        const unsigned long long counted = lowBits(lastTick - a.ticks);
        const unsigned long long emitted = _mm512_testn_epi8_mask(load(out1), bit) & counted;
        const unsigned long long bits = _mm512_test_epi8_mask(_mm512_maskz_compress_epi8(emitted, load(out0)), bit);
        const unsigned int n = popcount(emitted);
        const unsigned int before = a.emits;
        putBits(emitBits[l], before, bits);
        a.emits = before + n;
        a.ticks += blockTicks;

        if (!a.sliding)
        {
            const unsigned int need = a.frame + windowWidth;
            const unsigned long long wrong = (bits ^ bitsAt(targetBits, before)) | bitsAt(targetNever, before);
            const unsigned int notYet = (before < a.frame) ? (a.frame - before) : 0;
            a.wrong += popcount(wrong & lowBits(((a.emits < need) ? a.emits : need) - before) & ~lowBits(notYet));
            if (a.emits < need)
            {
                r = Rating{ Rating::INVALID_ERROR, a.frame };
                if (a.wrong > a.doomBound || a.ticks >= lastTick)
                {
                    return true;
                }
                if (looped)
                {
                    return !skipPeriods(l) || a.wrong > a.doomBound;
                }
                if (a.ticks >= a.nextAnchor)
                {
                    takeAnchor(l);
                    a.anchorTicks = a.ticks;
                    a.anchorEmits = a.emits;
                    a.nextAnchor = 2 * a.ticks;
                }
                return false;
            }
            a.sliding = true;
        }

        // The first frame is full: slide it while it is mastered.
        for (;;)
        {
            if (!(a.wrong <= advanceThreshold && a.frame < shiftLimit))
            {
                r = Rating{ a.wrong, a.frame };
                return true;
            }
            if (a.emits <= a.frame + windowWidth)
            {
                r = Rating{ Rating::INVALID_ERROR, a.frame + 1 };
                return a.ticks >= lastTick;
            }
            a.wrong += wrongEmits(l, a.frame + windowWidth, a.frame + windowWidth + 1);
            a.wrong -= wrongEmits(l, a.frame, a.frame + 1);
            ++a.frame;
        }
    }

    static bool accepts(const Rating& r, unsigned int step, unsigned long long K, const Rating& against)
    {
        return r.isValid() && ((step < K) ? r.errorWorseOrEqual(against) : r.isNotWorseThan(against));
    }

    // Gives free lanes the next steps. Settled without a lane: a step that changes nothing the output depends on ties
    // cur, so it is taken while cur is valid and rejected otherwise, and a step whose output can have at most one value
    // has a known rating unless it times out, so it is rejected if even that rating is. If that rating is accepted, the
    // lane only has to show that the step does not time out, and later steps already build on it.
    template<typename Engine>
    void dispatch(const Engine& e, unsigned int L, unsigned long long K)
    {
        while (activeLanes != allLanes && nextStep < numberOfSteps)
        {
            if (!cur.isValid() && nextStep < K)
            {
                nextStep = (K < numberOfSteps) ? (unsigned int)K : numberOfSteps;
                continue;
            }
            const unsigned int l = (unsigned int)_tzcnt_u32(~activeLanes);
            copyMem(laneWire[l], baseWire, sizeof(baseWire));
            mutate(e, nextStep, L, laneWire[l]);
            findReach(laneWire[l], laneReach[l]);
            if (sameWiring(laneWire[l], baseWire, laneReach[l]))
            {
                if (cur.isValid())
                {
                    copyMem(baseWire, laneWire[l], sizeof(baseWire));
                }
                ++nextStep;
                continue;
            }
            const unsigned int emits = possibleOutputs(laneWire[l]) & 3;
            Rating known = { Rating::INVALID_ERROR, cur.shift };
            if (emits == 1 || emits == 2)
            {
                known.error = wrongIfConstant(emits >> 1, cur.shift);
            }
            const bool isKnown = emits != 3 && (known.error > advanceThreshold || cur.shift >= shiftLimit);
            if (isKnown && !accepts(known, nextStep, K, cur))
            {
                ++nextStep;
                continue;
            }
            const unsigned int bound = (cur.error > advanceThreshold) ? cur.error : advanceThreshold;
            copyMem(laneBase[l], baseWire, sizeof(baseWire));
            startLane(l, nextStep, (nextStep < K) ? noBound : bound);
            if (isKnown)
            {
                lane[l].guessed = true;
                copyMem(baseWire, laneWire[l], sizeof(baseWire));
                cur = known;
            }
            ++nextStep;
        }
    }

    // Rates the network in baseWire alone in lane 0.
    Rating rateBase()
    {
        copyMem(laneWire[0], baseWire, sizeof(baseWire));
        findReach(laneWire[0], laneReach[0]);
        startLane(0, 0, noBound);
        buildPatches();
        Rating r = Rating::worst();
        do
        {
            runBlock<1, 1>();
        }
        while (!gradeBlock(0, (loopedLanes() & 1u) != 0, r));
        activeLanes = 0;
        return r;
    }

    // The whole walk from the network in e.neighborIndices at e.shift. Leaves the best network in e.best*.
    template<typename Engine>
    Rating run(Engine& e, unsigned int L, unsigned long long K)
    {
        static_assert(supported, "a source index addresses one 128-byte plane");

        buildTables(e);
        setMem(plane0, sizeof(plane0), 0);
        setMem(plane1, sizeof(plane1), 0);
        setMem(reach, sizeof(reach), 0);
        activeLanes = 0;
        shiftLimit = (unsigned int)e.shiftLimit;
        cur = Rating{ Rating::INVALID_ERROR, (unsigned int)e.shift };
        cur = rateBase();
        const Rating start = cur;
        e.parentRating = start;
        e.snapshotBest();

        nextStep = 0;
        dispatch(e, L, K);
        buildPatches();
        while (activeLanes != 0)
        {
            runPatchedBlock();
            const unsigned int looped = loopedLanes();
            bool changed = false;
            for (unsigned int m = activeLanes; m != 0; m &= m - 1)
            {
                const unsigned int l = (unsigned int)_tzcnt_u32(m);
                Rating r;
                // An earlier lane of this round may have dropped it.
                if (((activeLanes >> l) & 1u) == 0 || !gradeBlock(l, ((looped >> l) & 1u) != 0, r))
                {
                    continue;
                }
                changed = true;
                activeLanes &= ~(1u << l);
                const bool accepted = accepts(r, lane[l].step, K, lane[l].cur);
                if (accepted != lane[l].guessed)
                {
                    // Later steps ran on a network the walk is not on.
                    for (unsigned int later = 0; later < lanes; ++later)
                    {
                        if (((activeLanes >> later) & 1u) != 0 && lane[later].step > lane[l].step)
                        {
                            activeLanes &= ~(1u << later);
                        }
                    }
                    copyMem(baseWire, accepted ? laneWire[l] : laneBase[l], sizeof(baseWire));
                    cur = accepted ? r : lane[l].cur;
                    nextStep = lane[l].step + 1;
                }
            }
            if (changed)
            {
                dispatch(e, L, K);
                buildPatches();
            }
        }

        // An exploit step never makes cur worse, so the last network is the best one unless the start beats it.
        if (K < numberOfSteps && cur.isValid() && cur.isNotWorseThan(start))
        {
            for (unsigned int n = 0; n < population; ++n)
            {
                e.bestNeighborIndices[n * slots] = baseWire[0][n];
                e.bestNeighborIndices[n * slots + 1] = baseWire[1][n];
            }
            e.shift = cur.shift;
            return cur;
        }
        e.shift = start.shift;
        return start;
    }
};

}

#endif
