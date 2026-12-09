#pragma once

// a node that takes an ant score on trust builds no network, so it has no prediction answers of that solution.
// what it keeps instead is marked here, and its prediction state is not the quorum's from then on.

#include "public_settings.h"
#include "mining/prediction_phase.h"

// Answer of a network this node never built. Lite only: a computed answer is 0, 1 or PREDICTION_NO_ANSWER.
static constexpr unsigned char PREDICTION_ANSWER_NOT_COMPUTED = 3;

// Set once an entry holds an answer this node did not compute. Its counted hours, prediction digest and
// accuracy keys are not the quorum's from then on.
static bool gPredictionAnswersIncomplete = false;

// Set for the whole run by --skip-verify-solutions: a score taken on trust does not tell whether its identity qualified.
static bool gPredictionQualificationUnknown = false;

static bool predictionHasUncomputedAnswers(const PredictionPhase& phase)
{
    for (unsigned int i = 0; i < phase.count; i++)
    {
        for (unsigned int hour = 0; hour < PREDICTION_MAX_HOURS; hour++)
        {
            if (phase.entries[i].answers[hour] == PREDICTION_ANSWER_NOT_COMPUTED)
            {
                return true;
            }
        }
    }
    return false;
}
