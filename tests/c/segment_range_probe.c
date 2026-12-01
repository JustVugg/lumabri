/* One layer range of a real checkpoint through the public Segment ABI, with
 * fixed pseudo-random rows: a prompt of several rows, then single rows. The
 * outputs go to a file and the time of each run to stdout, so the same range
 * can be run on the CPU and on a card and compared row by row, on a computer
 * that cannot hold the whole model.
 *
 *   segment-range-probe ENGINE MODEL_DIR BEGIN END cpu|cuda OUT [PROMPT_ROWS DECODE_ROWS [BLOCK]]
 *
 * With BLOCK the rows after the prompt are sent BLOCK at a time: the same rows
 * in the same order, so two output files say whether a block of rows is what
 * the same rows give one at a time.
 */
#include "segment_adapters.h"
#include "segment_runtime.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static uint64_t state = 0x9e3779b97f4a7c15ull;
static float next(void) {   /* uniform in [-1, 1), the same sequence in every run */
    state ^= state << 13; state ^= state >> 7; state ^= state << 17;
    return (float)((state >> 40) / 8388608.0 - 1.0);
}

int main(int argc, char **argv) {
    if (argc < 7) { fprintf(stderr, "usage: %s ENGINE MODEL_DIR BEGIN END cpu|cuda OUT [PROMPT_ROWS DECODE_ROWS]\n", argv[0]); return 2; }
    const uint32_t begin = (uint32_t)atoi(argv[3]), end = (uint32_t)atoi(argv[4]);
    const int cuda = !strcmp(argv[5], "cuda");
    const uint32_t prompt = argc > 7 ? (uint32_t)atoi(argv[7]) : 16, decode = argc > 8 ? (uint32_t)atoi(argv[8]) : 32;
    const uint32_t block = argc > 9 && atoi(argv[9]) > 1 ? (uint32_t)atoi(argv[9]) : 1;
    char error[512] = "";
    ColiSegmentEngine *engine = NULL; ColiSegmentSession *session = NULL;
    ColiSegmentEngineOptions eo = {.struct_size = sizeof eo, .model_dir = argv[2], .layer_begin = begin, .layer_end = end,
        .context_tokens = prompt + decode, .memory_limit_bytes = UINT64_C(1) << 40,
        .backend_mask = COLI_SEGMENT_CAP_CPU | (cuda ? COLI_SEGMENT_CAP_CUDA : 0)};
    if (coli_qwen36_segment_adapter_register() || coli_qwen38_segment_adapter_register() ||
        coli_olmoe_segment_adapter_register()) { fprintf(stderr, "cannot register the Segment adapters\n"); return 1; }
    double t0 = now();
    if (coli_segment_engine_open(argv[1], &eo, &engine, error, sizeof error)) { fprintf(stderr, "open: %s\n", error); return 1; }
    ColiSegmentCapabilities cap = {.struct_size = sizeof cap};
    if (coli_segment_engine_capabilities(engine, &cap, error, sizeof error)) { fprintf(stderr, "capabilities: %s\n", error); return 1; }
    printf("open %.1f s, width %u, backends 0x%llx%s\n", now() - t0, cap.state_width,
           (unsigned long long)(cap.flags & (COLI_SEGMENT_CAP_CPU | COLI_SEGMENT_CAP_CUDA)),
           cuda && !(cap.flags & COLI_SEGMENT_CAP_CUDA) ? " (the card was asked for and is not used)" : "");
    ColiSegmentSessionOptions so = {.struct_size = sizeof so, .context_tokens = prompt + decode};
    if (coli_segment_session_create(engine, &so, &session, error, sizeof error)) { fprintf(stderr, "session: %s\n", error); return 1; }
    const size_t width = cap.state_width, most = prompt > block ? prompt : block;
    float *in = malloc(most * width * sizeof *in), *out = malloc(most * width * sizeof *out);
    int32_t *ids = malloc(most * sizeof *ids);
    FILE *file = fopen(argv[6], "wb");
    if (!in || !out || !ids || !file) { fprintf(stderr, "out of memory or cannot write %s\n", argv[6]); return 1; }
    double decode_seconds = 0, slowest = 0; uint32_t timed = 0;
    uint64_t position = 0;
    for (uint32_t step = 0, left = decode; step == 0 || left; step++) {
        const uint32_t rows = step ? (left < block ? left : block) : prompt;
        if (step) left -= rows;
        for (size_t i = 0; i < rows * width; i++) in[i] = 0.5f * next();
        for (uint32_t r = 0; r < rows; r++) ids[r] = (int32_t)(1000 + position + r);
        ColiSegmentRunRequest rr = {.struct_size = sizeof rr, .rows = rows, .position = position, .token_ids = ids, .token_count = rows,
            .input = in, .input_bytes = rows * width * sizeof(float), .output = out, .output_bytes = rows * width * sizeof(float)};
        double t = now();
        if (coli_segment_run(session, &rr, error, sizeof error)) { fprintf(stderr, "run at %llu: %s\n", (unsigned long long)position, error); return 1; }
        double took = now() - t;
        if (!step) printf("prompt of %u rows: %.3f s\n", rows, took);
        else if (step > 4) { decode_seconds += took; timed += rows; if (took > slowest) slowest = took; }   /* the first rows warm caches */
        fwrite(out, sizeof(float), rows * width, file);
        position += rows;
    }
    fclose(file);
    if (timed) printf("decode: %.2f ms a row over %u rows in runs of %u (slowest run %.2f ms)\n", decode_seconds / timed * 1e3, timed, block, slowest * 1e3);
    coli_segment_session_destroy(session); (void)coli_segment_engine_close(engine, error, sizeof error);
    return 0;
}
