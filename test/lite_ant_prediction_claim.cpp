// lite-only tests of the marks a trusted ant score leaves in the prediction phase, and of on-demand solution checks.
// built as one translation unit with the upstream score tests: the engine helpers they use are file-static.
#include "score.cpp"

#include "../src/extensions/ant_prediction_claim.h"

TEST(TestAntPredictionClaim, UncomputedAnswersAreFound)
{
    auto phase = std::make_unique<PredictionPhase>();
    phase->reset();
    EXPECT_FALSE(predictionHasUncomputedAnswers(*phase));

    std::vector<unsigned char> answers(PREDICTION_MAX_HOURS, 1);
    const score_engine::Rating rating{ BPP9000_PREDICTION_THRESHOLD, 0 };
    phase->recordSolution(makePubkey(1), rating, 100, 0, 0, 0, false, answers.data());
    phase->recordSolution(makePubkey(2), rating, 101, 0, 0, 0, false, answers.data());
    EXPECT_FALSE(predictionHasUncomputedAnswers(*phase));

    // Nothing past count is an entry.
    phase->entries[2].answers[0] = PREDICTION_ANSWER_NOT_COMPUTED;
    EXPECT_FALSE(predictionHasUncomputedAnswers(*phase));

    phase->entries[1].answers[PREDICTION_MAX_HOURS - 1] = PREDICTION_ANSWER_NOT_COMPUTED;
    EXPECT_TRUE(predictionHasUncomputedAnswers(*phase));

    static_assert(PREDICTION_ANSWER_NOT_COMPUTED != PREDICTION_NO_ANSWER, "an uncomputed answer must not read as a missing output");
    static_assert(PREDICTION_ANSWER_NOT_COMPUTED > 1, "an uncomputed answer must never equal a target");
}

// The engine kept for on-demand solution checks must score exactly like the ones processors map to.
TEST(TestAntSolutionCheck, ReservedEngineScoresLikeAProcessorEngine)
{
    AntFixture f;
    ASSERT_TRUE(makeAntFixture(f));
    std::vector<m256i> seeds;
    std::vector<m256i> pubkeys;
    std::vector<m256i> nonces;
    loadSamples(seeds, pubkeys, nonces, 1);
    ASSERT_FALSE(seeds.empty());

    const unsigned int targetCount = (unsigned int)AntCfg::windowWidth + 3;
    const std::vector<unsigned char> targets(f.engine->targetOutputs, f.engine->targetOutputs + AntCfg::sequenceLength);

    auto scoreFunction = std::make_unique<ScoreFunction<1>>();
    scoreFunction->initMemory();
    scoreFunction->initMiningData(seeds[0]);

    const m256i pk = makePubkey(41);
    const m256i nonce = makeAntNonce(3, 0, 43);
    const m256i anchor = makePubkey(42);
    auto processorAnn = std::make_unique<AntEngine::ANN>();
    auto reservedAnn = std::make_unique<AntEngine::ANN>();

    const score_engine::Rating onProcessor =
        scoreFunction->computeAntChildScore(0, nullptr, 0, targets.data(), targetCount, pk, nonce, anchor, *processorAnn);
    const score_engine::Rating onReserved = scoreFunction->computeAntChildScore(ScoreFunction<1>::RESERVED_ENGINE, nullptr, 0, targets.data(),
        targetCount, pk, nonce, anchor, *reservedAnn);

    ASSERT_TRUE(onProcessor.isValid());
    EXPECT_EQ(onReserved.error, onProcessor.error);
    EXPECT_EQ(onReserved.shift, onProcessor.shift);
    EXPECT_EQ(memcmp(reservedAnn.get(), processorAnn.get(), sizeof(*processorAnn)), 0);

    // A child of that network, so the reserved engine is also fed a stored parent.
    const m256i childNonce = makeAntNonce(3, 0, 44);
    auto processorChild = std::make_unique<AntEngine::ANN>();
    auto reservedChild = std::make_unique<AntEngine::ANN>();
    const score_engine::Rating childOnProcessor = scoreFunction->computeAntChildScore(0, processorAnn.get(), onProcessor.shift, targets.data(),
        targetCount, pk, childNonce, anchor, *processorChild);
    const score_engine::Rating childOnReserved = scoreFunction->computeAntChildScore(ScoreFunction<1>::RESERVED_ENGINE, processorAnn.get(),
        onProcessor.shift, targets.data(), targetCount, pk, childNonce, anchor, *reservedChild);
    EXPECT_EQ(childOnReserved.error, childOnProcessor.error);
    EXPECT_EQ(childOnReserved.shift, childOnProcessor.shift);
    if (childOnProcessor.isValid())
    {
        EXPECT_EQ(memcmp(reservedChild.get(), processorChild.get(), sizeof(*processorChild)), 0);
    }
}

// A solution check shows what the walk ended with even when the child earns no score, and asking for that
// must not change what the scoring path itself returns or writes.
TEST(TestAntSolutionCheck, WalkRatingIsReportedWhenTheChildDoesNotBeatItsParent)
{
    AntFixture f;
    ASSERT_TRUE(makeAntFixture(f));
    std::vector<m256i> seeds;
    std::vector<m256i> pubkeys;
    std::vector<m256i> nonces;
    loadSamples(seeds, pubkeys, nonces, 1);
    ASSERT_FALSE(seeds.empty());

    const unsigned int targetCount = (unsigned int)AntCfg::windowWidth + 3;
    const std::vector<unsigned char> targets(f.engine->targetOutputs, f.engine->targetOutputs + AntCfg::sequenceLength);

    auto scoreFunction = std::make_unique<ScoreFunction<1>>();
    scoreFunction->initMemory();
    scoreFunction->initMiningData(seeds[0]);

    const m256i pk = makePubkey(41);
    const m256i anchor = makePubkey(42);
    auto parentAnn = std::make_unique<AntEngine::ANN>();
    const score_engine::Rating parentRating =
        scoreFunction->computeAntChildScore(0, nullptr, 0, targets.data(), targetCount, pk, makeAntNonce(3, 0, 43), anchor, *parentAnn);
    ASSERT_TRUE(parentRating.isValid());

    auto untouched = std::make_unique<AntEngine::ANN>();
    memset(untouched.get(), 0xA5, sizeof(*untouched));
    auto walkAnn = std::make_unique<AntEngine::ANN>();
    auto scoreAnn = std::make_unique<AntEngine::ANN>();

    // Explore steps move away from the parent, so such a child often fails to beat it; without them it often does.
    bool sawNoScore = false;
    bool sawScore = false;
    for (unsigned char tag = 60; tag < 66 && !(sawNoScore && sawScore); tag++)
    {
        const m256i childNonce = makeAntNonce(3, (tag % 2 == 0) ? 255 : 0, tag);

        memcpy(walkAnn.get(), untouched.get(), sizeof(*walkAnn));
        score_engine::Rating walkRating = score_engine::Rating::worst();
        const score_engine::Rating withWalk = scoreFunction->computeAntChildScore(0, parentAnn.get(), parentRating.shift, targets.data(),
            targetCount, pk, childNonce, anchor, *walkAnn, &walkRating);
        ASSERT_TRUE(walkRating.isValid());
        if ((withWalk.isValid() && sawScore) || (!withWalk.isValid() && sawNoScore))
        {
            continue;
        }

        memcpy(scoreAnn.get(), untouched.get(), sizeof(*scoreAnn));
        const score_engine::Rating plain = scoreFunction->computeAntChildScore(0, parentAnn.get(), parentRating.shift, targets.data(),
            targetCount, pk, childNonce, anchor, *scoreAnn);
        EXPECT_EQ(plain.error, withWalk.error);
        EXPECT_EQ(plain.shift, withWalk.shift);

        if (withWalk.isValid())
        {
            sawScore = true;
            EXPECT_EQ(walkRating.error, withWalk.error);
            EXPECT_EQ(walkRating.shift, withWalk.shift);
            EXPECT_EQ(memcmp(walkAnn.get(), scoreAnn.get(), sizeof(*walkAnn)), 0);
        }
        else
        {
            sawNoScore = true;
            // The walk starts from the parent's own rating and never ends below it.
            EXPECT_EQ(walkRating.error, parentRating.error);
            EXPECT_EQ(walkRating.shift, parentRating.shift);
            EXPECT_NE(memcmp(walkAnn.get(), untouched.get(), sizeof(*walkAnn)), 0);
            EXPECT_EQ(memcmp(scoreAnn.get(), untouched.get(), sizeof(*scoreAnn)), 0);
        }
    }
    EXPECT_TRUE(sawNoScore) << "no child failed to beat its parent, the case under test did not run";
}
