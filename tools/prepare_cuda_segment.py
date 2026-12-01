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


def qwen36_chain(path):
    """Let a Qwen3.6 Segment run its layers as the engine's CUDA chain.

    The engine's chain is written for a whole model: every layer on the card,
    the residual stream from the embedding to the lm_head. A Segment holds a
    range and no lm_head, so the build copy bounds every layer loop of the
    chain by the Segment's range and leaves the head out. Nothing changes for
    the default bounds (every layer).
    """
    import re
    chain = path[:-len("qwen36.c")] + "qwen36_cuda_chain.h"
    text = open(chain, encoding="utf-8").read()
    if "LMB_CC_LO" in text:
        return
    text = once(text, '#include "cuda_chain.h"\n',
                '#include "cuda_chain.h"\n'
                '/* Lumabri: the layers of one Segment (tools/prepare_cuda_segment.py). -1: every layer. */\n'
                'static int lmb_cc_lo = 0, lmb_cc_hi = -1, lmb_cc_lost = 0;\n'
                '#define LMB_CC_LO lmb_cc_lo\n'
                '#define LMB_CC_HI(n) (lmb_cc_hi < 0 ? (n) : lmb_cc_hi)\n')
    loops = re.compile(r"for \(int i = 0; i < (L|c->n_layers|m->c\.n_layers)( && ok)?; i\+\+\)")
    text, count = loops.subn(lambda m: "for (int i = LMB_CC_LO; i < LMB_CC_HI(%s)%s; i++)" % (m.group(1), m.group(2) or ""), text)
    if count != 47:
        raise SystemExit("prepare_cuda_segment: %d layer loops in the Qwen3.6 chain, expected 47" % count)
    text = once(text, "for (int i = 0; ch->dm_fmt >= 100 && i < c->n_layers; i++)",
                "for (int i = LMB_CC_LO; ch->dm_fmt >= 100 && i < LMB_CC_HI(c->n_layers); i++)")
    text = once(text, "    for (; i < m->c.n_layers; i++) {", "    for (; i < LMB_CC_HI(m->c.n_layers); i++) {")
    for old, new in (
            ("pend_fuse = ok && i + 1 < L && ", "pend_fuse = ok && i + 1 < LMB_CC_HI(L) && "),
            ("if (ok && i + 1 < L) ok = cc_submit(0)", "if (ok && i + 1 < LMB_CC_HI(L)) ok = cc_submit(0)"),
            ("if (ok) ok = q36cc_combine(ch, m, L - 1, n, routed);", "if (ok) ok = q36cc_combine(ch, m, LMB_CC_HI(L) - 1, n, routed);"),
            # A Segment has no lm_head and no final norm.
            ('    { int i = 0; Q36CC_TAKE(&ch->t_lm, qt_lmhead_tensor(&d_), "lm_head"); }',
             '    if (lmb_cc_hi < 0) { int i = 0; Q36CC_TAKE(&ch->t_lm, qt_lmhead_tensor(&d_), "lm_head"); }'),
            ("    memcpy(arena + ch->o_final, m->final_norm, D * sizeof(float));",
             "    if (lmb_cc_hi < 0) memcpy(arena + ch->o_final, m->final_norm, D * sizeof(float));"),
            ("        if (last) memcpy(logit, cc_ptr(ch->outd), (size_t)nlogits * c->vocab * sizeof(float));",
             "        if (last && nlogits) memcpy(logit, cc_ptr(ch->outd), (size_t)nlogits * c->vocab * sizeof(float));"),
            # The standalone engine rebuilds a lost device's recurrent state by
            # running the prompt again from its token ids. A Segment has no
            # token ids and no embedding: the loss is reported, never papered over.
            ("    g_cuda_chain = 0;\n    if (ch) { ch->failed = 1; ch->dn_where = Q36CC_HOST; ch->host_zero = 0; ch->snap_valid = 0; }\n",
             "    g_cuda_chain = 0;\n    if (ch) { ch->failed = 1; ch->dn_where = Q36CC_HOST; ch->host_zero = 0; ch->snap_valid = 0; }\n"
             "    if (lmb_cc_hi >= 0) { lmb_cc_lost = 1; return; }\n")):
        text = once(text, old, new)
    # What the start line says is what was placed.
    text = once(text, '"[chain] qwen36: %d layers on CUDA device %d (%d attention), lm_head too; %.1f MiB of parameters, "',
                '"[chain] qwen36: %d layers on CUDA device %d (%d attention)%s; %.1f MiB of parameters, "')
    text = once(text, "            L, ch->dev, ch->n_attn, np * 4 / 1048576.0, own / 1048576.0,\n"
                      "            (double)(L - ch->n_attn) * ",
                "            LMB_CC_HI(L) - LMB_CC_LO, ch->dev, ch->n_attn, lmb_cc_hi < 0 ? \", lm_head too\" : \", a Segment's range\",\n"
                "            np * 4 / 1048576.0, own / 1048576.0,\n"
                "            (double)(LMB_CC_HI(L) - LMB_CC_LO - ch->n_attn) * ")
    open(chain, "w", encoding="utf-8").write(text)

    text = open(path, encoding="utf-8").read()
    # The chain owns one conversation's recurrent state on the card. A Segment
    # serves several sessions with one model, so the state goes back to its
    # session before another one runs, and before anything reads or replaces
    # it on the host.
    text = once(text, "    uint32_t layer_begin, layer_end, context_tokens;\n    pthread_mutex_t run_lock;\n} Qwen36SegmentEngine;",
                "    uint32_t layer_begin, layer_end, context_tokens;\n    pthread_mutex_t run_lock;\n"
                "    void *lmb_chain_owner;   /* the session whose state the CUDA chain holds */\n} Qwen36SegmentEngine;")
    text = once(text, "    uint32_t context_tokens, position;\n} Qwen36SegmentSession;",
                "    uint32_t context_tokens, position;\n    int lmb_state_lost;   /* its state was on a device that was lost */\n} Qwen36SegmentSession;")
    helper = (
        "#ifdef COLI_CUDA\n"
        "/* Lumabri: the chain's state back to the session that owns it (tools/prepare_cuda_segment.py).\n"
        " * keep: the session goes on with the chain (a snapshot); else the device's copy is stale. */\n"
        "static void lmb_q36_chain_settle(Qwen36SegmentEngine *engine, int keep) {\n"
        "    Qwen36SegmentSession *owner = (Qwen36SegmentSession *)engine->lmb_chain_owner;\n"
        "    Model *model = &engine->model; Q36CChain *ch = q36cc_of(model);\n"
        "    if (!owner || !ch) { engine->lmb_chain_owner = NULL; return; }\n"
        "    model->K = owner->K; model->V = owner->V;\n"
        "    model->DN_rec = owner->DN_rec; model->DN_conv = owner->DN_conv;\n"
        "    model->max_t = (int)owner->context_tokens; model->kv_len = (int)owner->position;\n"
        "    if (ch->ok && !ch->failed && !q36cc_sync_one(model, ch)) { q36cc_recover(model, 0); }\n"
        "    if (lmb_cc_lost && ch->failed && !owner->lmb_state_lost && owner->position) owner->lmb_state_lost = 1;\n"
        "    model->K = NULL; model->V = NULL; model->DN_rec = NULL; model->DN_conv = NULL; model->kv_len = 0;\n"
        "    if (keep && !ch->failed) return;\n"
        "    ch->dn_where = Q36CC_HOST; ch->host_zero = 0; ch->snap_valid = 0;\n"
        "    for (int i = 0; i < model->c.n_layers; i++) ch->kv_valid[i] = 0;\n"
        "    engine->lmb_chain_owner = NULL;\n"
        "}\n"
        "#endif\n")
    text = once(text, "static void qwen36_segment_session_destroy(void *session_impl) {", helper + "static void qwen36_segment_session_destroy(void *session_impl) {")
    text = once(text,
                "    layers_forward_range(model, (float *)request->output, (int)request->rows,\n"
                "                         (int)request->position, (int)engine->layer_begin,\n"
                "                         (int)engine->layer_end, 0, NULL);\n",
                "    int lmb_ran = 0, lmb_failed = session->lmb_state_lost;\n"
                "#ifdef COLI_CUDA\n"
                "    if (!lmb_failed && g_cuda_chain) {\n"
                "        if (engine->lmb_chain_owner != session) {\n"
                "            lmb_q36_chain_settle(engine, 0);\n"
                "            model->K = session->K; model->V = session->V;\n"
                "            model->DN_rec = session->DN_rec; model->DN_conv = session->DN_conv;\n"
                "            model->max_t = (int)session->context_tokens; model->kv_len = (int)session->position;\n"
                "        }\n"
                "        if (g_cuda_chain) {\n"
                "            int rows_only = 0;\n"
                "            engine->lmb_chain_owner = session;\n"
                "            lmb_ran = q36cc_forward(model, (float *)request->output, (int)request->rows,\n"
                "                                    (int)request->position, NULL, 1, 0, NULL, &rows_only);\n"
                "            if (!lmb_ran && lmb_cc_lost) {\n"
                "                /* the newest recurrent state was on the device */\n"
                "                if (request->position) lmb_failed = session->lmb_state_lost = 1;\n"
                "                engine->lmb_chain_owner = NULL;\n"
                "                if (request->output != request->input) memcpy(request->output, request->input, request->input_bytes);\n"
                "                else if (request->rows > 1) lmb_failed = session->lmb_state_lost = 1;\n"
                "            } else if (!lmb_ran) q36cc_cpu_step(model, (int)request->position);\n"
                "        }\n"
                "    }\n"
                "#endif\n"
                "    if (!lmb_ran && !lmb_failed)\n"
                "    layers_forward_range(model, (float *)request->output, (int)request->rows,\n"
                "                         (int)request->position, (int)engine->layer_begin,\n"
                "                         (int)engine->layer_end, 0, NULL);\n")
    text = once(text,
                "    model->kv_len = 0;\n    pthread_mutex_unlock(&engine->run_lock);\n    session->position += request->rows;\n    return 0;\n",
                "    model->kv_len = 0;\n    pthread_mutex_unlock(&engine->run_lock);\n"
                "    if (lmb_failed)\n"
                "        return coli_segment_adapter_error(error, error_size,\n"
                "            \"the CUDA device was lost with this session's state on it\");\n"
                "    session->position += request->rows;\n    return 0;\n")
    # A snapshot reads the host's state; a restore and a destroy replace it.
    text = once(text,
                "    Qwen36SegmentSession *session = (Qwen36SegmentSession *)session_impl;\n"
                "    ColiSegmentStateSpan *spans = NULL; size_t count = 0, payload_bytes;\n"
                "    if (!session || qwen36_segment_spans(session, session->position, &spans,",
                "    Qwen36SegmentSession *session = (Qwen36SegmentSession *)session_impl;\n"
                "    ColiSegmentStateSpan *spans = NULL; size_t count = 0, payload_bytes;\n"
                "#ifdef COLI_CUDA\n"
                "    if (session) {\n"
                "        pthread_mutex_lock(&session->engine->run_lock);\n"
                "        if (session->engine->lmb_chain_owner == session) lmb_q36_chain_settle(session->engine, 1);\n"
                "        pthread_mutex_unlock(&session->engine->run_lock);\n"
                "        if (session->lmb_state_lost)\n"
                "            return coli_segment_adapter_error(error, error_size,\n"
                "                \"the CUDA device was lost with this session's state on it\");\n"
                "    }\n"
                "#endif\n"
                "    if (!session || qwen36_segment_spans(session, session->position, &spans,")
    text = once(text,
                "    Qwen36SegmentSession *session = (Qwen36SegmentSession *)session_impl;\n"
                "    ColiSegmentSnapshotHeader header;\n",
                "    Qwen36SegmentSession *session = (Qwen36SegmentSession *)session_impl;\n"
                "    ColiSegmentSnapshotHeader header;\n"
                "#ifdef COLI_CUDA\n"
                "    if (session) {\n"
                "        pthread_mutex_lock(&session->engine->run_lock);\n"
                "        if (session->engine->lmb_chain_owner == session) lmb_q36_chain_settle(session->engine, 0);\n"
                "        pthread_mutex_unlock(&session->engine->run_lock);\n"
                "    }\n"
                "#endif\n")
    text = once(text, "    if (!result) session->position = header.position;\n    return result;\n",
                "    if (!result) { session->position = header.position; session->lmb_state_lost = 0; }\n    return result;\n")
    text = once(text,
                "    Qwen36SegmentSession *session = (Qwen36SegmentSession *)session_impl;\n    if (!session) return;\n",
                "    Qwen36SegmentSession *session = (Qwen36SegmentSession *)session_impl;\n    if (!session) return;\n"
                "#ifdef COLI_CUDA\n"
                "    pthread_mutex_lock(&session->engine->run_lock);\n"
                "    if (session->engine->lmb_chain_owner == session) lmb_q36_chain_settle(session->engine, 0);\n"
                "    pthread_mutex_unlock(&session->engine->run_lock);\n"
                "#endif\n")
    # The Segment's range, before the engine's own start sets the chain up.
    text = once(text, "        lmb_gpu_lo = (int)options->layer_begin; lmb_gpu_hi = (int)options->layer_end;\n",
                "        lmb_gpu_lo = (int)options->layer_begin; lmb_gpu_hi = (int)options->layer_end;\n"
                "        lmb_cc_lo = lmb_gpu_lo; lmb_cc_hi = lmb_gpu_hi;\n")
    open(path, "w", encoding="utf-8").write(text)


def olmoe(path):
    """Let an OLMoE Segment run its layers as the engine's CUDA chain.

    OLMoE has no expert tier: the engine's chain holds every layer and every
    expert on the card and ends at the lm_head. The build copy bounds it by
    the Segment's range (its experts and tables sized for that range only) and
    leaves the head out.
    """
    import re
    # A draft block is verified in steps of eight rows because the engine runs
    # up to that many with a decode step's kernels. The two limits are read
    # here so that an engine that changes either stops the build instead of
    # changing what a draft's rows are.
    here = path[:-len("olmoe.c")]
    for name, line in (("cuda_chain.cu", "#define CC_ATTN_DEC_ROWS 8 "), ("cuda_chain.h", "#define CC_MOE_FRAME_ROWS 8\n")):
        if open(here + name, encoding="utf-8").read().count(line) != 1:
            raise SystemExit(f"{name}: expected exactly one '{line.strip()}'")
    chain = path[:-len("olmoe.c")] + "olmoe_cuda_chain.h"
    text = open(chain, encoding="utf-8").read()
    if "LMB_OCC_LO" in text:
        return
    text = once(text, "static int occ_geometry_ok(const Cfg *c) {",
                "/* Lumabri: the layers of one Segment (tools/prepare_cuda_segment.py). -1: every layer. */\n"
                "static int lmb_occ_lo = 0, lmb_occ_hi = -1, lmb_occ_lost = 0;\n"
                "#define LMB_OCC_LO lmb_occ_lo\n"
                "#define LMB_OCC_HI(n) (lmb_occ_hi < 0 ? (n) : lmb_occ_hi)\n"
                "static int occ_geometry_ok(const Cfg *c) {")
    loops = re.compile(r"for \(int i = 0; i < (L|c->n_layers|m->c\.n_layers)( && ok)?; i\+\+\)")
    text, count = loops.subn(lambda m: "for (int i = LMB_OCC_LO; i < LMB_OCC_HI(%s)%s; i++)" % (m.group(1), m.group(2) or ""), text)
    if count != 15:
        raise SystemExit("prepare_cuda_segment: %d layer loops in the OLMoE chain, expected 15" % count)
    for old, new in (
            ("for (int i = 0; a[k] && i < L; i++)", "for (int i = LMB_OCC_LO; a[k] && i < LMB_OCC_HI(L); i++)"),
            ("for (int i = 0; ok && i < L; i++) for (int x = 0; x < E; x++) occ_entry(ch, m, i, x, base, &tb[(size_t)i * E + x]);",
             "for (int i = LMB_OCC_LO; ok && i < LMB_OCC_HI(L); i++) for (int x = 0; x < E; x++) occ_entry(ch, m, i, x, base, &tb[(size_t)(i - LMB_OCC_LO) * E + x]);"),
            ("            for (int i = 0; i < L && i < 256; i++) rg[i] = (CcRegion){(size_t)i * lk, (size_t)i * lk, (size_t)n * c->topk};\n"
             "            ok = L <= 256 && cc_copy_regions(ch->idsd, ch->ids, rg, L);",
             "            int lmb_n = 0;\n"
             "            for (int i = LMB_OCC_LO; i < LMB_OCC_HI(L) && lmb_n < 256; i++) rg[lmb_n++] = (CcRegion){(size_t)i * lk, (size_t)i * lk, (size_t)n * c->topk};\n"
             "            ok = LMB_OCC_HI(L) - LMB_OCC_LO <= 256 && cc_copy_regions(ch->idsd, ch->ids, rg, lmb_n);"),
            # The experts and their table: the Segment's layers only.
            ("ex = (size_t)L * E * ch->ex_stride, need", "ex = (size_t)(LMB_OCC_HI(L) - LMB_OCC_LO) * E * ch->ex_stride, need"),
            ("cc_write(ch->ex, (size_t)i * E * ch->ex_stride / 4, buf,", "cc_write(ch->ex, (size_t)(i - LMB_OCC_LO) * E * ch->ex_stride / 4, buf,"),
            ("    CcExpert *tb = base ? malloc((size_t)L * E * sizeof(CcExpert)) : NULL;",
             "    const size_t lmb_entries = (size_t)(LMB_OCC_HI(L) - LMB_OCC_LO) * E;\n"
             "    CcExpert *tb = base ? malloc(lmb_entries * sizeof(CcExpert)) : NULL;"),
            ("    ch->tab = ok ? cc_buf((size_t)L * E * sizeof(CcExpert), CC_DEV) : NULL;\n"
             "    ok = ok && ch->tab && cc_begin() && cc_write(ch->tab, 0, tb, (size_t)L * E * sizeof(CcExpert)) && cc_submit(1);",
             "    ch->tab = ok ? cc_buf(lmb_entries * sizeof(CcExpert), CC_DEV) : NULL;\n"
             "    ok = ok && ch->tab && cc_begin() && cc_write(ch->tab, 0, tb, lmb_entries * sizeof(CcExpert)) && cc_submit(1);"),
            ("    const char *g = base + ((size_t)i * c->n_experts + e) * ch->ex_stride;",
             "    const char *g = base + ((size_t)(i - LMB_OCC_LO) * c->n_experts + e) * ch->ex_stride;"),
            ("    CcMoe mp = {n, K, D, c->inter, ch->fmt[i], 0, 0, 3, i * E, 0,", "    CcMoe mp = {n, K, D, c->inter, ch->fmt[i], 0, 0, 3, (i - LMB_OCC_LO) * E, 0,"),
            # A Segment has no lm_head and no final norm.
            ("    memcpy(arena + ch->o_final, m->final_norm, D * sizeof(float));",
             "    if (lmb_occ_hi < 0) memcpy(arena + ch->o_final, m->final_norm, D * sizeof(float));"),
            ("    ok = ok && (ch->head = occ_mat(dev, m->lm_head, &m->ghead, D, c->vocab));",
             "    if (lmb_occ_hi < 0) ok = ok && (ch->head = occ_mat(dev, m->lm_head, &m->ghead, D, c->vocab));"),
            ("        if (ok && last) ok = occ_norm(", "        if (ok && last && lmb_occ_hi < 0) ok = occ_norm("),
            ("        if (last) memcpy(logit, cc_ptr(ch->outd), (size_t)c->vocab * sizeof(float));",
             "        if (last && lmb_occ_hi < 0) memcpy(logit, cc_ptr(ch->outd), (size_t)c->vocab * sizeof(float));"),
            # No token ids in a Segment: nothing to rebuild a lost device's rows
            # from. The loss is reported, never papered over.
            ("    memcpy(ch->fed + pos_base, ids, (size_t)S * sizeof(int));",
             "    if (ids) memcpy(ch->fed + pos_base, ids, (size_t)S * sizeof(int));"),
            ("    if (ch->fed && len <= ch->cap) memcpy(ch->fed, ids, (size_t)len * sizeof(int));",
             "    if (ids && ch->fed && len <= ch->cap) memcpy(ch->fed, ids, (size_t)len * sizeof(int));"),
            ("    if (!ch || ch->host_kv >= pos_base) return;\n",
             "    if (!ch || ch->host_kv >= pos_base) return;\n"
             "    if (lmb_occ_hi >= 0) { lmb_occ_lost = 1; return; }\n")):
        text = once(text, old, new)
    text = once(text, '"[CUDA] olmoe chain: every layer on device %d with its %d experts (%s; %.2f GiB), the head too, "',
                '"[CUDA] olmoe chain: %s on device %d with its %d experts (%s; %.2f GiB)%s, "')
    text = once(text, '"(COLI_CUDA_CHAIN=0: the CPU)\\n", dev, E, m->gx ? gq_type_name(m->gx_t[0]) : "int8 rows", ex / 1073741824.0,\n',
                '"(COLI_CUDA_CHAIN=0: the CPU)\\n", lmb_occ_hi < 0 ? "every layer" : "a Segment\'s layers", dev, E,\n'
                '            m->gx ? gq_type_name(m->gx_t[0]) : "int8 rows", ex / 1073741824.0, lmb_occ_hi < 0 ? ", the head too" : "",\n')
    open(chain, "w", encoding="utf-8").write(text)

    text = open(path, encoding="utf-8").read()
    text = once(text, "    uint32_t layer_begin, layer_end, context_tokens;\n    pthread_mutex_t run_lock;\n} OlmoeSegmentEngine;",
                "    uint32_t layer_begin, layer_end, context_tokens;\n    pthread_mutex_t run_lock;\n"
                "    void *lmb_chain_owner;   /* the session whose rows the CUDA chain holds */\n} OlmoeSegmentEngine;")
    text = once(text, "    float **K, **V;\n    uint32_t context_tokens, position;\n} OlmoeSegmentSession;",
                "    float **K, **V;\n    uint32_t context_tokens, position;\n"
                "    int lmb_state_lost;   /* its rows were on a device that was lost */\n} OlmoeSegmentSession;")
    helper = (
        "#ifdef COLI_CUDA\n"
        "#define LMB_OLMOE_SEGMENT_BACKENDS (COLI_SEGMENT_CAP_CPU | COLI_SEGMENT_CAP_CUDA)\n"        "/* The rows of one step the chain still runs with a decode step's kernels: the engine's\n"
        " * CC_ATTN_DEC_ROWS and CC_MOE_FRAME_ROWS, both read where the build copy is prepared. */\n"
        "#define LMB_OLMOE_VERIFY_ROWS 8u\n"
        "/* Lumabri: the chain keeps a conversation's newest KV rows on the card and brings them\n"
        " * to the host when asked. They go back to the session that owns them before another one\n"
        " * runs and before anything reads or replaces them (tools/prepare_cuda_segment.py). */\n"
        "static void lmb_olmoe_chain_settle(OlmoeSegmentEngine *engine, int keep) {\n"
        "    OlmoeSegmentSession *owner = (OlmoeSegmentSession *)engine->lmb_chain_owner;\n"
        "    Model *model = &engine->model; OccChain *ch = g_occ;\n"
        "    if (!owner || !ch || !ch->ok) { engine->lmb_chain_owner = NULL; return; }\n"
        "    model->K = owner->K; model->V = owner->V;\n"
        "    model->max_t = (int)owner->context_tokens; model->kv_len = (int)owner->position;\n"
        "    if (ch->host_kv < (int)owner->position && (cc_lost() || !occ_sync(ch, model, (int)owner->position))) {\n"
        "        ch->failed = 1; lmb_occ_lost = 1; owner->lmb_state_lost = 1;\n"
        "    }\n"
        "    if (!keep || ch->failed) {\n"
        "        /* the host's rows are the truth again; a mirror made for these pointers is not reused */\n"
        "        for (int i = 0; i < model->c.n_layers; i++) ch->kv_valid[i] = 0;\n"
        "        ch->host_kv = (int)owner->position; ch->hostK = NULL;\n"
        "        engine->lmb_chain_owner = NULL;\n"
        "    }\n"
        "    model->K = NULL; model->V = NULL; model->max_t = 0; model->kv_len = 0;\n"
        "}\n"
        "/* One request through the chain. 1: done there; 0: the CPU runs it; -1: the state is lost. */\n"
        "static int lmb_olmoe_chain_run(OlmoeSegmentEngine *engine, OlmoeSegmentSession *session,\n"
        "                               const ColiSegmentRunRequest *request, float *rows, int count, int position) {\n"
        "    Model *model = &engine->model; OccChain *ch = g_occ;\n"
        "    if (session->lmb_state_lost) return -1;\n"
        "    if (!ch || !ch->ok || ch->failed) return 0;\n"
        "    if (engine->lmb_chain_owner != session) {\n"
        "        lmb_olmoe_chain_settle(engine, 0);\n"
        "        model->K = session->K; model->V = session->V;\n"
        "        model->max_t = (int)session->context_tokens; model->kv_len = position;\n"
        "        if (ch->failed) return 0;\n"
        "        ch->host_kv = position;\n"
        "    }\n"
        "    if (ch->host_kv > position) ch->host_kv = position;\n"
        "    for (int i = 0; i < model->c.n_layers; i++) if (ch->kv_valid[i] > position) ch->kv_valid[i] = position;\n"
        "    engine->lmb_chain_owner = session;\n"
        "    lmb_occ_lost = 0;\n"
        "    const int *lmb_ids = request->token_ids ? (const int *)request->token_ids + (position - (int)request->position) : NULL;\n"
        "    if (occ_forward(model, lmb_ids, rows, count, position, 1, NULL)) return 1;\n"
        "    engine->lmb_chain_owner = NULL;\n"
        "    if (lmb_occ_lost) { session->lmb_state_lost = 1; return -1; }\n"
        "    occ_cpu_step(model, position);\n"
        "    return 0;\n"
        "}\n"
        "#else\n"
        "#define LMB_OLMOE_SEGMENT_BACKENDS COLI_SEGMENT_CAP_CPU\n"
        "#endif\n")
    text = once(text, "static void olmoe_segment_model_destroy(OlmoeSegmentEngine *engine) {",
                helper + "static void olmoe_segment_model_destroy(OlmoeSegmentEngine *engine) {")
    text = once(text, "        (options->backend_mask & ~COLI_SEGMENT_CAP_CPU))",
                "        (options->backend_mask & ~LMB_OLMOE_SEGMENT_BACKENDS))")
    return text


def olmoe_finish(path, text):
    run_old = (
        "    if (request->reserved_u64[0] == LMB_SEGMENT_RUN_PROVISIONAL) {\n"
        "        size_t width = request->input_bytes / sizeof(float) / request->rows;\n"
        "        for (uint32_t row = 0; row < request->rows; row++) {\n"
        "            model->kv_len = (int)(session->position + row);\n"
        "            layers_forward_range(model, (float *)request->output + (size_t)row * width, 1,\n"
        "                                 (int)(request->position + row), (int)engine->layer_begin,\n"
        "                                 (int)engine->layer_end, 0);\n"
        "        }\n"
        "    } else\n"
        "    layers_forward_range(model, (float *)request->output, (int)request->rows,\n"
        "                         (int)request->position, (int)engine->layer_begin,\n"
        "                         (int)engine->layer_end, 0);\n")
    run_new = (
        "    int lmb_failed = 0;\n"
        "    if (request->reserved_u64[0] == LMB_SEGMENT_RUN_PROVISIONAL) {\n"
        "        size_t width = request->input_bytes / sizeof(float) / request->rows;\n"
        "        int lmb_block = 0;\n"
        "#ifdef COLI_CUDA\n"
        "        /* Up to LMB_OLMOE_VERIFY_ROWS rows the chain runs a step with the kernels of a\n"
        "         * decode step (the engine's own limit for a verify), so those rows are the rows\n"
        "         * it gives one at a time, byte for byte, and they cost one launch. A larger\n"
        "         * block goes in steps of that many. The CPU's batched forward is a different\n"
        "         * kernel from its decode step and stays row by row. */\n"
        "        for (uint32_t lmb_at = 0; lmb_at < request->rows; lmb_at += LMB_OLMOE_VERIFY_ROWS) {\n"
        "            uint32_t lmb_n = request->rows - lmb_at < LMB_OLMOE_VERIFY_ROWS ? request->rows - lmb_at : LMB_OLMOE_VERIFY_ROWS;\n"
        "            int lmb_ran = lmb_olmoe_chain_run(engine, session, request, (float *)request->output + (size_t)lmb_at * width,\n"
        "                                              (int)lmb_n, (int)(request->position + lmb_at));\n"
        "            if (lmb_ran < 0) { lmb_failed = 1; break; }\n"
        "            if (!lmb_ran) {   /* the CPU from this row on: the host holds every row below it */\n"
        "                for (uint32_t row = lmb_at; row < request->rows; row++) {\n"
        "                    model->kv_len = (int)(session->position + row);\n"
        "                    layers_forward_range(model, (float *)request->output + (size_t)row * width, 1,\n"
        "                                         (int)(request->position + row), (int)engine->layer_begin,\n"
        "                                         (int)engine->layer_end, 0);\n"
        "                }\n"
        "                break;\n"
        "            }\n"
        "        }\n"
        "        lmb_block = 1;\n"
        "#endif\n"
        "        for (uint32_t row = 0; row < request->rows && !lmb_block && !lmb_failed; row++) {\n"
        "            model->kv_len = (int)(session->position + row);\n"
        "            layers_forward_range(model, (float *)request->output + (size_t)row * width, 1,\n"
        "                                 (int)(request->position + row), (int)engine->layer_begin,\n"
        "                                 (int)engine->layer_end, 0);\n"
        "        }\n"
        "    } else {\n"
        "        int lmb_ran = 0;\n"
        "#ifdef COLI_CUDA\n"
        "        lmb_ran = lmb_olmoe_chain_run(engine, session, request, (float *)request->output, (int)request->rows,\n"
        "                                      (int)request->position);\n"
        "        if (lmb_ran < 0) lmb_failed = 1;\n"
        "#endif\n"
        "        if (!lmb_ran && !lmb_failed)\n"
        "    layers_forward_range(model, (float *)request->output, (int)request->rows,\n"
        "                         (int)request->position, (int)engine->layer_begin,\n"
        "                         (int)engine->layer_end, 0);\n"
        "    }\n")
    text = once(text, run_old, run_new)
    text = once(text,
                "    model->K = NULL; model->V = NULL; model->max_t = 0; model->kv_len = 0;\n"
                "    pthread_mutex_unlock(&engine->run_lock);\n    session->position += request->rows;\n    return 0;\n",
                "    model->K = NULL; model->V = NULL; model->max_t = 0; model->kv_len = 0;\n"
                "    pthread_mutex_unlock(&engine->run_lock);\n"
                "    if (lmb_failed)\n"
                "        return coli_segment_adapter_error(error, error_size,\n"
                "            \"the CUDA device was lost with this session's state on it\");\n"
                "    session->position += request->rows;\n    return 0;\n")
    settle = ("#ifdef COLI_CUDA\n"
              "    pthread_mutex_lock(&session->engine->run_lock);\n"
              "    if (session->engine->lmb_chain_owner == session) lmb_olmoe_chain_settle(session->engine, %d);\n"
              "    pthread_mutex_unlock(&session->engine->run_lock);\n"
              "#endif\n")
    text = once(text, "    OlmoeSegmentSession *session = (OlmoeSegmentSession *)session_impl;\n    if (!session) return;\n",
                "    OlmoeSegmentSession *session = (OlmoeSegmentSession *)session_impl;\n    if (!session) return;\n" + settle % 0)
    text = once(text,
                "    OlmoeSegmentSession *session = (OlmoeSegmentSession *)session_impl;\n    size_t payload_bytes;\n"
                "    if (!session || olmoe_segment_payload_size(session, session->position,",
                "    OlmoeSegmentSession *session = (OlmoeSegmentSession *)session_impl;\n    size_t payload_bytes;\n"
                "#ifdef COLI_CUDA\n"
                "    if (session) {\n"
                "        pthread_mutex_lock(&session->engine->run_lock);\n"
                "        if (session->engine->lmb_chain_owner == session) lmb_olmoe_chain_settle(session->engine, 1);\n"
                "        pthread_mutex_unlock(&session->engine->run_lock);\n"
                "        if (session->lmb_state_lost)\n"
                "            return coli_segment_adapter_error(error, error_size,\n"
                "                \"the CUDA device was lost with this session's state on it\");\n"
                "    }\n"
                "#endif\n"
                "    if (!session || olmoe_segment_payload_size(session, session->position,")
    text = once(text,
                "    OlmoeSegmentSession *session = (OlmoeSegmentSession *)session_impl;\n    ColiSegmentSnapshotHeader header;\n",
                "    OlmoeSegmentSession *session = (OlmoeSegmentSession *)session_impl;\n    ColiSegmentSnapshotHeader header;\n"
                "#ifdef COLI_CUDA\n    if (session) {\n" + (settle % 0).replace("#ifdef COLI_CUDA\n", "").replace("#endif\n", "") + "    }\n#endif\n")
    text = once(text, "    session->position = header.position;\n", "    session->position = header.position; session->lmb_state_lost = 0;\n")
    # A rewind keeps the rows below the new position. Where the chain holds
    # this session's rows they stay on the card: the rows it still owns end at
    # the new position, exactly as the engine's own step from an earlier
    # position leaves them, and nothing is read down or sent up again. A
    # rejected draft therefore costs its rows and no transfer.
    text = once(text, '            error, error_size, "OLMoE Segment cannot rewind forwards");\n    session->position = (uint32_t)position;\n',
                '            error, error_size, "OLMoE Segment cannot rewind forwards");\n'
                "#ifdef COLI_CUDA\n"
                "    pthread_mutex_lock(&session->engine->run_lock);\n"
                "    if (session->engine->lmb_chain_owner == session && g_occ && g_occ->ok && !g_occ->failed) {\n"
                "        OccChain *ch = g_occ; int lmb_to = (int)position;\n"
                "        for (int i = 0; i < session->engine->model.c.n_layers; i++)\n"
                "            if (ch->kv_valid[i] > lmb_to) ch->kv_valid[i] = lmb_to;\n"
                "        if (ch->host_kv > lmb_to) ch->host_kv = lmb_to;\n"
                "    } else if (session->engine->lmb_chain_owner == session) {\n"
                "        lmb_olmoe_chain_settle(session->engine, 0);\n"
                "    }\n"
                "    pthread_mutex_unlock(&session->engine->run_lock);\n"
                "#endif\n"
                "    session->position = (uint32_t)position;\n")
    # The card for this range, before the model is loaded: the engine starts
    # its chain at the end of the load.
    text = once(text, "    model_init_range(&engine->model, options->model_dir, cap, 8,",
                "#ifdef COLI_CUDA\n"
                "    if (options->backend_mask & COLI_SEGMENT_CAP_CUDA) {\n"
                "        setenv(\"COLI_CUDA\", \"1\", 1);\n"
                "        lmb_occ_lo = (int)engine->layer_begin; lmb_occ_hi = (int)engine->layer_end;\n"
                "        fprintf(stderr, \"[lumabri-gpu] CUDA requested for layers %d:%d\\n\", lmb_occ_lo, lmb_occ_hi);\n"
                "    }\n"
                "#endif\n"
                "    model_init_range(&engine->model, options->model_dir, cap, 8,")
    # The engine starts its chain from the whole-model load only.
    text = once(text, "                     (int)options->layer_begin, (int)options->layer_end, 0, 0);\n",
                "                     (int)options->layer_begin, (int)options->layer_end, 0, 0);\n"
                "#ifdef COLI_CUDA\n"
                "    if (options->backend_mask & COLI_SEGMENT_CAP_CUDA) {\n"
                "        engine->model.max_t = (int)options->context_tokens;   /* the KV mirror's size */\n"
                "        occ_start(&engine->model);\n"
                "        engine->model.max_t = 0;\n"
                "    }\n"
                "#endif\n")
    text = once(text, "                          COLI_SEGMENT_CAP_CPU;\n",
                "                          COLI_SEGMENT_CAP_CPU;\n"
                "#ifdef COLI_CUDA\n"
                "    /* Reported only when the chain is really up. */\n"
                "    if ((options->backend_mask & COLI_SEGMENT_CAP_CUDA) && g_occ && g_occ->ok)\n"
                "        capabilities->flags |= COLI_SEGMENT_CAP_CUDA;\n"
                "#endif\n")
    open(path, "w", encoding="utf-8").write(text)


def main():
    path = sys.argv[1]
    if path.endswith("qwen38.c"):
        return qwen38(path)
    if path.endswith("olmoe.c"):
        text = olmoe(path)
        return olmoe_finish(path, text) if text else None
    text = open(path, encoding="utf-8").read()
    if "lmb_q36_gpu_start" in text:
        return qwen36_chain(path)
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
    qwen36_chain(path)


if __name__ == "__main__":
    main()
