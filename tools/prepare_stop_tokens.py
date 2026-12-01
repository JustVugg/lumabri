#!/usr/bin/env python3
"""Make the Qwen3.6-family and GLM Edges report where a reply ends.

The pinned engine's Edge adapters for these families report no end token:
their standalone programs know the model's stop tokens, the adapters do not
pass them on, and a household chat ran to its token limit, writing the next
turn itself. This edits Lumabri's build copy, never the engine source: each
Edge collects the stop tokens the engine already knows, reports the first as
its end token and folds the others into it (engine_patches/stop_fold.h).
Every anchor must match exactly once.
"""
import sys
from pathlib import Path


def once(text, old, new):
    if text.count(old) != 1:
        raise SystemExit("prepare_stop_tokens: anchor matched %d times: %r" % (text.count(old), old[:70]))
    return text.replace(old, new)


def field(text, closing):
    """Add the stop set to an Edge engine struct, and the header before it."""
    end = text.index(closing)
    start = text.rindex("typedef struct {", 0, end)
    return (text[:start] + '#include "engine_patches/stop_fold.h"\n' + text[start:end] +
            "    LmbStopSet lmb_stops;\n" + text[end:])


def qwen36(root):
    path = root / "qwen36.c"; text = path.read_text()
    if "lmb_stops" in text:
        return
    text = field(text, "} Qwen36EdgeEngine;")
    # The names the engine's own server ends a turn at, the turn's own
    # terminator first, then what the checkpoint declares.
    text = once(text, "    capabilities->eos_token_id = -1;\n    capabilities->resident_bytes = resident;\n",
                "    {\n"
                "        static const char *const names[] = {\"<|im_end|>\", \"<|eot|>\", \"<|end_of_text|>\", \"<|endoftext|>\"};\n"
                "        for (size_t name = 0; name < sizeof names / sizeof *names; name++)\n"
                "            for (int k = 0; k < g_nspecial; k++)\n"
                "                if (!strcmp(g_sp_str[k], names[name])) lmb_stop_add(&engine->lmb_stops, g_sp_id[k], config->vocab);\n"
                "        for (int k = 0; k < g_n_model_eos; k++) lmb_stop_add(&engine->lmb_stops, g_model_eos[k], config->vocab);\n"
                "    }\n"
                "    capabilities->eos_token_id = lmb_stop_primary(&engine->lmb_stops);\n"
                "    capabilities->resident_bytes = resident;\n")
    text = once(text, "        q36_logits_out(config,request->logits+(size_t)row*config->vocab,config->vocab);\n",
                "        q36_logits_out(config,request->logits+(size_t)row*config->vocab,config->vocab);\n"
                "        lmb_stop_fold(&engine->lmb_stops, request->logits + (size_t)row * config->vocab);\n")
    path.write_text(text)


def glm(root):
    path = root / "colibri.c"; text = path.read_text()
    if "lmb_stops" in text:
        return
    text = field(text, "} GlmEdgeEngine;")
    text = once(text, "    capabilities->eos_token_id = -1;\n    capabilities->resident_bytes = resident;\n",
                "    for (int k = 0; k < model->c.n_stop; k++) lmb_stop_add(&engine->lmb_stops, model->c.stop_ids[k], model->c.vocab);\n"
                "    capabilities->eos_token_id = lmb_stop_primary(&engine->lmb_stops);\n"
                "    capabilities->resident_bytes = resident;\n")
    text = once(text, "        lm_logits(&engine->model,request->logits+(size_t)row*config->vocab,normalized,1);\n",
                "        lm_logits(&engine->model,request->logits+(size_t)row*config->vocab,normalized,1);\n"
                "        lmb_stop_fold(&engine->lmb_stops, request->logits + (size_t)row * config->vocab);\n")
    path.write_text(text)


def glm53(root):
    path = root / "glm53.c"; text = path.read_text()
    if "lmb_stops" in text:
        return
    text = field(text, "} Glm53EdgeEngine;")
    text = once(text, "    capabilities->eos_token_id = -1;\n    *engine_impl = engine;\n",
                "    {\n"
                "        int ids[LMB_STOP_MAX];\n"
                "        int count = load_stops(options->model_dir, ids, LMB_STOP_MAX);\n"
                "        for (int k = 0; k < count; k++) lmb_stop_add(&engine->lmb_stops, ids[k], engine->model.c.vocab);\n"
                "    }\n"
                "    capabilities->eos_token_id = lmb_stop_primary(&engine->lmb_stops);\n"
                "    *engine_impl = engine;\n")
    text = once(text, "                         request->logits + (size_t)row * c->vocab, collapsed, normed);\n    }\n    free(collapsed); free(normed);\n    return 0;\n",
                "                         request->logits + (size_t)row * c->vocab, collapsed, normed);\n"
                "        lmb_stop_fold(&engine->lmb_stops, request->logits + (size_t)row * c->vocab);\n"
                "    }\n    free(collapsed); free(normed);\n    return 0;\n")
    path.write_text(text)


def main():
    root = Path(sys.argv[1])
    qwen36(root); glm(root); glm53(root)


if __name__ == "__main__":
    main()
