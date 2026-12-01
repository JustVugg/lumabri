/* The tokens a model ends its turn with, for an Edge that reports one.
 *
 * The Edge contract names a single end token. A Qwen3.6-family or GLM
 * checkpoint declares several (<|im_end|> and <|endoftext|>, or a list in its
 * configuration), and the chat host must stop at any of them. The Edge folds
 * them into the first one where it hands logits out: that token receives the
 * probability of the whole set and the others can no longer be chosen, so
 * every sampler, greedy or not, ends the reply exactly when the model chose
 * to end it. */
#ifndef LUMABRI_STOP_FOLD_H
#define LUMABRI_STOP_FOLD_H
#include <math.h>
#include <stdint.h>

#define LMB_STOP_MAX 24
typedef struct { int32_t ids[LMB_STOP_MAX]; int n; } LmbStopSet;

static inline void lmb_stop_add(LmbStopSet *set, long id, long vocab) {
    if (id < 0 || id >= vocab || set->n >= LMB_STOP_MAX) return;
    for (int i = 0; i < set->n; i++) if (set->ids[i] == (int32_t)id) return;
    set->ids[set->n++] = (int32_t)id;
}

static inline int32_t lmb_stop_primary(const LmbStopSet *set) {
    return set->n ? set->ids[0] : -1;
}

static inline void lmb_stop_fold(const LmbStopSet *set, float *logits) {
    if (set->n < 2) return;
    float top = 0; int seen = 0;
    for (int i = 0; i < set->n; i++) {
        float value = logits[set->ids[i]];
        if (!isfinite(value)) continue;
        if (!seen || value > top) top = value;
        seen = 1;
    }
    if (!seen) return;
    double sum = 0;
    for (int i = 0; i < set->n; i++) {
        float value = logits[set->ids[i]];
        if (isfinite(value)) sum += exp((double)value - (double)top);
        logits[set->ids[i]] = -1e30f;
    }
    logits[set->ids[0]] = top + (float)log(sum);
}
#endif
