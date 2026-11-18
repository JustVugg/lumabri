#!/usr/bin/env python3
"""Let a Qwen3.6 or Qwen3.8 Segment use the engine's CUDA expert tier.

The pinned engine starts its CUDA tier in main() and its Segment adapters
accept the CPU only. This edits Lumabri's build copy, never the engine
source. Qwen3.6: the block main() runs after loading a model becomes a
function, and the Segment adapter calls it for its own layers when the caller
allows CUDA. Qwen3.8: the engine already has that function, so the adapter
calls it and the warm start for its own layers.

Nothing here is compiled without -DCOLI_CUDA, so an ordinary build is
unchanged. Every anchor must match exactly once: a different engine revision
fails the build here instead of producing a wrong binary.
"""
import sys


def once(text, old, new):
    if text.count(old) != 1:
        raise SystemExit("prepare_cuda_segment: anchor matched %d times: %r" % (text.count(old), old[:70]))
    return text.replace(old, new)


def function(lines, start):
    first = next(i for i, line in enumerate(lines) if line.startswith(start))
    last = next(i for i in range(first, len(lines)) if lines[i] == "}")
    return "\n".join(lines[first:last + 1]) + "\n"


# The engine's whole-model CUDA chain keeps the lm_head on the card and is
# written against the standalone program's GGUF globals, which Lumabri's build
# copy holds per model. A Segment has no lm_head and never takes the chain, so
# the build copy states that instead of compiling it.
Q38_NO_CHAIN = """/* Lumabri: a Segment never takes the whole-model CUDA chain (tools/prepare_cuda_segment.py). */
enum { g_cuda_chain = 0 };
static int q38cc_env_on(void) { return 0; }
static size_t q38cc_reserve_bytes(Model *m) { (void)m; return 0; }
static void q38cc_sync_host(Model *m) { (void)m; }
static void q38cc_host_wrote(Model *m, int zero) { (void)m; (void)zero; }
static void q38cc_cpu_step(Model *m, int pos_base) { (void)m; (void)pos_base; }
static void q38cc_rollback(Model *m, int slot, int len) { (void)m; (void)slot; (void)len; }
static void q38cc_report(Model *m) { (void)m; }
static int q38cc_forward(Model *m, const int *ids, int S, int pos_base, int nlogits, float *hyper_h,
                         int want_streams, float *mixed_h, float *logit) {
    (void)m; (void)ids; (void)S; (void)pos_base; (void)nlogits; (void)hyper_h; (void)want_streams; (void)mixed_h; (void)logit;
    return 0;
}"""


def qwen38(path):
    core = path[:-len("qwen38.c")] + "qwen38_core.h"
    text = open(core, encoding="utf-8").read()
    if "Lumabri: a Segment never takes" not in text:
        lines = text.split("\n")
        at = [i for i, line in enumerate(lines) if line.startswith('#include "qwen38_cuda_chain.h"')]
        if len(at) != 1:
            raise SystemExit("prepare_cuda_segment: the Qwen3.8 chain include has moved")
        lines[at[0]] = Q38_NO_CHAIN
        open(core, "w", encoding="utf-8").write("\n".join(lines))
    # The engine gives up the tier for the whole model when one layer's
    # experts are in a format its kernels do not take, or when a layer is not
    # loaded. A Segment keeps the tier for the layers it can serve: the others
    # borrow a served layer's slot sizes, are never planned, and compute on
    # the CPU from the weights in RAM as before.
    text = open(core, encoding="utf-8").read()
    if "lmb_q38_gpu_skip" not in text:
        text = once(text, "static void q38_tier_note(int layer,int eid,const Slot *ex) {\n    if(g_q38_gguf_tier){\n",
                    "static unsigned char *lmb_q38_gpu_skip; static int lmb_q38_gpu_lo, lmb_q38_gpu_hi = 0x7fffffff;\n"
                    "static void q38_tier_note(int layer,int eid,const Slot *ex) {\n    if(g_q38_gguf_tier){\n"
                    "        if(lmb_q38_gpu_skip&&lmb_q38_gpu_skip[layer])return;\n")
        text = once(text, "            ok=t[0]->type==t[1]->type&&cc_moe_block_type(t[0]->type)&&cc_moe_block_type(t[2]->type)&&\n",
                    "            int lmb_fit=t[0]->type==t[1]->type&&cc_moe_block_type(t[0]->type)&&cc_moe_block_type(t[2]->type)&&\n")
        text = once(text, "            if(ok){ tg[l]=t[0]->type; td[l]=t[2]->type; bg[l]=(size_t)(t[0]->nbytes/c->experts); bd[l]=(size_t)(t[2]->nbytes/c->experts); }\n        }\n",
                    "            if(!lmb_q38_gpu_skip)lmb_q38_gpu_skip=(unsigned char*)calloc((size_t)L,1);\n"
                    "            if(!lmb_q38_gpu_skip){ok=0;break;}\n"
                    "            lmb_q38_gpu_skip[l]=(unsigned char)(l<lmb_q38_gpu_lo||l>=lmb_q38_gpu_hi||!lmb_fit);\n"
                    "            if(!lmb_q38_gpu_skip[l]){ tg[l]=t[0]->type; td[l]=t[2]->type; bg[l]=(size_t)(t[0]->nbytes/c->experts); bd[l]=(size_t)(t[2]->nbytes/c->experts); }\n"
                    "        }\n"
                    "        int lmb_served=0,lmb_first=-1;\n"
                    "        for(int l=0;ok&&l<L;l++)if(!lmb_q38_gpu_skip[l]){lmb_served++;if(lmb_first<0)lmb_first=l;}\n"
                    "        if(lmb_first<0)ok=0;\n"
                    "        for(int l=0;ok&&l<L;l++)if(lmb_q38_gpu_skip[l]){tg[l]=tg[lmb_first];td[l]=td[lmb_first];bg[l]=bg[lmb_first];bd[l]=bd[lmb_first];}\n")
        text = once(text, "            atexit(qt_shutdown); g_q38_gguf_tier=1;\n",
                    "            atexit(qt_shutdown); g_q38_gguf_tier=1;\n"
                    "            for(int l=0;l<L;l++)if(lmb_q38_gpu_skip[l])qt_layer_off(l);\n"
                    "            fprintf(stderr,\"[lumabri-gpu] qwen38: %d layers' experts on the CUDA tier; the rest of this range computes on the CPU\\n\",lmb_served);\n")
        open(core, "w", encoding="utf-8").write(text)
    text = open(path, encoding="utf-8").read()
    if "LMB_Q38_SEGMENT_BACKENDS" in text:
        return
    lines = text.split("\n")
    opened = next(i for i, line in enumerate(lines) if line.startswith("static int qwen38_segment_engine_open("))
    closed = next(i for i in range(opened, len(lines)) if lines[i] == "}")
    body = "\n".join(lines[opened:closed + 1])
    body = once(body, "(options->backend_mask & ~COLI_SEGMENT_CAP_CPU))",
                "(options->backend_mask & ~LMB_Q38_SEGMENT_BACKENDS))")
    # Before the resident preparation, as for Qwen3.6. The engine's whole-model
    # chain needs the lm_head, which a Segment does not hold: the tier only.
    body = once(body, "    e->model.max_t=(int)e->context_tokens; e->model.kv_cap=(int)e->context_tokens;\n",
                "    e->model.max_t=(int)e->context_tokens; e->model.kv_cap=(int)e->context_tokens;\n"
                "#ifdef COLI_CUDA\n"
                "    if (options->backend_mask & COLI_SEGMENT_CAP_CUDA) {\n"
                "        setenv(\"COLI_CUDA\", \"1\", 1); setenv(\"COLI_CUDA_CHAIN\", \"0\", 1);\n"
                "        fprintf(stderr, \"[lumabri-gpu] CUDA requested for layers %d:%d\\n\", (int)e->layer_begin, (int)e->layer_end);\n"
                "        lmb_q38_gpu_start(&e->model, cap, (int)e->layer_begin, (int)e->layer_end);\n"
                "    }\n"
                "#endif\n")
    body = once(body, "COLI_SEGMENT_CAP_MULTI_SESSION|COLI_SEGMENT_CAP_CPU;\n",
                "COLI_SEGMENT_CAP_MULTI_SESSION|COLI_SEGMENT_CAP_CPU;\n"
                "#ifdef COLI_CUDA\n"
                "    /* Reported only when the device really holds something. */\n"
                "    if ((options->backend_mask & COLI_SEGMENT_CAP_CUDA) && qt_ready())\n"
                "        capabilities->flags |= COLI_SEGMENT_CAP_CUDA;\n"
                "#endif\n")
    start = ("#ifdef COLI_CUDA\n"
             "/* Lumabri: the engine's CUDA tier for the layers of one Segment.\n"
             " * Generated by tools/prepare_cuda_segment.py. */\n"
             "static void lmb_q38_gpu_start(Model *m, int cap, int lo, int hi) {\n"
             "    lmb_q38_gpu_lo = lo; lmb_q38_gpu_hi = hi;\n"
             "    q38_tier_start(m, cap);\n"
             "    if (!qt_ready()) return;\n"
             "    if (g_q38_gguf_tier) q38_tier_warm(m, 0);\n"
             "}\n#define LMB_Q38_SEGMENT_BACKENDS (COLI_SEGMENT_CAP_CPU | COLI_SEGMENT_CAP_CUDA)\n"
             "#else\n#define LMB_Q38_SEGMENT_BACKENDS COLI_SEGMENT_CAP_CPU\n#endif\n")
    lines[opened:closed + 1] = (start + body).split("\n")
    open(path, "w", encoding="utf-8").write("\n".join(lines))


def main():
    path = sys.argv[1]
    if path.endswith("qwen38.c"):
        return qwen38(path)
    text = open(path, encoding="utf-8").read()
    if "lmb_q36_gpu_start" in text:
        return
    lines = text.split("\n")
    begin = next(i for i, line in enumerate(lines) if "int expert_is_int4 = 1, expert_mixed = 0;" in line)
    end = next(i for i, line in enumerate(lines) if "q36c_start(&m);" in line)
    block = lines[begin:end - 1]
    if block[-1].strip() or block[-2].strip() != "}":
        raise SystemExit("prepare_cuda_segment: the CUDA start block has moved")
    block = "\n".join(block)
    outside = "(l < lmb_gpu_lo || l >= lmb_gpu_hi)"
    # A Segment loads its own layers only. The tier sizes one slot table for
    # the whole model, so the layers held elsewhere borrow a loaded layer's
    # sizes and are then switched off: nothing of theirs is planned or read.
    block = once(block, "const GqExp *x = &m.gqx[l];", "const GqExp *x = &m.gqx[%s ? lmb_gpu_lo : l];" % outside)
    block = once(block, "        atexit(qt_shutdown);",
                 "        atexit(qt_shutdown);\n"
                 "        for (int l = 0; l < m.c.n_layers; l++) if %s qt_layer_off(l);" % outside)
    warm = function(lines, "static void tier_warmstart(")
    warm = once(warm, "        if (q36_dense_l(&m->c, l)) continue;",
                "        if (q36_dense_l(&m->c, l) || %s) continue;" % outside)
    start = ("#ifdef COLI_CUDA\n"
             "/* Lumabri: the standalone engine's CUDA start, for the layers of one Segment.\n"
             " * Generated by tools/prepare_cuda_segment.py from main(). */\n"
             "static int lmb_gpu_lo, lmb_gpu_hi;\n" + function(lines, "static void tier_src(") + warm +
             "static void lmb_q36_gpu_start(Model *lmb_model, int cap) {\n#define m (*lmb_model)\n" + block +
             "\n#undef m\n}\n#define LMB_Q36_SEGMENT_BACKENDS (COLI_SEGMENT_CAP_CPU | COLI_SEGMENT_CAP_CUDA)\n"
             "#else\n#define LMB_Q36_SEGMENT_BACKENDS COLI_SEGMENT_CAP_CPU\n#endif\n")
    opened = next(i for i, line in enumerate(lines) if line.startswith("static int qwen36_segment_engine_open_inner("))
    closed = next(i for i in range(opened, len(lines)) if lines[i] == "}")
    body = "\n".join(lines[opened:closed + 1])
    body = once(body, "        (options->backend_mask & ~COLI_SEGMENT_CAP_CPU))",
                "        (options->backend_mask & ~LMB_Q36_SEGMENT_BACKENDS))")
    # Before the resident preparation: the tier decides how the experts are
    # held in RAM, so it must exist before the first one is loaded.
    body = once(body, "    engine->model.resident_mode = 0;\n",
                "    engine->model.resident_mode = 0;\n"
                "#ifdef COLI_CUDA\n"
                "    if (options->backend_mask & COLI_SEGMENT_CAP_CUDA) {\n"
                "        setenv(\"COLI_CUDA\", \"1\", 1);\n"
                "        lmb_gpu_lo = (int)options->layer_begin; lmb_gpu_hi = (int)options->layer_end;\n"
                "        fprintf(stderr, \"[lumabri-gpu] CUDA requested for layers %d:%d\\n\", lmb_gpu_lo, lmb_gpu_hi);\n"
                "        lmb_q36_gpu_start(&engine->model, cap ? cap : engine->model.c.n_experts);\n"
                "    }\n"
                "#endif\n")
    body = once(body, "                          COLI_SEGMENT_CAP_CPU;\n",
                "                          COLI_SEGMENT_CAP_CPU;\n"
                "#ifdef COLI_CUDA\n"
                "    /* Reported only when the device really holds something. */\n"
                "    if ((options->backend_mask & COLI_SEGMENT_CAP_CUDA) && qt_ready())\n"
                "        capabilities->flags |= COLI_SEGMENT_CAP_CUDA;\n"
                "#endif\n")
    lines[opened:closed + 1] = (start + body).split("\n")
    open(path, "w", encoding="utf-8").write("\n".join(lines))


if __name__ == "__main__":
    main()
