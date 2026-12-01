/* What both the launcher and the Segment runtime need to know about a CUDA
 * card, without the launcher's process probe. */
#ifndef LUMABRI_BACKEND_ENGINES_H
#define LUMABRI_BACKEND_ENGINES_H
#include <stdint.h>
#include <string.h>

/* Host memory a Segment computing on a card must still have free after
 * loading: the frames' buffers grow with the first requests (measured: about
 * 70 MB for a small model). */
#define LMB_CUDA_RUN_BYTES (UINT64_C(256) << 20)
/* The engines whose Segment can compute on a CUDA card. */
static inline int lmb_backend_cuda_engine(const char *engine_id) {
    return engine_id && (!strcmp(engine_id, "qwen36") || !strcmp(engine_id, "qwen38") ||
                         !strcmp(engine_id, "olmoe"));
}
#endif
