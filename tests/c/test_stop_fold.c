/* The stop tokens of a model, folded into the one an Edge reports. */
#include <assert.h>
#include <stdio.h>
#include "engine_patches/stop_fold.h"

static double probability(const float *logits, int count, int id) {
    double sum = 0;
    for (int i = 0; i < count; i++) sum += exp((double)logits[i]);
    return exp((double)logits[id]) / sum;
}

int main(void) {
    LmbStopSet set = {0};
    assert(lmb_stop_primary(&set) == -1);
    lmb_stop_add(&set, 5, 8); lmb_stop_add(&set, 2, 8);
    lmb_stop_add(&set, 5, 8);    /* named twice */
    lmb_stop_add(&set, -1, 8);   /* not a token */
    lmb_stop_add(&set, 8, 8);    /* outside the vocabulary */
    assert(set.n == 2 && lmb_stop_primary(&set) == 5);

    float logits[8] = {0.5f, 1.0f, 3.0f, -2.0f, 0.0f, 1.5f, 2.0f, -1.0f};
    double before = probability(logits, 8, 5) + probability(logits, 8, 2);
    double other = probability(logits, 8, 6);
    lmb_stop_fold(&set, logits);
    /* The set's whole probability on the reported token, nothing left on the rest of it. */
    assert(fabs(probability(logits, 8, 5) - before) < 1e-6);
    assert(probability(logits, 8, 2) == 0);
    assert(fabs(probability(logits, 8, 6) - other) < 1e-6);
    /* The most likely token was a stop token that is not the reported one: greedy ends too. */
    int best = 0;
    for (int i = 1; i < 8; i++) if (logits[i] > logits[best]) best = i;
    assert(best == 5);

    /* One stop token, or none: the logits are the engine's. */
    LmbStopSet one = {0}; lmb_stop_add(&one, 3, 8);
    float same[8] = {0.5f, 1.0f, 3.0f, -2.0f, 0.0f, 1.5f, 2.0f, -1.0f};
    lmb_stop_fold(&one, same);
    assert(same[3] == -2.0f && same[2] == 3.0f);

    /* A stop token already ruled out stays ruled out and does not poison the sum. */
    float masked[8] = {0.5f, 1.0f, -INFINITY, -2.0f, 0.0f, 1.5f, 2.0f, -1.0f};
    lmb_stop_fold(&set, masked);
    assert(fabs(masked[5] - 1.5f) < 1e-6 && isfinite(masked[2]));
    puts("stop fold: probability kept, greedy ends, single and masked tokens PASS");
    return 0;
}
