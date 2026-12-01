#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "lumabri_proto.h"
#include "lumabri_segment.h"
#include "lumabri_segment_discovery.h"
#include "lumabri_sign.h"
#include "lumabri_secure.h"
#include "lumabri_sampling.h"
#include "segment_colibri.h"
#include "src/planner/lumabri_link_evidence.h"
#include "src/runtime/lumabri_v41_contract.h"
#include "src/runtime/lumabri_serve_control.h"
#include "src/runtime/lumabri_compute_broker.h"
#include "src/runtime/lumabri_thread_capacity.h"
#include "lumabri_planner.h"
#include "src/runtime/lumabri_chat_checkpoint.h"
#include "src/runtime/lumabri_memlock.h"
#include "src/runtime/lumabri_vision.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Only Edge kernels take the local permit. Tokenization, networking and
 * waiting for remote Segment results must never hold it (including the
 * loopback Segment on this very computer). Upstream Colibri is unchanged. */
static LmbServeControl *home_edge_control;
static int home_edge_cancel(void *unused) {
    (void)unused;
    return home_edge_control && atomic_load(&home_edge_control->cancelled);
}
#define LMB_EDGE_COMPUTE(name, type) \
static int home_edge_##name(ColiEdgeEngine *edge, type *request, char *error, size_t size) { \
    LmbComputePermit permit = LMB_COMPUTE_INVALID; \
    if (lmb_compute_acquire(&permit, 30000, home_edge_cancel, NULL)) { \
        snprintf(error, size, "Local compute admission unavailable or expired"); return -1; \
    } \
    int rc = coli_edge_##name(edge, request, error, size); \
    lmb_compute_release(&permit); return rc; \
}
LMB_EDGE_COMPUTE(embed, const ColiEdgeEmbedRequest)
LMB_EDGE_COMPUTE(select, ColiEdgeSelectRequest)
LMB_EDGE_COMPUTE(logits, ColiEdgeLogitsRequest)
#undef LMB_EDGE_COMPUTE
#define coli_edge_embed home_edge_embed
#define coli_edge_select home_edge_select
#define coli_edge_logits home_edge_logits

typedef struct {
    LmbSegRouteEntry route;
    LmbSocket fd;
    int direct_failed;
    int opened;
    int failure_transport;
    int open_stale; /* authenticated, matching OPEN rejection; never a RUN retry */
    char transport_error[256];
    char operation_error[320];
    LmbSegOpen open;
    uint64_t sequence;
    uint64_t position;
    uint8_t *snapshot;
    size_t snapshot_bytes;
    uint64_t snapshot_sequence;
    uint64_t snapshot_position;
    LmbLinkEvidence link;
    uint8_t *feedback; /* head only: committed tail delta of this conversation */
    size_t feedback_bytes;
    uint32_t draft_rows; /* rows per block this session's OPEN_R offered; 0 none */
} RemoteSegment;

typedef struct {
    int active;
    uint64_t route_generation;
    RemoteSegment chain[LMB_SEG_ROUTE_MAX];
    size_t chain_count;
    /* Tokens whose state is already committed on every remote range. The
     * final sampled token is deliberately absent until the next turn sends
     * it through the chain. */
    int32_t *committed_tokens;
    size_t committed_count;
    size_t checkpoint_count;
    int image_turn; /* token IDs alone cannot identify image embeddings */
    void *draft_head; /* the Edge draft head's rows of this conversation; outlives a reset */
} SegmentConversation;

#include "lumabri_metrics.h"
#include "lumabri_stage_metrics.h"
#include "src/runtime/lumabri_request_seed.h"
#include "src/runtime/lumabri_draft.h"
#include "src/runtime/lumabri_draft_head.h"

/* Explicit setting, off unless asked for (docs/DRAFTS.md). */
static LmbDraftSetting segment_drafts = { LMB_DRAFT_OFF, LMB_DRAFT_DEFAULT_ROWS };
static LmbDraftScript segment_draft_script; /* gates only: LUMABRI_DRAFT_SCRIPT */

typedef struct {
    uint32_t begin, end;
    LmbSegOwner owner;
    LmbStageMetrics timing;
} StageObservation;

typedef struct {
    char *text;
    size_t text_bytes;
    int32_t *tokens;
    size_t token_count;
    size_t prompt_count;
    int ended_by_eos;
    double elapsed_seconds;
    double decode_seconds;
    LmbGenerationMetrics metrics;
    int stages_valid;
    int replica_unavailable;
    LmbDraftMetrics drafts; /* all zero when the reply used no draft rounds */
    uint32_t head_proposed, head_accepted; /* the part of drafts.* the Edge draft head proposed */
    size_t stage_count;
    StageObservation stages[LMB_SEG_ROUTE_MAX];
    LmbLinkEvidence links[LMB_SEG_ROUTE_MAX];
} GenerationResult;

typedef enum {
    GEN_EVENT_PREFILL,
    GEN_EVENT_DECODE,
    GEN_EVENT_DATA,
    GEN_EVENT_FAILOVER,
    GEN_EVENT_CHECKPOINT,
} GenerationEventKind;

typedef int (*GenerationEventFn)(void *opaque, GenerationEventKind kind,
                                 size_t current, size_t total,
                                 const void *data, size_t data_bytes);

static int retry_first_run;
static int segment_direct_only;
static const char *segment_tracker;
static uint64_t segment_wire_bytes;
static uint64_t segment_backend_mask;
static double monotonic_seconds(void);

#define SEGMENT_FRAME_READY "\x01\x01" "READY" "\x01\x01"
#define REMOTE_SNAPSHOT_CHUNK (1u << 20)

static void sleep_ms(unsigned ms) {
    struct timespec ts = { (time_t)(ms / 1000u),
                           (long)(ms % 1000u) * 1000000L };
    while (nanosleep(&ts, &ts) && errno == EINTR) { }
}

static const char *arg_value(int argc, char **argv, const char *name) {
    for (int i = 1; i + 1 < argc; i++) if (!strcmp(argv[i], name)) return argv[i + 1];
    return NULL;
}

static int has_arg(int argc, char **argv, const char *name) {
    for (int i = 1; i < argc; i++) if (!strcmp(argv[i], name)) return 1;
    return 0;
}

static void usage(const char *program) {
    fprintf(stderr,
        "usage: %s --engine ID --model-dir DIR --model NAME "
        "--tracker HOST:PORT [--model-root HEX64 --tokenizer-root HEX64] "
        "((--prompt TEXT | --prompt-ids CSV) | --serve) "
        "[--expect-ids CSV] [--tokens N] [--context N] [--max-rows N] "
        "[--temperature F --top-p F --seed N] "
        "[--drafts off|lookup|head|auto] [--draft-rows 2..16] "
        "[--discovery-timeout-ms N] [--retry-first-run] [--direct-only] [--json] "
        "[--checkpoint-signer HEX64 --model-bytes N (native Windows)]\n",
        program);
}

static int parse_double(const char *text, double minimum, double maximum,
                        double *value) {
    if (!text || !*text || !value || minimum > maximum) return -1;
    char *end = NULL;
    errno = 0;
    double parsed = strtod(text, &end);
    if (errno || end == text || *end || !isfinite(parsed) ||
        parsed < minimum || parsed > maximum) return -1;
    *value = parsed;
    return 0;
}

static int parse_u64(const char *text, uint64_t *value) {
    if (!text || !*text || !value || text[0] == '-') return -1;
    char *end = NULL;
    errno = 0;
    unsigned long long parsed = strtoull(text, &end, 10);
    if (errno || end == text || *end) return -1;
    *value = (uint64_t)parsed;
    return 0;
}

static uint64_t sampler_seed(const char *requested) {
    uint64_t seed = 0;
    const char *text = requested ? requested : getenv("LUMABRI_SAMPLE_SEED");
    if (text && !parse_u64(text, &seed)) return seed;
    lmb_random((uint8_t *)&seed, sizeof seed);
    return seed;
}

static int model_identity_resolve(const char *tracker, const char *model,
                                  const char *model_root_text,
                                  const char *tokenizer_root_text,
                                  uint8_t model_root[32],
                                  uint8_t tokenizer_root[32]) {
    if (model_root_text || tokenizer_root_text) {
        if (!model_root_text || !tokenizer_root_text ||
            lmb_hex_root(model_root_text, model_root) ||
            lmb_hex_root(tokenizer_root_text, tokenizer_root))
            return -1;
        return 0;
    }
    LmbModelIdentity identity;
    if (lmb_model_identity_get(tracker, model, &identity)) return -1;
    const char *pubkey = getenv("LUMABRI_PUBKEY");
    if (pubkey && pubkey[0]) {
        LmbTrustKeys trust = {0};
        size_t bytes = 0;
        uint8_t *message = lmb_model_id_msg(identity.model, identity.root,
                                            &bytes);
        int bad = lmb_trust_load_spec(&trust, pubkey) || !identity.has_sig ||
                  !message || lmb_trust_verify(&trust, identity.sig,
                                               message, bytes);
        free(message);
        if (bad) return -1;
    }
    memcpy(model_root, identity.root, 32);
    /* tokenizer.json belongs to the signed inventory represented by this
     * root, so the aggregate identity is also a stable tokenizer identity. */
    memcpy(tokenizer_root, identity.root, 32);
    return 0;
}

static int parse_ids(const char *text, int32_t **ids, size_t *count) {
    if (!text || !*text || !ids || !count) return -1;
    size_t n = 1;
    for (const char *p = text; *p; p++) if (*p == ',') n++;
    int32_t *values = malloc(n * sizeof *values);
    if (!values) return -1;
    const char *p = text;
    for (size_t i = 0; i < n; i++) {
        char *end = NULL;
        errno = 0;
        long value = strtol(p, &end, 10);
        if (errno || end == p || value < INT32_MIN || value > INT32_MAX ||
            (i + 1 < n ? *end != ',' : *end != '\0')) {
            free(values); return -1;
        }
        values[i] = (int32_t)value;
        p = end + (i + 1 < n);
    }
    *ids = values; *count = n;
    return 0;
}

static int select_chain(const LmbSegRouteSnapshot *snapshot, uint32_t layers,
                        uint32_t required_context, uint32_t required_rows,
                        RemoteSegment *chain, size_t *chain_count) {
    *chain_count=0;
    if (snapshot->count>LMB_SEG_ROUTE_MAX) return -1;
    uint64_t completion_us[LMB_SEG_ROUTE_MAX] = {0};
    uint64_t fallback_layers[LMB_SEG_ROUTE_MAX] = {0};
    uint64_t load_cost[LMB_SEG_ROUTE_MAX] = {0};
    uint32_t hops[LMB_SEG_ROUTE_MAX] = {0};
    unsigned viable[LMB_SEG_ROUTE_MAX] = {0};
    for (uint32_t pass = 0; pass < snapshot->count; pass++) {
        int changed = 0;
        for (uint32_t i = 0; i < snapshot->count; i++) {
            const LmbSegRouteEntry *entry = &snapshot->entries[i];
            if ((entry->advert.flags & LMB_SEG_ADVERT_DRAINING) ||
                !lmb_backend_matches(segment_backend_mask, entry->advert.capabilities) ||
                !(entry->transport & (LMB_SEG_TRANSPORT_DIRECT |
                                      LMB_SEG_TRANSPORT_RELAY)) ||
                entry->advert.layer_begin >= entry->advert.layer_end ||
                entry->advert.layer_end > layers ||
                entry->advert.max_context < required_context ||
                entry->advert.max_rows < required_rows) continue;
            /* --fallback means "my compute streams from disk: use me only
             * when nothing resident covers these layers". predicted_us
             * measures the NETWORK, not the compute — ranking by it first
             * meant a probed disk-streaming origin beat a resident donor
             * whose relay route keeps an unprobed prior forever, and the
             * donor never played (observed in the field). Fallback layers
             * now outrank latency; an unreachable donor (circuit open,
             * sentinel prediction) counts as fallback so a dead replica
             * cannot outrank a healthy origin. */
            int degraded = (entry->advert.flags & LMB_SEG_ADVERT_FALLBACK) ||
                           entry->predicted_us >= UINT64_MAX / 4u;
            uint64_t own_fallback = degraded
                    ? entry->advert.layer_end - entry->advert.layer_begin : 0;
            uint64_t own_load = (uint64_t)entry->advert.queue_depth +
                                entry->advert.inflight;
            /* Keep residency authoritative. Among comparable routes, add
             * measured one-row RUN compute only after enough valid samples. */
            uint64_t own_completion = lmb_seg_completion_us(entry);
            if (entry->advert.layer_end == layers) {
                if (!viable[i] || own_fallback < fallback_layers[i] ||
                    (own_fallback == fallback_layers[i] &&
                     own_completion < completion_us[i]) ||
                    (own_fallback == fallback_layers[i] &&
                     own_completion == completion_us[i] && 1 < hops[i]) ||
                    (own_fallback == fallback_layers[i] &&
                     own_completion == completion_us[i] && hops[i] == 1 &&
                     own_load < load_cost[i])) {
                    viable[i] = 1;
                    completion_us[i] = own_completion;
                    fallback_layers[i] = own_fallback;
                    load_cost[i] = own_load;
                    hops[i] = 1;
                    changed = 1;
                }
                continue;
            }
            int found = 0;
            uint64_t best_completion = UINT64_MAX;
            uint64_t best_fallback = UINT64_MAX, best_load = UINT64_MAX;
            uint32_t best_hops = UINT32_MAX;
            for (uint32_t j = 0; j < snapshot->count; j++) {
                if (!viable[j] || snapshot->entries[j].advert.layer_begin !=
                                  entry->advert.layer_end) continue;
                uint64_t candidate_fallback = own_fallback + fallback_layers[j];
                uint64_t candidate_load = own_load + load_cost[j];
                uint64_t candidate_completion = completion_us[j] >
                    UINT64_MAX - own_completion ? UINT64_MAX :
                    own_completion + completion_us[j];
                uint32_t candidate_hops = 1 + hops[j];
                if (!found || candidate_fallback < best_fallback ||
                    (candidate_fallback == best_fallback &&
                     candidate_completion < best_completion) ||
                    (candidate_fallback == best_fallback &&
                     candidate_completion == best_completion &&
                     candidate_hops < best_hops) ||
                    (candidate_fallback == best_fallback &&
                     candidate_completion == best_completion &&
                     candidate_hops == best_hops &&
                     candidate_load < best_load)) {
                    found = 1;
                    best_completion = candidate_completion;
                    best_fallback = candidate_fallback;
                    best_hops = candidate_hops;
                    best_load = candidate_load;
                }
            }
            if (found) {
                if (!viable[i] || best_fallback < fallback_layers[i] ||
                    (best_fallback == fallback_layers[i] &&
                     best_completion < completion_us[i]) ||
                    (best_fallback == fallback_layers[i] &&
                     best_completion == completion_us[i] &&
                     best_hops < hops[i]) ||
                    (best_fallback == fallback_layers[i] &&
                     best_completion == completion_us[i] &&
                     best_hops == hops[i] && best_load < load_cost[i])) {
                    viable[i] = 1;
                    completion_us[i] = best_completion;
                    fallback_layers[i] = best_fallback;
                    hops[i] = best_hops;
                    load_cost[i] = best_load;
                    changed = 1;
                }
            }
        }
        if (!changed) break;
    }
    uint32_t cursor = 0;
    size_t count = 0;
    while (cursor < layers && count < LMB_SEG_ROUTE_MAX) {
        const LmbSegRouteEntry *best = NULL;
        for (uint32_t i = 0; i < snapshot->count; i++) {
            const LmbSegRouteEntry *candidate = &snapshot->entries[i];
            if (!viable[i] ||
                candidate->advert.layer_begin != cursor ||
                candidate->advert.layer_end > layers) continue;
            if (!best) { best = candidate; continue; }
            uint32_t best_index = (uint32_t)(best - snapshot->entries);
            if (fallback_layers[i] < fallback_layers[best_index] ||
                (fallback_layers[i] == fallback_layers[best_index] &&
                 completion_us[i] < completion_us[best_index]) ||
                (fallback_layers[i] == fallback_layers[best_index] &&
                 completion_us[i] == completion_us[best_index] &&
                 hops[i] < hops[best_index]) ||
                (fallback_layers[i] == fallback_layers[best_index] &&
                 completion_us[i] == completion_us[best_index] &&
                 hops[i] == hops[best_index] &&
                 load_cost[i] < load_cost[best_index]) ||
                (fallback_layers[i] == fallback_layers[best_index] &&
                 completion_us[i] == completion_us[best_index] &&
                 hops[i] == hops[best_index] &&
                 load_cost[i] == load_cost[best_index] &&
                 (candidate->transport & LMB_SEG_TRANSPORT_DIRECT) &&
                 !(best->transport & LMB_SEG_TRANSPORT_DIRECT)) ||
                (fallback_layers[i] == fallback_layers[best_index] &&
                 completion_us[i] == completion_us[best_index] &&
                 hops[i] == hops[best_index] &&
                 load_cost[i] == load_cost[best_index] &&
                 !!(candidate->transport & LMB_SEG_TRANSPORT_DIRECT) ==
                    !!(best->transport & LMB_SEG_TRANSPORT_DIRECT) &&
                 candidate->advert.layer_end > best->advert.layer_end))
                best = candidate;
        }
        if (!best) return -1;
        memset(&chain[count], 0, sizeof chain[count]);
        chain[count].route = *best;
        chain[count].fd = LMB_INVALID_SOCKET;
        cursor = best->advert.layer_end;
        count++;
    }
    if (cursor != layers) return -1;
    *chain_count = count;
    return 0;
}

static int reply_ok(const LmbMsg *msg, uint32_t expected_op,
                    const LmbSegId *session, const LmbSegId *request,
                    uint64_t generation, LmbSegReply *reply) {
    if (msg->op != expected_op ||
        lmb_seg_reply_decode(msg->body, msg->body_len, reply) ||
        !lmb_seg_id_equal(&reply->session_id, session) ||
        !lmb_seg_id_equal(&reply->request_id, request) ||
        reply->route_generation != generation ||
        (reply->status != LMB_SEG_STATUS_OK &&
         reply->status != LMB_SEG_STATUS_DUPLICATE)) return -1;
    return 0;
}

static const char *segment_status_name(uint32_t status) {
    switch (status) {
    case LMB_SEG_STATUS_OK:            return "ok";
    case LMB_SEG_STATUS_DUPLICATE:     return "duplicate";
    case LMB_SEG_STATUS_BAD_REQUEST:   return "bad request — the executor's "
        "model identity, layer range, context, rows or numeric class does not "
        "match what the tracker advertised";
    case LMB_SEG_STATUS_NOT_FOUND:     return "session not found";
    case LMB_SEG_STATUS_STALE_OWNER:   return "stale owner — the route moved "
        "under this session";
    case LMB_SEG_STATUS_OUT_OF_ORDER:  return "out of order";
    case LMB_SEG_STATUS_CONFLICT:      return "conflict";
    case LMB_SEG_STATUS_EXPIRED:       return "expired";
    case LMB_SEG_STATUS_BUSY:          return "busy";
    case LMB_SEG_STATUS_UNSUPPORTED:   return "unsupported";
    case LMB_SEG_STATUS_QUOTA:         return "quota — the executor resource "
        "governor or admission limit refused the request";
    case LMB_SEG_STATUS_NEEDS_RESTORE: return "needs restore";
    case LMB_SEG_STATUS_INTERNAL:      return "internal executor failure — "
        "look at that peer's log";
    default:                           return "unknown status";
    }
}

static int remote_relay_request(RemoteSegment *remote, uint32_t op,
                                const void *body, uint32_t body_len,
                                const void *pay, uint32_t pay_len,
                                LmbMsg *response) {
    if (segment_direct_only || !segment_tracker ||
        !(remote->route.transport & LMB_SEG_TRANSPORT_RELAY)) return -1;
    LmbBuf envelope = {0};
    if (lmb_buf_str(&envelope, remote->route.advert.peer_name) ||
        lmb_buf_u32(&envelope, op) || lmb_buf_u32(&envelope, body_len) ||
        lmb_buf_bytes(&envelope, body, body_len)) {
        free(envelope.p); return -1;
    }
    LmbMsg outer = {0};
    int bad = lmb_request_pay(segment_tracker, LMB_RSEG,
                              envelope.p, (uint32_t)envelope.len,
                              pay, pay_len, &outer);
    free(envelope.p);
    if (bad || outer.op != LMB_RSEG_R) {
        lmb_msg_free(&outer); return -1;
    }
    LmbCur cursor = { outer.body, outer.body_len, 0 };
    uint32_t inner_op = 0, inner_body_len = 0;
    if (lmb_cur_u32(&cursor, &inner_op) ||
        lmb_cur_u32(&cursor, &inner_body_len) ||
        inner_body_len != cursor.len - cursor.off || inner_op != op + 1u ||
        !lmb_frame_shape_ok(inner_op, inner_body_len, outer.pay_len)) {
        lmb_msg_free(&outer); return -1;
    }
    response->op = inner_op;
    response->body_len = inner_body_len;
    response->pay_len = outer.pay_len;
    response->body = malloc(inner_body_len ? inner_body_len : 1u);
    response->pay = malloc(outer.pay_len ? outer.pay_len : 1u);
    if (!response->body || !response->pay) {
        lmb_msg_free(response); lmb_msg_free(&outer); return -1;
    }
    if (inner_body_len)
        memcpy(response->body, cursor.p + cursor.off, inner_body_len);
    if (outer.pay_len) memcpy(response->pay, outer.pay, outer.pay_len);
    lmb_msg_free(&outer);
    return 0;
}

static int remote_request(RemoteSegment *remote, uint32_t op,
                          const void *body, uint32_t body_len,
                          const void *pay, uint32_t pay_len,
                          LmbMsg *response) {
    uint64_t sent_bytes = 16u + (uint64_t)body_len + pay_len;
    remote->transport_error[0] = 0;
    if (!remote->direct_failed &&
        (remote->route.transport & LMB_SEG_TRANSPORT_DIRECT)) {
        if (remote->fd == LMB_INVALID_SOCKET) {
            remote->fd = lmb_connect(remote->route.advert.addr);
            if (remote->fd == LMB_INVALID_SOCKET)
                snprintf(remote->transport_error,
                         sizeof remote->transport_error,
                         "cannot reach %s at %s: %s",
                         remote->route.advert.peer_name,
                         remote->route.advert.addr, lmb_connect_why());
        }
        if (remote->fd != LMB_INVALID_SOCKET) {
            if (lmb_send(remote->fd, op, body, body_len, pay, pay_len))
                snprintf(remote->transport_error,
                         sizeof remote->transport_error,
                         "%s at %s closed the connection while sending op %u",
                         remote->route.advert.peer_name,
                         remote->route.advert.addr, op);
            else if (lmb_recv(remote->fd, response))
                snprintf(remote->transport_error,
                         sizeof remote->transport_error,
                         "%s at %s sent no reply to op %u",
                         remote->route.advert.peer_name,
                         remote->route.advert.addr, op);
            else {
                segment_wire_bytes += sent_bytes + 16u + response->body_len +
                                      response->pay_len;
                return 0;
            }
        }
        lmb_msg_free(response);
        if (remote->fd != LMB_INVALID_SOCKET) lmb_close(remote->fd);
        remote->fd = LMB_INVALID_SOCKET;
        remote->direct_failed = 1;
    }
    if (segment_direct_only) {
        size_t used = strlen(remote->transport_error);
        snprintf(remote->transport_error + used,
                 sizeof remote->transport_error - used,
                 "%sdirect-only policy forbids tracker relay for %s",
                 used ? "; " : "", remote->route.advert.peer_name);
        return -1;
    }
    if (!(remote->route.transport & LMB_SEG_TRANSPORT_RELAY)) return -1;
    if (!remote_relay_request(remote, op, body, body_len,
                              pay, pay_len, response)) {
        segment_wire_bytes += sent_bytes + 16u + response->body_len +
                              response->pay_len;
        return 0;
    }
    size_t used = strlen(remote->transport_error);
    snprintf(remote->transport_error + used,
             sizeof remote->transport_error - used,
             "%stracker relay for %s is unavailable",
             used ? "; " : "", remote->route.advert.peer_name);
    return -1;
}

/* One message for four causes — a filtered port, a dead executor, a rejected
 * OPEN and a malformed reply — costs an operator the whole diagnosis, because
 * the firewall fix and the compatibility fix look identical from here. Say
 * which one happened. */
static void remote_measure_link(RemoteSegment *remote) {
    memset(&remote->link, 0, sizeof remote->link);
    if (remote->fd == LMB_INVALID_SOCKET || remote->direct_failed) return;
    uint8_t nonce[16], *bytes = malloc(LMB_LINK_BYTES);
    if (!bytes) return;
    lmb_random(nonce, sizeof nonce);
    /* Non-compressible traffic without collecting or exposing user data. */
    for (uint32_t i = 0; i < LMB_LINK_BYTES; i++) bytes[i] = nonce[i % 16] ^ (uint8_t)i;
    double samples[4] = {0}; int bad = 0;
    lmb_set_io_timeout(remote->fd, 250);
    for (unsigned i = 0; i < 4; i++) {
        LmbMsg reply = {0}; uint32_t n = i == 3 ? LMB_LINK_BYTES : 0;
        double started = monotonic_seconds();
        bad = lmb_send(remote->fd, LMB_LINK_PROBE, nonce, sizeof nonce, bytes, n) ||
            lmb_recv(remote->fd, &reply) || reply.op != LMB_LINK_PROBE_R ||
            reply.body_len != sizeof nonce || reply.pay_len != n ||
            memcmp(reply.body, nonce, sizeof nonce) || (n && memcmp(reply.pay, bytes, n));
        samples[i] = monotonic_seconds() - started;
        lmb_msg_free(&reply);
        if (bad) break;
    }
    free(bytes);
    if (!bad) (void)lmb_link_observed(&remote->link, samples, samples[3], (double)time(NULL));
    /* Probe failure is not inference failure, but a partial reply cannot be
     * left on the RUN stream. Reconnect lazily without abandoning the session. */
    lmb_close(remote->fd); remote->fd = LMB_INVALID_SOCKET;
}

static int remote_open(RemoteSegment *remote, const LmbSegId *session_id,
                       const uint8_t model_root[32],
                       const uint8_t tokenizer_root[32], uint32_t context,
                       uint32_t max_rows, char *why, size_t why_size) {
    remote->open_stale = 0;
    const LmbSegAdvert *advert = &remote->route.advert;
    LmbSegOpen *open = &remote->open;
    memset(open, 0, sizeof *open);
    open->session_id = *session_id;
    lmb_random(open->request_id.bytes, sizeof open->request_id.bytes);
    open->owner = remote->route.owner;
    memcpy(open->model_root, model_root, sizeof open->model_root);
    memcpy(open->tokenizer_root, tokenizer_root, sizeof open->tokenizer_root);
    open->layer_begin = advert->layer_begin;
    open->layer_end = advert->layer_end;
    open->context_tokens = context;
    open->max_rows = max_rows;
    open->state_dtype = advert->state_dtype;
    open->state_width = advert->state_width;
    open->ttl_ms = LMB_SEG_MAX_TTL_MS;
    open->capabilities = advert->capabilities;
    snprintf(open->engine_id, sizeof open->engine_id, "%s", advert->engine_id);
    snprintf(open->state_schema, sizeof open->state_schema, "%s",
             advert->state_schema);
    snprintf(open->numeric_class, sizeof open->numeric_class, "%s",
             advert->numeric_class);
    uint8_t *body = NULL;
    uint32_t body_len = 0;
    if (lmb_seg_open_encode(open, &body, &body_len)) {
        snprintf(why, why_size, "cannot encode the OPEN request");
        return -1;
    }
    LmbMsg msg = {0};
    LmbSegReply reply;
    if (remote_request(remote, LMB_SEG_OPEN, body, body_len,
                       NULL, 0, &msg)) {
        snprintf(why, why_size, "%s", remote->transport_error[0]
                 ? remote->transport_error : "no usable Segment transport");
        free(body);
        lmb_msg_free(&msg);
        return -1;
    }
    free(body);
    if (msg.op == LMB_ERR) {
        snprintf(why, why_size, "%s refused OPEN: %.*s",
                 advert->peer_name, (int)msg.body_len,
                 msg.body ? (const char *)msg.body : "");
    } else if (msg.op != LMB_SEG_OPEN_R ||
               lmb_seg_reply_decode(msg.body, msg.body_len, &reply)) {
        snprintf(why, why_size, "%s answered OPEN with an unreadable "
                 "message (op %u)", advert->peer_name, msg.op);
    } else if (reply.status != LMB_SEG_STATUS_OK &&
               reply.status != LMB_SEG_STATUS_DUPLICATE) {
        remote->open_stale = reply.status == LMB_SEG_STATUS_STALE_OWNER && !msg.pay_len &&
            lmb_seg_id_equal(&reply.session_id, session_id) &&
            lmb_seg_id_equal(&reply.request_id, &open->request_id);
        snprintf(why, why_size, "%s rejected OPEN [%u:%u]: %s",
                 advert->peer_name, advert->layer_begin, advert->layer_end,
                 segment_status_name(reply.status));
    } else if (reply_ok(&msg, LMB_SEG_OPEN_R, session_id, &open->request_id,
                        open->owner.route_generation, &reply) || msg.pay_len) {
        /* Accepted, but not for this session/request/route: the placement
         * moved while we were opening, or the peer is answering someone
         * else's traffic. Either way this chain is not usable as it stands. */
        snprintf(why, why_size, "%s at %s accepted OPEN for a different "
                 "session or route generation", advert->peer_name,
                 advert->addr);
    } else {
        lmb_msg_free(&msg);
        remote->sequence = reply.next_sequence;
        remote->position = reply.next_position;
        remote->opened = 1;
        /* An executor that predates drafts leaves the flag clear and is
         * never sent LMB_SEG_DRAFT; the whole chain then runs without. */
        remote->draft_rows = reply.flags & LMB_SEG_REPLY_DRAFT_ROWS
            ? (reply.flags & LMB_SEG_REPLY_DRAFT_ROWS_MASK) >> LMB_SEG_REPLY_DRAFT_ROWS_SHIFT : 0;
        if (remote->draft_rows < 2) remote->draft_rows = 0;
        remote_measure_link(remote);
        return 0;
    }
    lmb_msg_free(&msg);
    if (remote->fd != LMB_INVALID_SOCKET) lmb_close(remote->fd);
    remote->fd = LMB_INVALID_SOCKET;
    return -1;
}

/* Discovery can lag an unrelated registration between READY and the first
 * OPEN. Refresh only the generation of the SAME lease/endpoint/contract.
 * No new donor, ownership epoch, RUN or prompt is retried by this path. */
static int open_route_refreshable(const LmbSegRouteEntry *old, const LmbSegRouteEntry *next) {
    const LmbSegAdvert *a=&old->advert, *b=&next->advert;
    return lmb_seg_id_equal(&old->owner.lease_id,&next->owner.lease_id) &&
        old->owner.fencing_epoch==next->owner.fencing_epoch &&
        old->owner.route_generation<=next->owner.route_generation &&
        old->transport==next->transport && !strcmp(a->peer_name,b->peer_name) &&
        !strcmp(a->addr,b->addr) && !strcmp(a->model,b->model) &&
        !memcmp(a->model_root,b->model_root,32) && !memcmp(a->tokenizer_root,b->tokenizer_root,32) &&
        a->layer_begin==b->layer_begin && a->layer_end==b->layer_end &&
        a->max_context==b->max_context && a->max_rows==b->max_rows &&
        a->state_dtype==b->state_dtype && a->state_width==b->state_width &&
        a->max_sessions==b->max_sessions && a->flags==b->flags && a->capabilities==b->capabilities &&
        !strcmp(a->engine_id,b->engine_id) && !strcmp(a->state_schema,b->state_schema) &&
        !strcmp(a->numeric_class,b->numeric_class);
}
typedef int (*OpenRefreshFn)(void *, LmbSegRouteSnapshot *);
static int open_refresh_discovery(void *opaque, LmbSegRouteSnapshot *snapshot) {
    return lmb_seg_discovery_refresh_now(opaque,snapshot);
}
static int remote_open_current(RemoteSegment *remote, const LmbSegId *session_id,
    const uint8_t model_root[32], const uint8_t tokenizer_root[32], uint32_t context,
    uint32_t max_rows, OpenRefreshFn refresh, void *opaque, char *why, size_t why_size) {
    for (unsigned attempt=0;;attempt++) {
        if (!remote_open(remote,session_id,model_root,tokenizer_root,context,max_rows,why,why_size)) return 0;
        if (!remote->open_stale || !refresh || !opaque || attempt==2) return -1;
        LmbSegRouteSnapshot *snapshot=calloc(1,sizeof *snapshot);
        if (!snapshot) return -1;
        int found=0;
        if (refresh(opaque,snapshot)>0 && snapshot->complete && snapshot->count<=LMB_SEG_ROUTE_MAX) {
            for (uint32_t i=0;i<snapshot->count;i++) if (open_route_refreshable(&remote->route,&snapshot->entries[i])) {
                remote->route=snapshot->entries[i]; found=1; break;
            }
        }
        free(snapshot);
        if (!found) return -1;
        fprintf(stderr,"[segment-session] OPEN generation refreshed for the same approved lease (attempt %u/2)\n",attempt+1);
    }
}

/* RUN continues at the remote's position. DRAFT names the position its rows
 * start from: the executor first discards the provisional rows at and above
 * it, then runs these rows as the next provisional block (none: discard only). */
static int remote_run_op(RemoteSegment *remote, const int32_t *tokens,
                         uint32_t rows, const void *input, size_t bytes,
                         void *output, int draft, uint64_t position) {
    const uint32_t request_op = draft ? LMB_SEG_DRAFT : LMB_SEG_RUN;
    const uint32_t reply_op = draft ? LMB_SEG_DRAFT_R : LMB_SEG_RUN_R;
    const char *name = draft ? "DRAFT" : "RUN";
    LmbSegRun run;
    memset(&run, 0, sizeof run);
    run.session_id = remote->open.session_id;
    lmb_random(run.request_id.bytes, sizeof run.request_id.bytes);
    run.owner = remote->open.owner;
    run.sequence = remote->sequence;
    run.position = draft ? position : remote->position;
    run.rows = rows;
    run.token_count = rows;
    run.token_ids = rows ? tokens : NULL;
    uint8_t *body = NULL;
    uint32_t body_len = 0;
    if ((draft ? lmb_seg_draft_encode(&run, &body, &body_len)
               : lmb_seg_run_encode(&run, &body, &body_len)) ||
        bytes > UINT32_MAX) {
        free(body);
        return -1;
    }
    LmbMsg msg = {0};
    LmbSegReply reply;
    memset(&reply, 0, sizeof reply);
    remote->operation_error[0] = 0;
    remote->failure_transport = 0;
    int bad = remote_request(remote, request_op, body, body_len,
                             input, (uint32_t)bytes, &msg);
    if (bad) {
        remote->failure_transport = 1;
        snprintf(remote->operation_error, sizeof remote->operation_error,
                 "%s", remote->transport_error[0] ? remote->transport_error :
                 "no usable Segment transport");
    } else if (msg.op == LMB_ERR) {
        snprintf(remote->operation_error, sizeof remote->operation_error,
                 "%s refused %s: %.*s", remote->route.advert.peer_name, name,
                 (int)msg.body_len, msg.body ? (const char *)msg.body : "");
        bad = 1;
    } else if (msg.op != reply_op ||
               lmb_seg_reply_decode(msg.body, msg.body_len, &reply)) {
        snprintf(remote->operation_error, sizeof remote->operation_error,
                 "%s answered %s with an unreadable message (op %u)",
                 remote->route.advert.peer_name, name, msg.op);
        bad = 1;
    } else if (!lmb_seg_id_equal(&reply.session_id, &run.session_id) ||
               !lmb_seg_id_equal(&reply.request_id, &run.request_id) ||
               reply.route_generation != run.owner.route_generation) {
        snprintf(remote->operation_error, sizeof remote->operation_error,
                 "%s answered %s for a different session or route generation",
                 remote->route.advert.peer_name, name);
        bad = 1;
    } else if (reply.status != LMB_SEG_STATUS_OK &&
               reply.status != LMB_SEG_STATUS_DUPLICATE) {
        snprintf(remote->operation_error, sizeof remote->operation_error,
                 "%s rejected %s [%u:%u]: %s",
                 remote->route.advert.peer_name, name,
                 remote->route.advert.layer_begin,
                 remote->route.advert.layer_end,
                 segment_status_name(reply.status));
        bad = 1;
    } else if (msg.pay_len != bytes) {
        snprintf(remote->operation_error, sizeof remote->operation_error,
                 "%s returned %u activation bytes, expected %zu",
                 remote->route.advert.peer_name, msg.pay_len, bytes);
        bad = 1;
    }
    if (!bad) {
        if (bytes) memcpy(output, msg.pay, bytes);
        if (reply.next_sequence != run.sequence + 1 ||
            reply.next_position != run.position + rows) {
            snprintf(remote->operation_error, sizeof remote->operation_error,
                     "%s advanced %s to an invalid sequence/position",
                     remote->route.advert.peer_name, name);
            bad = 1;
        }
        else {
            remote->sequence = reply.next_sequence;
            remote->position = reply.next_position;
        }
    }
    lmb_msg_free(&msg);
    if (!bad && retry_first_run && !draft) {
        retry_first_run = 0;
        memset(&msg, 0, sizeof msg);
        bad = remote_request(remote, LMB_SEG_RUN, body, body_len,
                             input, (uint32_t)bytes, &msg);
        if (bad) remote->failure_transport = 1;
        LmbSegReply duplicate;
        if (!bad) bad =
            reply_ok(&msg, LMB_SEG_RUN_R, &run.session_id, &run.request_id,
                     run.owner.route_generation, &duplicate) ||
            duplicate.status != LMB_SEG_STATUS_DUPLICATE ||
            duplicate.next_sequence != remote->sequence ||
            duplicate.next_position != remote->position ||
            msg.pay_len != bytes || memcmp(msg.pay, output, bytes);
        if (bad && !remote->operation_error[0])
            snprintf(remote->operation_error, sizeof remote->operation_error,
                     "%s failed the idempotent RUN retry",
                     remote->route.advert.peer_name);
        lmb_msg_free(&msg);
    }
    free(body);
    return bad ? -1 : 0;
}

static int remote_run(RemoteSegment *remote, const int32_t *tokens,
                      uint32_t rows, const void *input, size_t bytes,
                      void *output) {
    return remote_run_op(remote, tokens, rows, input, bytes, output, 0, 0);
}

typedef struct {
    uint8_t *data;
    size_t bytes;
    uint64_t sequence;
    uint64_t position;
} RemoteCheckpoint;

static int remote_snapshot(RemoteSegment *remote, RemoteCheckpoint *checkpoint) {
    memset(checkpoint, 0, sizeof *checkpoint);
    LmbSegTransfer transfer;
    memset(&transfer, 0, sizeof transfer);
    transfer.session_id = remote->open.session_id;
    lmb_random(transfer.request_id.bytes, sizeof transfer.request_id.bytes);
    transfer.owner = remote->open.owner;
    transfer.sequence = remote->sequence;
    transfer.position = remote->position;
    transfer.flags = LMB_SEG_XFER_BEGIN | LMB_SEG_XFER_END;
    uint64_t offset = 0, snapshot_size = 0;
    uint8_t *data = NULL;
    for (;;) {
        uint8_t *body = NULL;
        uint32_t body_len = 0;
        if (lmb_seg_transfer_encode(&transfer, &body, &body_len)) {
            free(data); return -1;
        }
        LmbMsg message = {0};
        int bad = remote_request(remote, LMB_SEG_SNAPSHOT, body, body_len,
                                 NULL, 0, &message);
        free(body);
        LmbSegTransferReply reply;
        if (!bad)
            bad = message.op != LMB_SEG_SNAPSHOT_R ||
                  lmb_seg_transfer_reply_decode(message.body,
                                                message.body_len, &reply) ||
                  !lmb_seg_id_equal(&reply.reply.session_id,
                                    &transfer.session_id) ||
                  !lmb_seg_id_equal(&reply.reply.request_id,
                                    &transfer.request_id) ||
                  reply.reply.status != LMB_SEG_STATUS_OK ||
                  reply.reply.route_generation !=
                      transfer.owner.route_generation ||
                  reply.offset != offset || reply.chunk_len != message.pay_len;
        if (!bad && !data) {
            size_t limit = (size_t)lmb_env_int(
                "LUMABRI_SEGMENT_MAX_SNAPSHOT_MB", 2048, 1, 32768) << 20;
            if (!reply.snapshot_size || reply.snapshot_size > limit)
                bad = 1;
            else {
                snapshot_size = reply.snapshot_size;
                data = malloc((size_t)snapshot_size);
                if (!data) bad = 1;
            }
        }
        if (!bad && (reply.snapshot_size != snapshot_size ||
                     reply.offset > snapshot_size ||
                     reply.chunk_len > snapshot_size - reply.offset)) bad = 1;
        /* A non-final empty chunk would never advance offset and could keep a
         * broken or malicious executor in this loop forever. */
        if (!bad && !reply.chunk_len &&
            !(reply.transfer_flags & LMB_SEG_XFER_END)) bad = 1;
        if (!bad && reply.chunk_len)
            memcpy(data + reply.offset, message.pay, reply.chunk_len);
        if (!bad) offset += reply.chunk_len;
        int complete = !bad && (reply.transfer_flags & LMB_SEG_XFER_END);
        lmb_msg_free(&message);
        if (bad || (complete && offset != snapshot_size)) {
            free(data); return -1;
        }
        if (complete) break;
        transfer.snapshot_size = snapshot_size;
        transfer.offset = offset;
        uint64_t remaining = snapshot_size - offset;
        transfer.chunk_len = (uint32_t)(remaining < REMOTE_SNAPSHOT_CHUNK
                                      ? remaining : REMOTE_SNAPSHOT_CHUNK);
        transfer.flags = transfer.chunk_len == remaining ? LMB_SEG_XFER_END : 0;
    }
    checkpoint->data = data;
    checkpoint->bytes = (size_t)snapshot_size;
    checkpoint->sequence = remote->sequence;
    checkpoint->position = remote->position;
    return 0;
}

static int remote_restore(RemoteSegment *remote, const RemoteCheckpoint *source) {
    if (!source || !source->data || !source->bytes) return -1;
    LmbSegTransfer transfer;
    memset(&transfer, 0, sizeof transfer);
    transfer.session_id = remote->open.session_id;
    lmb_random(transfer.request_id.bytes, sizeof transfer.request_id.bytes);
    transfer.owner = remote->open.owner;
    transfer.sequence = source->sequence;
    transfer.position = source->position;
    transfer.snapshot_size = source->bytes;
    for (size_t offset = 0; offset < source->bytes; ) {
        size_t remaining = source->bytes - offset;
        size_t chunk = remaining < REMOTE_SNAPSHOT_CHUNK
                     ? remaining : REMOTE_SNAPSHOT_CHUNK;
        transfer.offset = offset;
        transfer.chunk_len = (uint32_t)chunk;
        transfer.flags = (!offset ? LMB_SEG_XFER_BEGIN : 0) |
                         (chunk == remaining ? LMB_SEG_XFER_END : 0);
        uint8_t *body = NULL;
        uint32_t body_len = 0;
        if (lmb_seg_transfer_encode(&transfer, &body, &body_len)) return -1;
        LmbMsg message = {0};
        int bad = remote_request(remote, LMB_SEG_RESTORE, body, body_len,
                                 source->data + offset, (uint32_t)chunk,
                                 &message);
        free(body);
        LmbSegReply reply;
        if (!bad)
            bad = reply_ok(&message, LMB_SEG_RESTORE_R,
                           &transfer.session_id, &transfer.request_id,
                           transfer.owner.route_generation, &reply) ||
                  message.pay_len;
        lmb_msg_free(&message);
        if (bad) return -1;
        offset += chunk;
        if (offset == source->bytes) {
            if (reply.next_sequence != source->sequence ||
                reply.next_position != source->position) return -1;
            remote->sequence = reply.next_sequence;
            remote->position = reply.next_position;
        }
    }
    return 0;
}

static int remote_close(RemoteSegment *remote) {
    if (!remote->opened) return 0;
    LmbSegControl control;
    memset(&control, 0, sizeof control);
    control.session_id = remote->open.session_id;
    lmb_random(control.request_id.bytes, sizeof control.request_id.bytes);
    control.owner = remote->open.owner;
    control.sequence = remote->sequence;
    uint8_t *body = NULL;
    uint32_t body_len = 0;
    int closed = 0;
    /* A retained conversation can outlive its idle TCP connection. CLOSE
     * used to send once on that dead descriptor, ignore BUSY/transport
     * failure, then forget the session. Repeated resets filled the remote
     * quota for its entire TTL. Retire the exact fenced session on a fresh
     * connection, with bounded idempotent retry and checked acknowledgement. */
    uint64_t prior_deadline = lmb_read_deadline_ms;
    uint64_t deadline = lmb_io_monotonic_ms() + 1500;
    if (prior_deadline && prior_deadline < deadline) deadline = prior_deadline;
    if (!lmb_seg_control_encode(&control, &body, &body_len)) {
        for (unsigned attempt = 0; attempt < 4 && lmb_io_monotonic_ms() < deadline; attempt++) {
            lmb_read_deadline_ms = deadline;
            if (remote->fd != LMB_INVALID_SOCKET) lmb_close(remote->fd);
            remote->fd = LMB_INVALID_SOCKET;
            if (remote->route.transport & LMB_SEG_TRANSPORT_DIRECT) {
                remote->fd = lmb_connect_ms_io(remote->route.advert.addr, 250, 250);
                remote->direct_failed = remote->fd == LMB_INVALID_SOCKET;
            }
            lmb_read_deadline_ms = deadline;
            LmbMsg message = {0}; LmbSegReply reply;
            int bad = remote_request(remote, LMB_SEG_CLOSE, body, body_len, NULL, 0, &message);
            int matched = !bad && message.op == LMB_SEG_CLOSE_R && !message.pay_len &&
                !lmb_seg_reply_decode(message.body, message.body_len, &reply) &&
                lmb_seg_id_equal(&reply.session_id, &control.session_id) &&
                lmb_seg_id_equal(&reply.request_id, &control.request_id) &&
                reply.route_generation == control.owner.route_generation;
            closed = matched && (reply.status == LMB_SEG_STATUS_OK || reply.status == LMB_SEG_STATUS_NOT_FOUND);
            int retry = bad || (matched && reply.status == LMB_SEG_STATUS_BUSY);
            lmb_msg_free(&message);
            if (closed || !retry) break;
            sleep_ms(20);
        }
    }
    lmb_read_deadline_ms = prior_deadline;
    free(body);
    if (remote->fd != LMB_INVALID_SOCKET) lmb_close(remote->fd);
    remote->fd = LMB_INVALID_SOCKET;
    if (closed) remote->opened = 0;
    else fprintf(stderr, "[segment-session] CLOSE not confirmed for %s [%u:%u]; session is not forgotten\n",
                 remote->route.advert.peer_name, remote->route.advert.layer_begin, remote->route.advert.layer_end);
    return closed ? 0 : -1;
}

static int remote_dispose(RemoteSegment *remote) {
    int rc = remote_close(remote);
    free(remote->snapshot);
    remote->snapshot = NULL;
    remote->snapshot_bytes = 0;
    free(remote->feedback);remote->feedback=NULL;remote->feedback_bytes=0;
    return rc;
}

static int conversation_reset(SegmentConversation *conversation) {
    if (!conversation) return 0;
    int failed = 0;
    uint64_t prior_deadline = lmb_read_deadline_ms, deadline = lmb_io_monotonic_ms() + 8000;
    lmb_read_deadline_ms = prior_deadline && prior_deadline < deadline ? prior_deadline : deadline;
    for (size_t i = 0; i < conversation->chain_count; i++)
        if (remote_dispose(&conversation->chain[i])) failed = 1;
    lmb_read_deadline_ms = prior_deadline;
    free(conversation->committed_tokens);
    /* The draft head starts again when its first row is committed at
     * position 0, so its rows are reused, not reallocated. */
    void *draft_head = conversation->draft_head;
    if (!failed) { memset(conversation, 0, sizeof *conversation); conversation->draft_head = draft_head; }
    else {
        /* Preserve failed CLOSE identities for a later reset. Never open
         * replacement sessions while pretending these reservations vanished. */
        conversation->active = 0; conversation->committed_tokens = NULL;
        conversation->committed_count = conversation->checkpoint_count = 0;
    }
    return failed ? -1 : 0;
}

static int conversation_route_equal(const SegmentConversation *conversation,
                                    const RemoteSegment *desired,
                                    size_t desired_count,
                                    uint64_t generation) {
    if (!conversation || !conversation->active ||
        conversation->route_generation != generation ||
        conversation->chain_count != desired_count) return 0;
    for (size_t i = 0; i < desired_count; i++) {
        const LmbSegAdvert *a = &conversation->chain[i].route.advert;
        const LmbSegAdvert *b = &desired[i].route.advert;
        if (a->layer_begin != b->layer_begin || a->layer_end != b->layer_end ||
            strcmp(a->peer_name, b->peer_name) || strcmp(a->addr, b->addr))
            return 0;
    }
    return 1;
}

static int chain_run_observed(RemoteSegment *chain, size_t count,
                     const int32_t *tokens, uint32_t rows,
                     uint8_t **first, uint8_t **second, size_t bytes,
                     GenerationResult *observation, int decode) {
    uint8_t *input = *first, *output = *second;
    size_t feedback_offset=0,feedback_bytes=0;
    int feedback=count && !strcmp(chain[0].route.advert.state_schema,LMB_V41_SCHEMA);
    if(feedback) {
        if(rows!=1 || lmb_v41_feedback_slice(input,bytes,&feedback_offset,&feedback_bytes))return -1;
        if(!chain[0].feedback) {
            if(chain[0].position)return -1; /* no stale/new-route mixing */
            chain[0].feedback=malloc(feedback_bytes);if(!chain[0].feedback)return -1;
            chain[0].feedback_bytes=feedback_bytes;
        }
        if(chain[0].feedback_bytes!=feedback_bytes)return -1;
        if(chain[0].position)memcpy(input+feedback_offset,chain[0].feedback,feedback_bytes);
    }
    for (size_t i = 0; i < count; i++) {
        double started = observation ? monotonic_seconds() : 0;
        if (remote_run(&chain[i], tokens, rows, input, bytes, output)) {
            if (observation) observation->stages_valid = 0;
            return -(int)i - 1;
        }
        if (observation && observation->stages_valid &&
            (i >= observation->stage_count ||
             lmb_stage_metrics_add(&observation->stages[i].timing, decode, rows,
                                   monotonic_seconds() - started)))
            observation->stages_valid = 0;
        uint8_t *swap = input; input = output; output = swap;
    }
    *first = input;
    *second = output;
    if(feedback) {
        size_t offset,length;
        if(lmb_v41_feedback_slice(input,bytes,&offset,&length)||offset!=feedback_offset||length!=feedback_bytes)return -1;
        /* Publish only after every segment committed the same token. Recovery
         * creates a fresh chain and rebuilds feedback while replaying history. */
        memcpy(chain[0].feedback,input+offset,length);
    }
    return 0;
}

/* Every hop must have offered provisional rows at OPEN. One hop that did not
 * (an older release, a family without a rewind, LUMABRI_DRAFT_ROWS=0) turns
 * drafts off for the whole chain; nothing is ever sent that it would refuse.
 * The V4.1 chain carries per-token feedback from its tail to its head, so a
 * block of rows cannot cross it in one traversal. */
static uint32_t chain_draft_rows(const RemoteSegment *chain, size_t count) {
    if (!count || !strcmp(chain[0].route.advert.state_schema, LMB_V41_SCHEMA))
        return 0;
    uint32_t rows = UINT32_MAX;
    for (size_t i = 0; i < count; i++) {
        if (!chain[i].opened || !chain[i].draft_rows) return 0;
        /* Each segment reserved memory for this many rows of one block. */
        if (chain[i].draft_rows < rows) rows = chain[i].draft_rows;
    }
    return rows;
}

/* One round: `rows` provisional rows starting at `position` through every
 * segment. rows == 0 only discards what each segment holds above `position`. */
static int chain_draft(RemoteSegment *chain, size_t count,
                       const int32_t *tokens, uint32_t rows, uint64_t position,
                       uint8_t **first, uint8_t **second, size_t bytes,
                       GenerationResult *observation) {
    uint8_t *input = *first, *output = *second;
    for (size_t i = 0; i < count; i++) {
        double started = observation ? monotonic_seconds() : 0;
        if (remote_run_op(&chain[i], tokens, rows, input, bytes, output, 1,
                          position)) {
            if (observation) observation->stages_valid = 0;
            return -(int)i - 1;
        }
        /* A round that carried only the certain row is an ordinary one-row
         * decode step and is timed as one. Blocks are not: their time covers
         * several rows and would distort the per-step calibration. */
        if (observation && rows == 1 && observation->stages_valid &&
            (i >= observation->stage_count ||
             lmb_stage_metrics_add(&observation->stages[i].timing, 1, 1,
                                   monotonic_seconds() - started)))
            observation->stages_valid = 0;
        uint8_t *swap = input; input = output; output = swap;
    }
    *first = input;
    *second = output;
    return 0;
}

/* Recovery replay is intentionally not mixed into steady-route observations.
 * The failed original call already invalidated the entire turn profile. */
static int chain_run(RemoteSegment *chain, size_t count,
                     const int32_t *tokens, uint32_t rows,
                     uint8_t **first, uint8_t **second, size_t bytes) {
    return chain_run_observed(chain, count, tokens, rows, first, second, bytes, NULL, 0);
}

static int conversation_checkpoint(SegmentConversation *conversation,
                                   size_t token_count) {
    if (!conversation || !conversation->active) return -1;
    for(size_t i=0;i<conversation->chain_count;i++)
        if(!(conversation->chain[i].route.advert.capabilities&LMB_SEG_CAP_SNAPSHOT))return -1;
    RemoteCheckpoint checkpoints[LMB_SEG_ROUTE_MAX];
    memset(checkpoints, 0, sizeof checkpoints);
    size_t completed = 0;
    for (; completed < conversation->chain_count; completed++)
        if (remote_snapshot(&conversation->chain[completed],
                            &checkpoints[completed])) break;
    if (completed != conversation->chain_count) {
        for (size_t i = 0; i < completed; i++) free(checkpoints[i].data);
        return -1;
    }
    for (size_t i = 0; i < conversation->chain_count; i++) {
        RemoteSegment *remote = &conversation->chain[i];
        free(remote->snapshot);
        remote->snapshot = checkpoints[i].data;
        remote->snapshot_bytes = checkpoints[i].bytes;
        remote->snapshot_sequence = checkpoints[i].sequence;
        remote->snapshot_position = checkpoints[i].position;
    }
    conversation->checkpoint_count = token_count;
    return 0;
}

static int route_same_range(const LmbSegRouteEntry *a,
                            const LmbSegRouteEntry *b,
                            uint32_t context, uint32_t max_rows) {
    return lmb_backend_matches(segment_backend_mask, a->advert.capabilities) &&
           a->advert.layer_begin == b->advert.layer_begin &&
           a->advert.layer_end == b->advert.layer_end &&
           a->advert.max_context >= context &&
           a->advert.max_rows >= max_rows &&
           a->advert.state_dtype == b->advert.state_dtype &&
           a->advert.state_width == b->advert.state_width &&
           !strcmp(a->advert.engine_id, b->advert.engine_id) &&
           !strcmp(a->advert.state_schema, b->advert.state_schema) &&
           !strcmp(a->advert.numeric_class, b->advert.numeric_class) &&
           (a->transport & (LMB_SEG_TRANSPORT_DIRECT |
                            LMB_SEG_TRANSPORT_RELAY));
}

/* Serializing opaque KV/recurrent state is useful only when the immutable
 * route snapshot contains somewhere to restore it. Avoid copying and sending
 * a potentially large checkpoint on an origin-only swarm where failover is
 * impossible anyway. When any selected range has a replica, all ranges are
 * snapshotted so a replacement chain can be restored at one common token. */
static int conversation_has_replica(
    const SegmentConversation *conversation,
    const LmbSegRouteSnapshot *snapshot,
    uint32_t context, uint32_t max_rows) {
    if (!conversation || !snapshot) return 0;
    for (size_t i = 0; i < conversation->chain_count; i++)
        for (uint32_t j = 0; j < snapshot->count; j++) {
            const LmbSegRouteEntry *current = &conversation->chain[i].route;
            const LmbSegRouteEntry *candidate = &snapshot->entries[j];
            if (strcmp(candidate->advert.peer_name,
                       current->advert.peer_name) &&
                route_same_range(candidate, current, context, max_rows))
                return 1;
        }
    return 0;
}

static int recovery_route_better(const LmbSegRouteEntry *candidate,
                                 const LmbSegRouteEntry *best,
                                 const LmbSegRouteEntry *current,
                                 int prefer_same) {
    if (!best) return 1;
    int candidate_same = !strcmp(candidate->advert.peer_name,
                                 current->advert.peer_name);
    int best_same = !strcmp(best->advert.peer_name,
                            current->advert.peer_name);
    if (candidate_same != best_same)
        return prefer_same ? candidate_same : !candidate_same;
    /* Residency stays ahead of completion cost because a peer without enough
     * measured RUNs still has only a network prediction. An unreachable
     * resident ranks as degraded so a live fallback can replace it. */
    int candidate_fallback =
        !!(candidate->advert.flags & LMB_SEG_ADVERT_FALLBACK) ||
        candidate->predicted_us >= UINT64_MAX / 4u;
    int best_fallback = !!(best->advert.flags & LMB_SEG_ADVERT_FALLBACK) ||
        best->predicted_us >= UINT64_MAX / 4u;
    if (candidate_fallback != best_fallback)
        return candidate_fallback < best_fallback;
    uint64_t candidate_cost = lmb_seg_completion_us(candidate);
    uint64_t best_cost = lmb_seg_completion_us(best);
    if (candidate_cost != best_cost)
        return candidate_cost < best_cost;
    int candidate_direct = !!(candidate->transport & LMB_SEG_TRANSPORT_DIRECT);
    int best_direct = !!(best->transport & LMB_SEG_TRANSPORT_DIRECT);
    return candidate_direct > best_direct;
}

static int conversation_recover_attempt(
    SegmentConversation *conversation, size_t failed_index,
    const LmbSegRouteEntry *candidate,
    const LmbSegRouteSnapshot *snapshot,
    ColiEdgeEngine *edge, const ColiEdgeCapabilities *cap,
    const uint8_t model_root[32], const uint8_t tokenizer_root[32],
    uint32_t context, uint32_t max_rows,
    const int32_t *prompt_tokens, size_t prompt_replayed,
    const int32_t *generated, size_t generated_replayed,
    uint8_t *buffer_a, uint8_t *buffer_b,
    char *error, size_t error_size) {
    RemoteSegment replacement[LMB_SEG_ROUTE_MAX];
    memset(replacement, 0, sizeof replacement);
    for (size_t i = 0; i < conversation->chain_count; i++) {
        const LmbSegRouteEntry *route = candidate;
        if (i != failed_index) {
            route = NULL;
            const LmbSegRouteEntry *current = &conversation->chain[i].route;
            for (uint32_t j = 0; j < snapshot->count; j++) {
                const LmbSegRouteEntry *available = &snapshot->entries[j];
                if (route_same_range(available, current, context, max_rows) &&
                    recovery_route_better(available, route, current, 1))
                    route = available;
            }
        }
        if (!route) {
            snprintf(error, error_size,
                     "no current Segment recovery route for layers %u:%u",
                     conversation->chain[i].route.advert.layer_begin,
                     conversation->chain[i].route.advert.layer_end);
            return -1;
        }
        replacement[i].route = *route;
        replacement[i].fd = LMB_INVALID_SOCKET;
    }

    LmbSegId session_id;
    lmb_random(session_id.bytes, sizeof session_id.bytes);
    size_t opened = 0;
    for (; opened < conversation->chain_count; opened++) {
        if (remote_open(&replacement[opened], &session_id,
                        model_root, tokenizer_root, context, max_rows,
                        error, error_size)) break;
        if (conversation->checkpoint_count) {
            RemoteSegment *old = &conversation->chain[opened];
            RemoteCheckpoint checkpoint = {
                old->snapshot, old->snapshot_bytes,
                old->snapshot_sequence, old->snapshot_position,
            };
            if (!checkpoint.data ||
                checkpoint.position != conversation->checkpoint_count ||
                remote_restore(&replacement[opened], &checkpoint)) {
                snprintf(error, error_size,
                         "%.120s could not restore the checkpoint",
                         replacement[opened].route.advert.peer_name);
                break;
            }
        }
    }
    if (opened != conversation->chain_count) {
        for (size_t i = 0; i <= opened && i < conversation->chain_count; i++)
            remote_dispose(&replacement[i]);
        if (!error[0])
            snprintf(error, error_size,
                     "Segment recovery OPEN/restore was rejected");
        return -1;
    }

    size_t total = prompt_replayed + generated_replayed;
    int32_t *history = total ? malloc(total * sizeof *history) : NULL;
    if (total && !history) {
        snprintf(error, error_size, "out of memory replaying Segment history");
        goto recovery_failed;
    }
    if (prompt_replayed)
        memcpy(history, prompt_tokens, prompt_replayed * sizeof *history);
    if (generated_replayed)
        memcpy(history + prompt_replayed, generated,
               generated_replayed * sizeof *history);
    if (conversation->checkpoint_count > total) {
        free(history);
        snprintf(error, error_size, "Segment checkpoint is ahead of token history");
        goto recovery_failed;
    }
    for (size_t offset = conversation->checkpoint_count;
         offset < total; offset += max_rows) {
        uint32_t rows = (uint32_t)(total - offset);
        if (rows > max_rows) rows = max_rows;
        size_t bytes = lmb_state_bytes(rows, cap->state_width, cap->state_dtype);
        ColiEdgeEmbedRequest embed = {
            .struct_size = sizeof embed, .rows = rows,
            .token_ids = history + offset, .token_count = rows,
            .output = buffer_a, .output_bytes = bytes,
        };
        if (coli_edge_embed(edge, &embed, error, error_size) ||
            lmb_vision_overlay(offset,rows,buffer_a,cap->state_width)) {
            free(history); goto recovery_failed;
        }
        uint8_t *first = buffer_a, *second = buffer_b;
        int failed = chain_run(replacement, conversation->chain_count,
                               history + offset, rows,
                               &first, &second, bytes);
        if (failed) {
            size_t index = (size_t)(-failed - 1);
            snprintf(error, error_size, "%.240s",
                     replacement[index].operation_error[0]
                         ? replacement[index].operation_error
                         : "Segment recovery replay RUN failed");
            free(history); goto recovery_failed;
        }
    }
    free(history);
    for (size_t i = 0; i < conversation->chain_count; i++) {
        RemoteSegment *old = &conversation->chain[i];
        replacement[i].snapshot = old->snapshot;
        replacement[i].snapshot_bytes = old->snapshot_bytes;
        replacement[i].snapshot_sequence = old->snapshot_sequence;
        replacement[i].snapshot_position = old->snapshot_position;
        old->snapshot = NULL; old->snapshot_bytes = 0;
        /* RUN already exhausted direct and relay. Do not spend another relay
         * timeout sending CLOSE to the dead transport after recovery succeeded;
         * the abandoned session is fenced and expires by TTL. */
        if (i == failed_index && old->failure_transport) {
            if (old->fd != LMB_INVALID_SOCKET) lmb_close(old->fd);
            old->fd = LMB_INVALID_SOCKET;
            old->opened = 0;
        }
        remote_dispose(old);
        *old = replacement[i];
    }
    fprintf(stderr, "[lumabri] Segment failover: recovered through %s; restored "
                    "checkpoint at token %zu and replayed %zu token%s\n",
            candidate->advert.peer_name,
            conversation->checkpoint_count,
            total - conversation->checkpoint_count,
            total - conversation->checkpoint_count == 1 ? "" : "s");
    return 0;

recovery_failed:
    for (size_t i = 0; i < conversation->chain_count; i++)
        remote_dispose(&replacement[i]);
    if (!error[0])
        snprintf(error, error_size,
                 "Segment recovery replay failed on the reopened chain");
    return -1;
}

static int conversation_recover(
    SegmentConversation *conversation,
    LmbSegDiscovery *discovery,
    const LmbSegRouteSnapshot *turn_snapshot, size_t failed_index,
    ColiEdgeEngine *edge, const ColiEdgeCapabilities *cap,
    const uint8_t model_root[32], const uint8_t tokenizer_root[32],
    uint32_t context, uint32_t max_rows,
    const int32_t *prompt_tokens, size_t prompt_replayed,
    const int32_t *generated, size_t generated_replayed,
    uint8_t *buffer_a, uint8_t *buffer_b,
    char *error, size_t error_size) {
    if (!conversation || !conversation->active || !turn_snapshot ||
        failed_index >= conversation->chain_count) return -1;
    LmbSegRouteSnapshot refreshed;
    const LmbSegRouteSnapshot *snapshot = turn_snapshot;
    if (discovery &&
        lmb_seg_discovery_refresh_now(discovery, &refreshed) > 0) {
        snapshot = &refreshed;
        if (snapshot->route_generation != turn_snapshot->route_generation)
            fprintf(stderr, "[lumabri] Segment recovery route generation "
                            "%llu -> %llu\n",
                    (unsigned long long)turn_snapshot->route_generation,
                    (unsigned long long)snapshot->route_generation);
    }
    char initial_failure[320], last_failure[256] = "";
    snprintf(initial_failure, sizeof initial_failure, "%s",
             conversation->chain[failed_index].operation_error[0]
                 ? conversation->chain[failed_index].operation_error
                 : "Segment RUN failed");
    const LmbSegRouteEntry *current = &conversation->chain[failed_index].route;
    int prefer_same = !conversation->chain[failed_index].failure_transport;
    uint8_t attempted[LMB_SEG_ROUTE_MAX] = {0};
    size_t attempts = 0;
    int stale_refreshes = 0;
    for (;;) {
        uint32_t chosen_index = UINT32_MAX;
        const LmbSegRouteEntry *chosen = NULL;
        for (uint32_t j = 0; j < snapshot->count; j++) {
            const LmbSegRouteEntry *candidate = &snapshot->entries[j];
            /* An executor which returned a status gets one clean-session retry;
             * a transport failure already exhausted direct and relay, so exact-
             * range replicas come first. Every candidate remains a final tier. */
            if (attempted[j] ||
                !route_same_range(candidate, current, context, max_rows))
                continue;
            if (recovery_route_better(candidate, chosen, current, prefer_same)) {
                chosen = candidate;
                chosen_index = j;
            }
        }
        if (!chosen) break;
        attempted[chosen_index] = 1;
        attempts++;
        error[0] = 0;
        if (!conversation_recover_attempt(
                conversation, failed_index, chosen, snapshot, edge, cap,
                model_root, tokenizer_root, context, max_rows,
                prompt_tokens, prompt_replayed, generated, generated_replayed,
                buffer_a, buffer_b, error, error_size)) {
            conversation->route_generation = snapshot->route_generation;
            return 0;
        }
        snprintf(last_failure, sizeof last_failure, "%s",
                 error[0] ? error : "recovery route failed");
        /* The tracker can move again BETWEEN our refresh and the OPENs — a
         * peer dies or joins, every executor heartbeat accepts the newer
         * generation, and a healthy range answers STALE_OWNER to fencing we
         * fetched milliseconds ago. One refresh per rejection, bounded: the
         * race window is heartbeat-sized, not unbounded. */
        if (discovery && stale_refreshes < 2 &&
            strstr(last_failure, "stale owner") &&
            lmb_seg_discovery_refresh_now(discovery, &refreshed) > 0) {
            stale_refreshes++;
            fprintf(stderr, "[lumabri] Segment recovery route generation "
                            "%llu -> %llu (stale-owner retry %d)\n",
                    (unsigned long long)snapshot->route_generation,
                    (unsigned long long)refreshed.route_generation,
                    stale_refreshes);
            snapshot = &refreshed;
            memset(attempted, 0, sizeof attempted);
            attempts = 0;
        }
    }
    if (!attempts)
        snprintf(error, error_size,
                 "%.180s; no compatible Segment recovery route exists",
                 initial_failure);
    else
        snprintf(error, error_size,
                 "%.96s; all Segment recovery routes failed: %.96s",
                 initial_failure, last_failure);
    return -1;
}

static double monotonic_seconds(void) {
    struct timespec value;
    if (clock_gettime(CLOCK_MONOTONIC, &value)) return NAN;
    return (double)value.tv_sec + (double)value.tv_nsec * 1e-9;
}

static void generation_result_free(GenerationResult *result) {
    if (!result) return;
    free(result->text);
    free(result->tokens);
    memset(result, 0, sizeof *result);
}

/* Detokenize complete prefixes. Some adapters cannot yet decode a prefix that
 * ends inside a byte-fallback character. A non-final failure only defers text;
 * the final prefix MUST decode successfully. Never emit a partial UTF-8 scalar
 * or a trailing replacement which another byte token could still complete. */
static int generation_stable_bytes(const char *previous, size_t previous_bytes,
    const char *text, size_t bytes, size_t emitted, int flush, size_t *result) {
    if (emitted > bytes || emitted > previous_bytes ||
        (emitted && (!previous || memcmp(previous, text, emitted)))) return -1;
    size_t stable = 0;
    if (flush) stable = bytes;
    else if (previous) {
        size_t common = previous_bytes < bytes ? previous_bytes : bytes;
        while (stable < common && previous[stable] == text[stable]) stable++;
        while (stable && stable < bytes && ((unsigned char)text[stable] & 0xc0) == 0x80) stable--;
        /* A replacement at the end of the common prefix may still belong to
         * an incomplete byte-fallback scalar, even with newer text after it. */
        while (stable >= 3 && !memcmp(text + stable - 3, "\xef\xbf\xbd", 3)) stable -= 3;
    }
    /* The prefix was checked above. Conservative suffix holdback cannot
     * revoke identical bytes already delivered to the client. */
    *result = stable < emitted ? emitted : stable;
    return 0;
}

static int generation_stream_prefix(ColiEdgeEngine *edge,
                                    const int32_t *tokens, size_t count,
                                    int32_t eos_token,
                                    int flush,
                                    GenerationEventFn event, void *opaque,
                                    char **previous, size_t *previous_bytes,
                                    size_t *emitted_bytes,
                                    char *error, size_t error_size) {
    while (count && tokens[count - 1] == eos_token) count--;
    size_t bytes = 0;
    if (count && coli_edge_detokenize(edge, tokens, count, NULL, 0, &bytes,
                                     error, error_size)) {
        if (!flush) { if (error_size) error[0]=0; return 0; }
        return -1;
    }
    char *text = malloc(bytes + 1u);
    if (!text) { snprintf(error, error_size, "out of memory streaming token"); return -1; }
    if (count && coli_edge_detokenize(edge, tokens, count, text, bytes + 1u,
                                     &bytes, error, error_size)) {
        free(text);
        if (!flush) { if (error_size) error[0]=0; return 0; }
        return -1;
    }
    text[bytes] = 0;
    size_t stable = 0;
    if (generation_stable_bytes(*previous, *previous_bytes, text, bytes,
                                *emitted_bytes, flush, &stable)) {
        free(text);
        snprintf(error, error_size,
                 "tokenizer rewrote text that was already streamed");
        return -1;
    }
    size_t delta = stable - *emitted_bytes;
    if (delta && event && event(opaque, GEN_EVENT_DATA, count, 0,
                                text + *emitted_bytes, delta)) {
        free(text);
        snprintf(error, error_size, "stream consumer closed during generation");
        return -1;
    }
    free(*previous);
    *previous = text;
    *previous_bytes = bytes;
    *emitted_bytes = stable;
    return 0;
}

/* A request without a conversation cannot recover, but the failing peer's
 * own status (quota, busy, stale owner...) is still the actionable reason;
 * it was already formatted into operation_error, so do not discard it. */
static void peer_failure_reason(const RemoteSegment *chain, size_t index,
                                char *error, size_t error_size) {
    snprintf(error, error_size, "%.240s",
             chain[index].operation_error[0]
                 ? chain[index].operation_error
                 : "Segment peer failed and recovery was unavailable");
}

static int segment_generate(ColiEdgeEngine *edge,
                            const ColiEdgeCapabilities *cap,
                            RemoteSegment *chain, size_t chain_count,
                            const uint8_t model_root[32],
                            const uint8_t tokenizer_root[32],
                            uint32_t context, uint32_t max_rows,
                            const char *prompt, size_t prompt_bytes,
                            const int32_t *provided_tokens,
                            size_t provided_count, uint32_t wanted_tokens,
                            double temperature, double top_p,
                            LmbSampler *sampler,
                            SegmentConversation *conversation,
                            LmbSegDiscovery *discovery,
                            const LmbSegRouteSnapshot *route_snapshot,
                            uint64_t route_generation,
                            GenerationEventFn event, void *event_opaque,
                            GenerationResult *result,
                            char *error, size_t error_size) {
    memset(result, 0, sizeof *result);
    /* Own the reason from here on: a caller's placeholder left in place would
     * report the previous stage's failure for this one. */
    if (error && error_size) error[0] = 0;
    double started = monotonic_seconds();
    size_t opened = 0;
    int32_t *prompt_tokens = NULL;
    int32_t *generated = NULL;
    int32_t *history = NULL; /* prompt + generated: what a draft source reads */
    uint8_t *buffer_a = NULL, *buffer_b = NULL;
    float *logits = NULL;
    char *stream_text = NULL;
    size_t stream_text_bytes = 0, stream_emitted_bytes = 0;
    RemoteSegment *active_chain = chain;
    size_t active_count = chain_count;
    size_t prefilled = 0;
    const LmbDraftHeadBinding *head = NULL;
    void *head_session = NULL;
    int rc = -1;

    size_t prompt_count = provided_count;
    if (provided_tokens) {
        if (!provided_count || provided_count > SIZE_MAX / sizeof *prompt_tokens)
            goto cleanup;
        prompt_tokens = malloc(provided_count * sizeof *prompt_tokens);
        if (!prompt_tokens) goto cleanup;
        memcpy(prompt_tokens, provided_tokens,
               provided_count * sizeof *prompt_tokens);
    } else {
        if (!prompt ||
            coli_edge_tokenize(edge, prompt, prompt_bytes, NULL, 0,
                               &prompt_count, error, error_size))
            goto cleanup;
        if(!prompt_count || prompt_count > SIZE_MAX / sizeof *prompt_tokens) {
            snprintf(error,error_size,"Tokenizer produced an invalid token count; verify the checkpoint tokenizer");
            goto cleanup;
        }
        prompt_tokens = malloc(prompt_count * sizeof *prompt_tokens);
        size_t actual_count = 0;
        if (!prompt_tokens ||
            coli_edge_tokenize(edge, prompt, prompt_bytes, prompt_tokens,
                               prompt_count, &actual_count,
                               error, error_size) ||
            actual_count != prompt_count)
            goto cleanup;
    }

    if (lmb_vision_tokens(prompt_tokens,prompt_count)) {
        snprintf(error,error_size,"Image tokens do not match the prepared vision rows"); goto cleanup;
    }
    if (conversation) {
        int same_route = conversation_route_equal(conversation, chain,
                                                  chain_count,
                                                  route_generation);
        int same_prefix = same_route &&
            conversation->committed_count <= prompt_count &&
            (!conversation->committed_count ||
             !memcmp(conversation->committed_tokens, prompt_tokens,
                     conversation->committed_count * sizeof *prompt_tokens));
        if (!same_prefix) {
            if (conversation_reset(conversation)) {
                snprintf(error, error_size, "Previous Segment session could not be released; retry after the donor is reachable");
                result->replica_unavailable=1;
                goto cleanup;
            }
            memcpy(conversation->chain, chain,
                   chain_count * sizeof *conversation->chain);
            conversation->chain_count = chain_count;
            conversation->route_generation = route_generation;
            for (size_t i = 0; i < chain_count; i++)
                conversation->chain[i].fd = LMB_INVALID_SOCKET;
        } else {
            prefilled = conversation->committed_count;
            if (prefilled)
                fprintf(stderr, "[lumabri] Segment KV reuse: %zu/%zu prompt "
                        "tokens already resident\n", prefilled, prompt_count);
        }
        active_chain = conversation->chain;
        active_count = conversation->chain_count;
    }

    if (!conversation || !conversation->active) {
        LmbSegId session_id;
        lmb_random(session_id.bytes, sizeof session_id.bytes);
        for (; opened < active_count; opened++) {
            active_chain[opened].fd = LMB_INVALID_SOCKET;
            if (remote_open_current(&active_chain[opened], &session_id, model_root,
                            tokenizer_root, context, max_rows, open_refresh_discovery, discovery,
                            error, error_size)) {
                result->replica_unavailable=1;
                goto cleanup;
            }
        }
        if (conversation) conversation->active = 1;
    } else {
        opened = active_count;
    }
    result->stages_valid = active_count > 0 && active_count <= LMB_SEG_ROUTE_MAX;
    result->stage_count = result->stages_valid ? active_count : 0;
    for (size_t i = 0; i < result->stage_count; i++) {
        result->stages[i].begin = active_chain[i].route.advert.layer_begin;
        result->stages[i].end = active_chain[i].route.advert.layer_end;
        result->stages[i].owner = active_chain[i].open.owner;
        result->links[i] = active_chain[i].link;
    }
    if (prompt_count > context || wanted_tokens > context - prompt_count) {
        snprintf(error, error_size, "prompt plus output exceeds context (%u)",
                 context);
        goto cleanup;
    }
    if (prefilled >= prompt_count) {
        /* We do not keep the last hidden row at Edge. A normal chat turn
         * always appends role/user tokens; an identical resubmission safely
         * rebuilds instead of sampling from stale or duplicated state. */
        if (conversation) {
            conversation_reset(conversation);
            snprintf(error, error_size, "Segment prompt did not extend the "
                     "resident conversation; retry after session rebuild");
        }
        goto cleanup;
    }
    generated = malloc((size_t)wanted_tokens * sizeof *generated);
    /* A block never exceeds what one RUN, one Edge call or the setting takes. */
    uint32_t draft_block = segment_drafts.mode == LMB_DRAFT_OFF ? 0 : segment_drafts.rows;
    if (draft_block > max_rows) draft_block = max_rows;
    if (draft_block > cap->max_batch_rows) draft_block = cap->max_batch_rows;
    if (draft_block < 2) draft_block = 0;
    if (draft_block) {
        history = malloc((prompt_count + (size_t)wanted_tokens) * sizeof *history);
        if (history) memcpy(history, prompt_tokens, prompt_count * sizeof *history);
    }
    if (temperature > 0.0) {
        if (!(cap->flags & COLI_EDGE_CAP_LOGITS) || !sampler) {
            snprintf(error, error_size,
                     "Colibri Edge logits are unavailable for sampling");
            goto cleanup;
        }
        logits = malloc((size_t)cap->vocab_size * sizeof *logits);
    }
    size_t max_bytes = lmb_state_bytes(max_rows, cap->state_width,
                                       cap->state_dtype);
    buffer_a = max_bytes ? malloc(max_bytes) : NULL;
    buffer_b = max_bytes ? malloc(max_bytes) : NULL;
    if (!generated || !buffer_a || !buffer_b || (draft_block && !history) ||
        (temperature > 0.0 && !logits)) {
        snprintf(error, error_size, "out of memory preparing Segment run");
        goto cleanup;
    }
    /* The checkpoint's own draft head, when the Edge loaded one. It reads
     * every committed final row, prefill included, and proposes from them. */
    if (draft_block && segment_drafts.mode >= LMB_DRAFT_HEAD &&
        cap->state_dtype == COLI_EDGE_DTYPE_F32 && (head = lmb_draft_head())) {
        void **slot = conversation ? &conversation->draft_head : &head_session;
        if (!*slot && head->session_create(head->owner, context, slot)) {
            fprintf(stderr, "[lumabri] draft head: no memory for this conversation's rows; "
                            "decoding without it\n");
            head = NULL;
        }
        head_session = *slot;
    }
    uint8_t *final_state = NULL;
    uint32_t final_rows = 0;
    if (event && event(event_opaque, GEN_EVENT_PREFILL, prefilled,
                       prompt_count, NULL, 0)) {
        snprintf(error, error_size, "stream consumer closed before prefill");
        goto cleanup;
    }
    for (size_t offset = prefilled; offset < prompt_count; offset += max_rows) {
        if(lmb_resident_memory_check()) {
            snprintf(error,error_size,"Edge physical residency lost; resident preparation must be renewed");goto cleanup;
        }
        uint32_t rows = (uint32_t)(prompt_count - offset);
        if (rows > max_rows) rows = max_rows;
        size_t bytes = lmb_state_bytes(rows, cap->state_width,
                                       cap->state_dtype);
        ColiEdgeEmbedRequest embed = {
            .struct_size = sizeof embed, .rows = rows,
            .token_ids = prompt_tokens + offset, .token_count = rows,
            .output = buffer_a, .output_bytes = bytes,
        };
        if (coli_edge_embed(edge, &embed, error, error_size) ||
            lmb_vision_overlay(offset,rows,buffer_a,cap->state_width)) goto cleanup;
        uint8_t *first = buffer_a, *second = buffer_b;
        int failed = chain_run_observed(active_chain, active_count,
                               prompt_tokens + offset, rows,
                               &first, &second, bytes, result, 0);
        if (failed && event) {
            size_t failed_index = (size_t)(-failed - 1);
            const char *peer = active_chain[failed_index].route.advert.peer_name;
            (void)event(event_opaque, GEN_EVENT_FAILOVER, failed_index,
                        active_count, peer, strlen(peer));
        }
        if (failed && (!conversation || !route_snapshot ||
            conversation_recover(conversation, discovery, route_snapshot,
                                 (size_t)(-failed - 1), edge, cap,
                                 model_root, tokenizer_root, context, max_rows,
                                 prompt_tokens, offset, NULL, 0,
                                 buffer_a, buffer_b, error, error_size))) {
            if (!error[0])
                peer_failure_reason(active_chain, (size_t)(-failed - 1),
                                    error, error_size);
            result->replica_unavailable=1;
            goto cleanup;
        }
        if (failed) {
            if (coli_edge_embed(edge, &embed, error, error_size) ||
                lmb_vision_overlay(offset,rows,buffer_a,cap->state_width)) goto cleanup;
            first = buffer_a; second = buffer_b;
            if (chain_run(active_chain, active_count,
                          prompt_tokens + offset, rows,
                          &first, &second, bytes)) { result->replica_unavailable=1; goto cleanup; }
        }
        final_state = first;
        final_rows = rows;
        if (head && head->commit(head->owner, head_session, offset, rows,
                                 prompt_tokens + offset, (const float *)(const void *)first))
            head = NULL;
        if (event && event(event_opaque, GEN_EVENT_PREFILL, offset + rows,
                           prompt_count, NULL, 0)) {
            snprintf(error, error_size, "stream consumer closed during prefill");
            goto cleanup;
        }
        if (first != buffer_a) {
            uint8_t *swap = buffer_a; buffer_a = buffer_b; buffer_b = swap;
        }
    }
    /* Decode timing starts after the complete prompt has traversed the
     * chain. Keep it separate from TTFT so metric A is not prompt-length
     * dependent. */
    double decode_started = monotonic_seconds();
    size_t element = cap->state_dtype == COLI_EDGE_DTYPE_F32 ? 4u : 2u;
    const uint8_t *last = final_state +
        (size_t)(final_rows - 1) * cap->state_width * element;
    size_t state_row_bytes = (size_t)cap->state_width * element;
    ColiEdgeSelectRequest select = {
        .struct_size = sizeof select, .rows = 1,
        .input = last, .input_bytes = state_row_bytes,
        .token_ids = generated, .token_capacity = 1,
    };
    ColiEdgeLogitsRequest logits_request = {
        .struct_size = sizeof logits_request, .rows = 1,
        .input = last, .input_bytes = state_row_bytes,
        .logits = logits, .logits_capacity = cap->vocab_size,
    };
    if (temperature > 0.0) {
        if (coli_edge_logits(edge, &logits_request, error, error_size) ||
            lmb_sample_logits(sampler, logits, cap->vocab_size,
                              temperature, top_p, generated)) {
            if (!error[0]) snprintf(error, error_size, "sampling failed");
            goto cleanup;
        }
    } else if (coli_edge_select(edge, &select, error, error_size)) goto cleanup;
    if(lmb_resident_memory_check()) {
        snprintf(error,error_size,"Edge physical residency lost; resident preparation must be renewed");goto cleanup;
    }
    double first_selected_at=monotonic_seconds(), last_selected_at=first_selected_at;
    size_t generated_count = 1;
    uint64_t draft_single_rounds = 0; /* draft rounds that carried one row */
    if (history) history[prompt_count] = generated[0];
    if (event &&
        (generation_stream_prefix(edge, generated, generated_count,
                                  cap->eos_token_id, 0, event, event_opaque,
                                  &stream_text, &stream_text_bytes,
                                  &stream_emitted_bytes,
                                  error, error_size) ||
         event(event_opaque, GEN_EVENT_DECODE, generated_count,
               wanted_tokens, NULL, 0))) goto cleanup;
    while (generated_count < wanted_tokens &&
           generated[generated_count - 1] != cap->eos_token_id) {
        if(lmb_resident_memory_check()) {
            snprintf(error,error_size,"Edge physical residency lost; resident preparation must be renewed");goto cleanup;
        }
        uint32_t chain_rows = draft_block ? chain_draft_rows(active_chain, active_count) : 0;
        if (chain_rows) {
            /* One round carries the certain row (the last selected token)
             * and the drafts after it. Row i's output is what the model
             * selects after the tokens up to row i, so it stands exactly
             * while every draft before it was the token really selected.
             * Selection, sampling included, runs once per kept token in the
             * same order as without drafts: the reply is identical. */
            int32_t block[LMB_DRAFT_MAX_ROWS];
            uint64_t position = prompt_count + generated_count - 1;
            size_t room = wanted_tokens - generated_count;
            if (room > draft_block) room = draft_block;
            if (room > chain_rows) room = chain_rows;
            block[0] = generated[generated_count - 1];
            uint32_t rows = 1, head_rows = 0, used = 0;
            if (room > 1 && segment_draft_script.count)
                rows += (uint32_t)lmb_draft_scripted(&segment_draft_script, generated_count,
                                                     block + 1, room - 1);
            else if (room > 1) {
                /* The head first: it reads the model's own state. Lookup
                 * stands in when the head is absent or has not read up to
                 * this position. */
                uint32_t made = head ? head->propose(head->owner, head_session, block[0], position,
                                                     block + 1, (uint32_t)(room - 1)) : 0;
                head_rows = made;
                lmb_draft_trace(position, block + 1, made);
                if (!made && segment_drafts.mode != LMB_DRAFT_HEAD)
                    made = (uint32_t)lmb_draft_lookup(history, prompt_count + generated_count,
                                                      block + 1, room - 1);
                rows += made;
            }
            /* A proposal the vocabulary does not hold cannot be selected. */
            for (uint32_t row = 1; row < rows; row++)
                if (block[row] < 0 || (uint32_t)block[row] >= cap->vocab_size) {
                    rows = row;
                    break;
                }
            size_t bytes = lmb_state_bytes(rows, cap->state_width, cap->state_dtype);
            ColiEdgeEmbedRequest embed = {
                .struct_size = sizeof embed, .rows = rows,
                .token_ids = block, .token_count = rows,
                .output = buffer_a, .output_bytes = bytes,
            };
            if (coli_edge_embed(edge, &embed, error, error_size)) goto cleanup;
            uint8_t *first = buffer_a, *second = buffer_b;
            int failed = chain_draft(active_chain, active_count, block, rows,
                                     position, &first, &second, bytes, result);
            if (failed) {
                size_t failed_index = (size_t)(-failed - 1);
                const char *peer = active_chain[failed_index].route.advert.peer_name;
                if (event)
                    (void)event(event_opaque, GEN_EVENT_FAILOVER, failed_index,
                                active_count, peer, strlen(peer));
                /* Recovery opens fresh sessions and replays the committed
                 * tokens; nothing provisional survives it. The step is then
                 * taken again, with or without drafts as the new chain allows. */
                if (!conversation || !route_snapshot ||
                    conversation_recover(conversation, discovery, route_snapshot,
                                         failed_index, edge, cap,
                                         model_root, tokenizer_root, context, max_rows,
                                         prompt_tokens, prompt_count,
                                         generated, generated_count - 1,
                                         buffer_a, buffer_b, error, error_size)) {
                    if (!error[0])
                        peer_failure_reason(active_chain, failed_index,
                                            error, error_size);
                    result->replica_unavailable=1;
                    goto cleanup;
                }
                continue;
            }
            result->drafts.rounds++;
            result->drafts.proposed += rows - 1;
            if (head_rows > rows - 1) head_rows = rows - 1;
            result->head_proposed += head_rows;
            if (rows == 1) draft_single_rounds++;
            for (uint32_t row = 0; row < rows; row++) {
                const uint8_t *state = first + (size_t)row * state_row_bytes;
                select.input = state;
                select.token_ids = generated + generated_count;
                logits_request.input = state;
                if (temperature > 0.0) {
                    if (coli_edge_logits(edge, &logits_request, error, error_size) ||
                        lmb_sample_logits(sampler, logits, cap->vocab_size,
                                          temperature, top_p,
                                          generated + generated_count)) {
                        if (!error[0]) snprintf(error, error_size, "sampling failed");
                        goto cleanup;
                    }
                } else if (coli_edge_select(edge, &select, error, error_size))
                    goto cleanup;
                int32_t selected = generated[generated_count];
                history[prompt_count + generated_count] = selected;
                last_selected_at=monotonic_seconds();
                generated_count++;
                used++;
                result->drafts.tokens++;
                if (row) result->drafts.accepted++;
                if (row && head_rows) result->head_accepted++;
                if (event &&
                    (generation_stream_prefix(edge, generated, generated_count,
                                              cap->eos_token_id, 0, event, event_opaque,
                                              &stream_text, &stream_text_bytes,
                                              &stream_emitted_bytes,
                                              error, error_size) ||
                     event(event_opaque, GEN_EVENT_DECODE, generated_count,
                           wanted_tokens, NULL, 0))) goto cleanup;
                if (generated_count >= wanted_tokens ||
                    selected == cap->eos_token_id ||
                    (row + 1 < rows && block[row + 1] != selected)) break;
            }
            /* Exactly the rows a token was selected from are committed. */
            if (head && used && head->commit(head->owner, head_session, position, used, block,
                                             (const float *)(const void *)first))
                head = NULL;
            if(lmb_resident_memory_check()) {
                snprintf(error,error_size,"Edge physical residency lost; resident preparation must be renewed");goto cleanup;
            }
            continue;
        }
        int32_t token = generated[generated_count - 1];
        size_t bytes = lmb_state_bytes(1, cap->state_width, cap->state_dtype);
        ColiEdgeEmbedRequest embed = {
            .struct_size = sizeof embed, .rows = 1,
            .token_ids = &token, .token_count = 1,
            .output = buffer_a, .output_bytes = bytes,
        };
        if (coli_edge_embed(edge, &embed, error, error_size)) goto cleanup;
        uint8_t *first = buffer_a, *second = buffer_b;
        int failed = chain_run_observed(active_chain, active_count, &token, 1,
                               &first, &second, bytes, result, 1);
        if (failed && event) {
            size_t failed_index = (size_t)(-failed - 1);
            const char *peer = active_chain[failed_index].route.advert.peer_name;
            (void)event(event_opaque, GEN_EVENT_FAILOVER, failed_index,
                        active_count, peer, strlen(peer));
        }
        if (failed && (!conversation || !route_snapshot ||
            conversation_recover(conversation, discovery, route_snapshot,
                                 (size_t)(-failed - 1), edge, cap,
                                 model_root, tokenizer_root, context, max_rows,
                                 prompt_tokens, prompt_count,
                                 generated, generated_count - 1,
                                 buffer_a, buffer_b, error, error_size))) {
            if (!error[0])
                peer_failure_reason(active_chain, (size_t)(-failed - 1),
                                    error, error_size);
            result->replica_unavailable=1;
            goto cleanup;
        }
        if (failed) {
            if (coli_edge_embed(edge, &embed, error, error_size)) goto cleanup;
            first = buffer_a; second = buffer_b;
            if (chain_run(active_chain, active_count, &token, 1,
                          &first, &second, bytes)) { result->replica_unavailable=1; goto cleanup; }
        }
        select.input = first;
        select.token_ids = generated + generated_count;
        logits_request.input = first;
        if (temperature > 0.0) {
            if (coli_edge_logits(edge, &logits_request, error, error_size) ||
                lmb_sample_logits(sampler, logits, cap->vocab_size,
                                  temperature, top_p,
                                  generated + generated_count)) {
                if (!error[0]) snprintf(error, error_size, "sampling failed");
                goto cleanup;
            }
        } else if (coli_edge_select(edge, &select, error, error_size))
            goto cleanup;
        if(lmb_resident_memory_check()) {
            snprintf(error,error_size,"Edge physical residency lost; resident preparation must be renewed");goto cleanup;
        }
        last_selected_at=monotonic_seconds();
        if (head && head->commit(head->owner, head_session, prompt_count + generated_count - 1, 1,
                                 &token, (const float *)(const void *)first))
            head = NULL;
        if (history) history[prompt_count + generated_count] = generated[generated_count];
        generated_count++;
        if (result->drafts.rounds) { /* a mixed reply still counts every round */
            result->drafts.rounds++;
            result->drafts.tokens++;
            draft_single_rounds++;
        }
        if (event &&
            (generation_stream_prefix(edge, generated, generated_count,
                                      cap->eos_token_id, 0, event, event_opaque,
                                      &stream_text, &stream_text_bytes,
                                      &stream_emitted_bytes,
                                      error, error_size) ||
             event(event_opaque, GEN_EVENT_DECODE, generated_count,
                   wanted_tokens, NULL, 0))) goto cleanup;
    }
    /* The last block may have left rows whose draft was wrong. A persistent
     * conversation takes them back now, so the checkpoint and the next
     * turn's prefill find every segment at the committed position. A
     * one-shot chain is closed below and needs nothing. */
    int draft_tail_lost = 0;
    if (conversation && result->drafts.rounds) {
        uint64_t committed_position = prompt_count + generated_count - 1;
        int ahead = 0;
        for (size_t i = 0; i < active_count; i++)
            ahead |= active_chain[i].position != committed_position;
        if (ahead) {
            uint8_t *first = buffer_a, *second = buffer_b;
            if (chain_draft(active_chain, active_count, NULL, 0,
                            committed_position, &first, &second, 0, NULL)) {
                /* The reply is complete and correct; only the resident
                 * state is unusable. Rebuild it on the next turn. */
                fprintf(stderr, "[lumabri] Segment chain could not discard its "
                                "last draft rows; the next turn rebuilds the session\n");
                conversation_reset(conversation);
                draft_tail_lost = 1;
            } else {
                result->drafts.rounds++;
                result->drafts.discards++;
            }
        }
    }
    /* The token that stopped generation is a control marker, not text. The
     * monolithic engines never put it in the reply and the TUI must not
     * either — a user was shown a literal end-of-sentence marker at the end
     * of every Segment answer. The raw IDs still carry it: the oracle gate
     * compares token IDs, not rendered text. */
    size_t text_tokens = generated_count;
    while (text_tokens && generated[text_tokens - 1] == cap->eos_token_id)
        text_tokens--;
    if (event && generation_stream_prefix(
            edge, generated, generated_count, cap->eos_token_id, 1,
            event, event_opaque, &stream_text, &stream_text_bytes,
            &stream_emitted_bytes,
            error, error_size)) goto cleanup;
    size_t text_bytes = stream_text_bytes;
    char *text = stream_text;
    if (!event) {
        if (text_tokens &&
            coli_edge_detokenize(edge, generated, text_tokens, NULL, 0,
                                 &text_bytes, error, error_size)) goto cleanup;
        text = malloc(text_bytes + 1);
        if (!text || (text_tokens &&
                      coli_edge_detokenize(edge, generated, text_tokens,
                                           text, text_bytes + 1, &text_bytes,
                                           error, error_size))) {
            free(text);
            goto cleanup;
        }
        text[text_bytes] = 0;
    }
    stream_text = NULL;
    if (conversation && !draft_tail_lost) {
        size_t generated_committed = generated_count ? generated_count - 1 : 0;
        size_t committed_count = prompt_count + generated_committed;
        if (conversation_has_replica(conversation, route_snapshot,
                                     context, max_rows) &&
            conversation_checkpoint(conversation, committed_count))
            fprintf(stderr, "[lumabri] Segment checkpoint unavailable; "
                            "failover will replay from token %zu\n",
                    conversation->checkpoint_count);
        else if (event && conversation->checkpoint_count)
            (void)event(event_opaque, GEN_EVENT_CHECKPOINT,
                        conversation->checkpoint_count,
                        committed_count, NULL, 0);
        if (committed_count > SIZE_MAX / sizeof *prompt_tokens) {
            free(text); goto cleanup;
        }
        int32_t *committed = malloc(committed_count * sizeof *committed);
        if (!committed) {
            free(text);
            snprintf(error, error_size, "out of memory retaining Segment KV "
                     "token prefix");
            goto cleanup;
        }
        memcpy(committed, prompt_tokens, prompt_count * sizeof *committed);
        if (generated_committed)
            memcpy(committed + prompt_count, generated,
                   generated_committed * sizeof *committed);
        free(conversation->committed_tokens);
        conversation->committed_tokens = committed;
        conversation->committed_count = committed_count;
    }
    result->text = text;
    result->text_bytes = text_bytes;
    result->tokens = generated;
    result->token_count = generated_count;
    result->ended_by_eos = generated_count && generated[generated_count-1] == cap->eos_token_id;
    result->prompt_count = prompt_count;
    double finished_at=monotonic_seconds();
    result->elapsed_seconds = finished_at - started;
    result->decode_seconds = finished_at - decode_started; /* legacy JSON convention */
    result->metrics=(LmbGenerationMetrics){
        .generated_tokens=(uint32_t)generated_count,.decode_steps=(uint32_t)generated_count-1,
        .prefill_seconds=first_selected_at-started,.decode_seconds=last_selected_at-first_selected_at,
        .total_seconds=finished_at-started};
    /* A one-token answer has no decode observation. Completed turns must
     * have one measured RUN per decode step at EVERY range. */
    /* With drafts the measured steps are the rounds that carried one row;
     * a reply made only of blocks has no per-step observation. */
    uint64_t measured_steps = result->drafts.rounds ? draft_single_rounds
                                                    : result->metrics.decode_steps;
    for (size_t i = 0; i < result->stage_count; i++)
        if (result->stages[i].timing.decode_calls != measured_steps ||
            (result->drafts.rounds && !measured_steps))
            result->stages_valid = 0;
    generated = NULL;
    rc = 0;

cleanup:
    if (rc) result->stages_valid = 0;
    if (rc && error && error_size && !error[0])
        snprintf(error, error_size, "Segment generation failed and the engine "
                 "reported no reason");
    if (conversation) {
        if (rc) conversation_reset(conversation);
    } else {
        for (size_t index = 0; index < opened; index++)
            remote_close(&active_chain[index]);
        if (head_session && lmb_draft_head())
            lmb_draft_head()->session_destroy(lmb_draft_head()->owner, head_session);
    }
    free(prompt_tokens);
    free(generated);
    free(history);
    free(logits);
    free(buffer_a);
    free(buffer_b);
    free(stream_text);
    return rc;
}

/* JSON is also used as one bounded line in the engine log. Only fixed hex
 * identifiers and numbers are emitted; no prompt, token or peer-name bytes. */
static void stage_observations_print(FILE *stream, const GenerationResult *result) {
    fprintf(stream, "{\"version\":1,\"scope\":\"client_run_round_trip\",\"valid\":%s,\"stages\":[",
            result->stages_valid ? "true" : "false");
    for (size_t i = 0; result->stages_valid && i < result->stage_count; i++) {
        const StageObservation *s = &result->stages[i];
        const LmbStageMetrics *m = &s->timing;
        char lease[33]; lmb_hex(lease, s->owner.lease_id.bytes, sizeof s->owner.lease_id.bytes);
        fprintf(stream, "%s{\"begin\":%u,\"end\":%u,\"lease\":\"%s\","
                "\"route_generation\":%llu,\"fencing_epoch\":%llu,"
                "\"prefill_calls\":%llu,\"prefill_rows\":%llu,\"prefill_seconds\":%.9f,"
                "\"decode_calls\":%llu,\"decode_seconds\":%.9f,"
                "\"decode_min_seconds\":%.9f,\"decode_max_seconds\":%.9f}",
                i ? "," : "", s->begin, s->end, lease,
                (unsigned long long)s->owner.route_generation,
                (unsigned long long)s->owner.fencing_epoch,
                (unsigned long long)m->prefill_calls, (unsigned long long)m->prefill_rows,
                m->prefill_seconds, (unsigned long long)m->decode_calls, m->decode_seconds,
                m->decode_min_seconds, m->decode_max_seconds);
    }
    fprintf(stream, "]}");
}

static void route_print(FILE *stream, const char *prefix,
                        const LmbSegRouteSnapshot *snapshot,
                        const RemoteSegment *chain, size_t chain_count) {
    fprintf(stream, "%s Segment route generation %llu: ", prefix,
            (unsigned long long)snapshot->route_generation);
    for (size_t index = 0; index < chain_count; index++)
        fprintf(stream, "%s%s[%u:%u]%s", index ? " -> " : "",
                chain[index].route.advert.peer_name,
                chain[index].route.advert.layer_begin,
                chain[index].route.advert.layer_end,
                chain[index].route.advert.flags & LMB_SEG_ADVERT_FALLBACK
                    ? "(fallback)" : "");
    fputc('\n', stream);
    if (getenv("LUMABRI_SEGMENT_DEBUG_ROUTES"))
        for (uint32_t index = 0; index < snapshot->count; index++) {
            const LmbSegRouteEntry *entry = &snapshot->entries[index];
            fprintf(stream, "[lumabri] Segment candidate %s[%u:%u] "
                    "flags=%u load=%u/%u transport=%u context=%u rows=%u "
                    "predicted=%.2fms numeric=%s\n",
                    entry->advert.peer_name, entry->advert.layer_begin,
                    entry->advert.layer_end, entry->advert.flags,
                    entry->advert.queue_depth, entry->advert.inflight,
                    entry->transport, entry->advert.max_context,
                    entry->advert.max_rows,
                    (double)entry->predicted_us / 1000.0,
                    entry->advert.numeric_class);
        }
    fflush(stream);
}

static int read_exact_stdin(void *output, size_t bytes) {
    unsigned char *cursor = output;
    while (bytes) {
        size_t got = fread(cursor, 1, bytes, stdin);
        if (!got) return -1;
        cursor += got;
        bytes -= got;
    }
    return 0;
}

typedef struct {
    unsigned request_id;
    size_t emitted_bytes;
    LmbServeControl *control;
    int muse;
    LmbMuseStream channels;
    int mistral;
    LmbMistralStream markers;
} ServeGeneration;

static int serve_generation_data(ServeGeneration *serve,const void *data,size_t bytes) {
    printf("DATA %u %zu\n",serve->request_id,bytes);
    if(bytes && fwrite(data,1,bytes,stdout)!=bytes)return -1;
    fputc('\n',stdout);serve->emitted_bytes+=bytes;
    return ferror(stdout)?-1:0;
}

static int serve_generation_event(void *opaque, GenerationEventKind kind,
                                  size_t current, size_t total,
                                  const void *data, size_t data_bytes) {
    ServeGeneration *serve = opaque;
    if (serve->control && atomic_load(&serve->control->cancelled)) return -1;
    switch (kind) {
    case GEN_EVENT_PREFILL:
        printf("PROGRESS %u PREFILL %zu %zu\n", serve->request_id,
               current, total);
        break;
    case GEN_EVENT_DECODE:
        printf("PROGRESS %u DECODE %zu %zu\n", serve->request_id,
               current, total);
        break;
    case GEN_EVENT_FAILOVER:
        printf("PROGRESS %u FAILOVER %.*s\n", serve->request_id,
               (int)data_bytes, data ? (const char *)data : "");
        break;
    case GEN_EVENT_CHECKPOINT:
        printf("PROGRESS %u CHECKPOINT %zu %zu\n", serve->request_id,
               current, total);
        break;
    case GEN_EVENT_DATA:
        if(serve->muse) {
            Cap visible={0};int bad=lmb_muse_feed(&serve->channels,&visible,data,data_bytes);
            if(!bad && visible.len)bad=serve_generation_data(serve,visible.p,visible.len);
            free(visible.p);if(bad)return -1;
        } else if(serve->mistral) {
            Cap visible={0};int bad=lmb_mistral_feed(&serve->markers,&visible,data,data_bytes);
            if(!bad && visible.len)bad=serve_generation_data(serve,visible.p,visible.len);
            free(visible.p);if(bad)return -1;
        } else if(serve_generation_data(serve,data,data_bytes))return -1;
        break;
    }
    fflush(stdout);
    return ferror(stdout) ? -1 : 0;
}

typedef int (*ServeSnapshotFn)(void *, LmbSegRouteSnapshot *, int);
static int serve_discovery_snapshot(void *opaque, LmbSegRouteSnapshot *snapshot, int refresh) {
    if (refresh) (void)lmb_seg_discovery_request_refresh(opaque);
    return lmb_seg_discovery_snapshot(opaque,snapshot);
}

/* A successful RESUME acknowledgement precedes asynchronous route publication.
 * Wait only before OPEN/RUN, under the existing discovery deadline. This never
 * retries model execution, changes a lease or ignores a residency fault. */
static int serve_select_chain(ServeSnapshotFn observe, void *opaque,
                              const LmbServeControl *control, uint32_t timeout_ms,
                              uint32_t layers, uint32_t context, uint32_t rows,
                              LmbSegRouteSnapshot *snapshot, RemoteSegment *chain,
                              size_t *chain_count) {
    *chain_count=0;
    uint64_t now=lmb_io_monotonic_ms();
    if (!now || timeout_ms>60000u) return -1;
    uint64_t deadline=now+timeout_ms, next_refresh=now;
    int refresh=0;
    for (;;) {
        if (atomic_load(&control->cancelled)) return -2;
        if (observe(opaque,snapshot,refresh)>0 && snapshot->complete &&
            !select_chain(snapshot,layers,context,rows,chain,chain_count)) return 0;
        now=lmb_io_monotonic_ms();
        if (!now || now>=deadline) return -1;
        refresh=now>=next_refresh;
        if (refresh) next_refresh=now+250u;
        uint64_t left=deadline-now;
        sleep_ms((unsigned)(left<50u ? left : 50u));
    }
}

static int segment_serve_loop(ColiEdgeEngine *edge,
                              const ColiEdgeCapabilities *cap,
                              LmbSegDiscovery *discovery,
                              const uint8_t model_root[32],
                              const uint8_t tokenizer_root[32],
                              uint32_t context, uint32_t max_rows,
                              uint64_t seed, uint32_t slots, uint32_t discovery_timeout_ms,
                              const char *chat_format) {
    /* Report capabilities before READY, so a pipe reader cannot consume
     * readiness first and lose a later capability line. Direct CLI requests
     * for unavailable stochastic sampling still fail explicitly. */
    if (!slots || slots > LMB_HOST_MAX_SESSIONS) return 1;
    SegmentConversation *conversations = calloc(slots, sizeof *conversations);
    LmbSampler *samplers = calloc(slots, sizeof *samplers);
    if (!conversations || !samplers) { free(conversations); free(samplers); return 1; }
    for (uint32_t i = 0; i < slots; i++) lmb_sampler_init(&samplers[i], seed);
    /* Hosted single-slot sessions need the same cancellation semantics as
     * multi-slot hosts. Keep plain CLI pipes compatible: EOF after one SUBMIT
     * is not cancellation there, and buffered input may contain later turns. */
    const char *host_slots=getenv("LUMABRI_HOST_SESSIONS");
    int controlled=slots>1 || (host_slots && *host_slots);
    if (controlled) setvbuf(stdin, NULL, _IONBF, 0);
    /* The optional seeded SUBMIT field is accepted only by clients that
     * discover this explicit capability; ordinary six-field SUBMIT remains. */
    fputs("\nLUMABRI_RESET 1\n", stdout);
    if (chat_format) printf("LUMABRI_CHAT_FORMAT 1 %s\n",chat_format);
    if (lmb_vision_available()) fputs("LUMABRI_VISION 1\n",stdout);
    fputs("LUMABRI_REQUEST_SEED 1\n", stdout);
    if (controlled) printf("LUMABRI_SLOTS %u\n", slots);
    printf("LUMABRI_SAMPLING %s\nLUMABRI_NUMERIC %u %s\n" SEGMENT_FRAME_READY "\nSTAT 0 0 0 0\n",
           cap->flags & COLI_EDGE_CAP_LOGITS ? "LOGITS" : "GREEDY", cap->abi_version, cap->numeric_class);
    fflush(stdout);
    int result_code = 0;
    char header[512];
    while (fgets(header, sizeof header, stdin)) {
        char reset_id[65], reset_extra;
        unsigned reset_slot;
        /* A cancellation racing the final DONE may arrive after the control
         * reader stopped. It refers to a completed turn, not another slot. */
        unsigned cancelled_id;
        if (controlled && (sscanf(header, "CANCEL %u %c", &cancelled_id, &reset_extra) == 1 ||
                           sscanf(header, "STOP %u %c", &cancelled_id, &reset_extra) == 1)) continue;
        if (sscanf(header, "RESET_SLOT %64s %u %c", reset_id, &reset_slot, &reset_extra) == 2) {
            if (reset_slot >= slots) { result_code = 1; break; }
            if (conversation_reset(&conversations[reset_slot])) {
                /* Unreachable CLOSE is not a corrupted codec or permission
                 * to unload healthy weights. Keep the fenced identities;
                 * this slot cannot be reused until a later reset succeeds. */
                printf("RESET_PENDING %s\n", reset_id); fflush(stdout);
                continue;
            }
            lmb_sampler_init(&samplers[reset_slot], seed);
            printf("RESET_DONE %s\n", reset_id); fflush(stdout);
            continue;
        }
        if (sscanf(header, "RESET %64s %c", reset_id, &reset_extra) == 1) {
            int pending = 0;
            for (uint32_t i = 0; i < slots; i++) {
                if (conversation_reset(&conversations[i])) pending = 1;
                lmb_sampler_init(&samplers[i], seed);
            }
            printf("%s %s\n", pending ? "RESET_PENDING" : "RESET_DONE", reset_id);
            fflush(stdout);
            continue;
        }
        unsigned request_id = 0, slot = 0, max_tokens = 0;
        size_t prompt_bytes = 0;
        double temperature = 0.0, top_p = 0.0;
        char seed_text[24]=""; uint64_t request_seed=0;
        char trailing = 0;
        int vision=!strncmp(header,"SUBMITV ",8);
        int fields=sscanf(header, vision ? "SUBMITV %u %u %zu %u %lf %lf %23s %c" : "SUBMIT %u %u %zu %u %lf %lf %23s %c",
                   &request_id, &slot, &prompt_bytes, &max_tokens,
                   &temperature, &top_p, seed_text, &trailing);
        if ((fields!=6 && fields!=7) || (fields==7 && lmb_request_seed(seed_text,&request_seed)) ||
            slot >= slots || !max_tokens || max_tokens > 4096 || prompt_bytes > (64u << 20) ||
            !isfinite(temperature) || temperature < 0.0 || temperature > 100.0 ||
            !isfinite(top_p) || top_p <= 0.0 || top_p > 1.0) {
            printf("ERROR %u invalid Segment SUBMIT\n", request_id);
            fflush(stdout);
            if (slots > 1) { result_code = 1; break; }
            continue;
        }
        SegmentConversation *conversation = &conversations[slot];
        if (fields==7) lmb_sampler_init(&samplers[slot],request_seed);
        char *prompt = malloc(prompt_bytes + 1);
        if (!prompt || read_exact_stdin(prompt, prompt_bytes)) {
            free(prompt); result_code = 1; break;
        }
        prompt[prompt_bytes] = 0;
        int terminator = fgetc(stdin);
        if (terminator != '\n') {
            free(prompt); result_code = 1; break;
        }
        printf("ACCEPT %u\n", request_id);
        fflush(stdout);

        LmbSegRouteSnapshot snapshot;
        RemoteSegment chain[LMB_SEG_ROUTE_MAX];
        size_t chain_count = 0;
        char error[256] = {0};
        GenerationResult result = {0};
        LmbServeControl control = {0};
        if (controlled && lmb_serve_control_start(&control, request_id)) {
            free(prompt); result_code = 1; break;
        }
        home_edge_control = &control;
        lmb_vision_clear();
        int bad=0;
        if ((vision || conversation->image_turn) && conversation_reset(conversation)) bad=1;
        if (!bad && vision) {
            char *expanded=NULL; size_t expanded_bytes=0; LmbComputePermit permit=LMB_COMPUTE_INVALID;
            if (lmb_compute_acquire(&permit,30000,home_edge_cancel,NULL) ||
                lmb_vision_prepare(prompt,prompt_bytes,&expanded,&expanded_bytes) || home_edge_cancel(NULL)) bad=1;
            lmb_compute_release(&permit);
            if (!bad) { free(prompt); prompt=expanded; prompt_bytes=expanded_bytes; conversation->image_turn=1; }
            else free(expanded);
        }
        if (bad) snprintf(error,sizeof error,"Invalid image input, unavailable vision tower, or reset/cancellation failure");
        if (!bad) bad=serve_select_chain(serve_discovery_snapshot,discovery,&control,
                                  discovery_timeout_ms,cap->num_layers,context,max_rows,
                                  &snapshot,chain,&chain_count);
        if (bad && !error[0]) {
            snprintf(error, sizeof error,
                     "no complete compatible Segment chain");
            result.replica_unavailable=1;
        }
        if (!bad) {
            size_t relay_count = 0, host_count = 0;
            for (size_t i = 0; i < chain_count; i++) {
                relay_count += !(chain[i].route.transport &
                                 LMB_SEG_TRANSPORT_DIRECT) &&
                               (chain[i].route.transport &
                                LMB_SEG_TRANSPORT_RELAY);
                int seen = 0;
                for (size_t j = 0; j < i; j++)
                    if (!strcmp(chain[j].route.advert.peer_name,
                                chain[i].route.advert.peer_name)) seen = 1;
                if (!seen) host_count++;
            }
            printf("PROGRESS %u ROUTE %zu %zu %zu\n", request_id,
                   host_count, chain_count, relay_count);
            fflush(stdout);
            if (conversation->active && conversation->route_generation !=
                                       snapshot.route_generation)
                route_print(stderr, "[segment-route]", &snapshot,
                            chain, chain_count);
            ServeGeneration stream = { .request_id = request_id, .control = &control,
                .muse=chat_format && !strcmp(chat_format,"muse_spark"),
                .mistral=chat_format && !strcmp(chat_format,"mistral_large4") };
            bad = segment_generate(edge, cap, chain, chain_count,
                                   model_root, tokenizer_root,
                                   context, max_rows, prompt, prompt_bytes,
                                   NULL, 0, max_tokens,
                                   temperature, top_p, &samplers[slot], conversation,
                                   discovery,
                                   &snapshot,
                                   snapshot.route_generation,
                                   serve_generation_event, &stream, &result,
                                   error, sizeof error);
            if(!bad && stream.muse) {
                Cap tail={0};bad=lmb_muse_finish(&stream.channels,&tail);
                if(!bad && tail.len)bad=serve_generation_data(&stream,tail.p,tail.len);
                free(tail.p);
                if(bad)snprintf(error,sizeof error,"Invalid Muse response framing");
            }
            if(!bad && stream.mistral) {
                Cap tail={0};bad=lmb_mistral_finish(&stream.markers,&tail);
                if(!bad && tail.len)bad=serve_generation_data(&stream,tail.p,tail.len);
                free(tail.p);
                if(bad)snprintf(error,sizeof error,"Cannot finish Mistral response framing");
            }
            if (!bad && !stream.emitted_bytes)
                (void)serve_generation_data(&stream,NULL,0);
            /* Who actually served this turn — printed EVERY turn, from the
             * conversation's live chain (recovery may have moved it mid-
             * generation). Users kept having to play detective across
             * /swarm and node logs to learn where their tokens went; the
             * answer belongs in the engine tail, one line per turn. */
            if (!bad && conversation->active)
                route_print(stderr, "[segment-route] turn served by",
                            &snapshot, conversation->chain,
                            conversation->chain_count);
        }
        home_edge_control = NULL;
        if (!bad && conversation->active) conversation->image_turn=vision;
        lmb_vision_clear();
        lmb_serve_control_stop(&control);
        free(prompt);
        if (atomic_load(&control.cancelled)) {
            if (!bad) generation_result_free(&result);
            conversation_reset(conversation);
            snprintf(error, sizeof error, "request cancelled"); bad = 1;
            result.replica_unavailable=0;
        }
        if (bad) {
            printf("ERROR %u %s%s\n", request_id,
                result.replica_unavailable ? LMB_REPLICA_RETRYABLE : "",error);
            fflush(stdout);
            if (atomic_load(&control.invalid)) { result_code = 1; break; }
            continue;
        }
        char metrics[192];
        if(lmb_metrics_format(&result.metrics,metrics,sizeof metrics)) {
            /* Observability must not discard a completed reply or its KV
             * history merely because timing could not be validated. */
            snprintf(metrics,sizeof metrics,"PERF_UNAVAILABLE");
        }
        fprintf(stderr, "[segment-stage] request=%u ", request_id);
        stage_observations_print(stderr, &result);
        fputc('\n', stderr); fflush(stderr);
        printf("DONE %u STAT %zu %.3f 0 0 %zu 0 STOP1 %s", request_id,
               result.token_count, lmb_metrics_decode_rate(&result.metrics), result.prompt_count,
               result.ended_by_eos ? "eos" : "length");
        char drafts[96];
        if (!lmb_draft_metrics_format(&result.drafts, drafts, sizeof drafts)) {
            printf(" %s", drafts);
            fprintf(stderr, "[segment-drafts] request=%u rounds=%u tokens=%u "
                    "proposed=%u accepted=%u discards=%u rounds_per_token=%.3f\n",
                    request_id, result.drafts.rounds, result.drafts.tokens,
                    result.drafts.proposed, result.drafts.accepted,
                    result.drafts.discards,
                    lmb_draft_rounds_per_token(&result.drafts));
            if (result.head_proposed)
                fprintf(stderr, "[segment-drafts] request=%u head_proposed=%u head_accepted=%u\n",
                        request_id, result.head_proposed, result.head_accepted);
        }
        int links_valid = result.stages_valid && result.stage_count && result.stage_count <= LMB_STAGE_PROFILE_MAX;
        for (size_t i = 0; links_valid && i < result.stage_count; i++)
            links_valid = lmb_link_current(&result.links[i], (double)time(NULL));
        if (links_valid) {
            printf(" LINKS1 %zu", result.stage_count);
            for (size_t i = 0; i < result.stage_count; i++) {
                const LmbLinkEvidence *v = &result.links[i];
                printf(" %u %u %u %.9f %.9f %.3f %.0f", result.stages[i].begin,
                    result.stages[i].end, v->samples, v->rtt_p50_seconds,
                    v->rtt_max_seconds, v->echo_bytes_per_second, v->measured_at);
            }
        }
        if (result.stages_valid && result.metrics.decode_steps && result.stage_count <= LMB_STAGE_PROFILE_MAX) {
            printf(" STAGES1 %zu", result.stage_count);
            for (size_t i = 0; i < result.stage_count; i++) {
                const StageObservation *s = &result.stages[i];
                printf(" %u %u %llu %.9f", s->begin, s->end,
                    (unsigned long long)s->timing.decode_calls, s->timing.decode_seconds);
            }
        }
        printf(" %s\n", metrics);
        fflush(stdout);
        generation_result_free(&result);
    }
    for (uint32_t i = 0; i < slots; i++) conversation_reset(&conversations[i]);
    free(conversations); free(samplers);
    return result_code;
}

#ifdef _WIN32
#include "src/runtime/lumabri_checkpoint_windows.h"
#include "src/runtime/lumabri_working_set_windows.h"
#include <fcntl.h>
#include <io.h>
static int segment_chat_main(int argc,char **argv) {
#else
int main(int argc, char **argv) {
    lmb_rv_adopt_args(argc, argv);
#endif
    if (argc == 2 && !strcmp(argv[1], "--thread-capacity")) {
        printf("%u\n", lmb_engine_thread_capacity());
        return 0;
    }
    if (lmb_backend_request(getenv("LUMABRI_ENGINE_BACKEND"), &segment_backend_mask)) {
        fprintf(stderr, "unsupported execution backend policy; use cpu or auto\n");
        return 2;
    }
    /* lmb_random shares the header-only signing implementation; retain the
     * primitive in warning-clean builds even though the chatter does not sign. */
    (void)lmb_sign;
    const char *engine_id = arg_value(argc, argv, "--engine");
    const char *model_dir = arg_value(argc, argv, "--model-dir");
    const char *model = arg_value(argc, argv, "--model");
    const char *tracker = arg_value(argc, argv, "--tracker");
    const char *model_root_text = arg_value(argc, argv, "--model-root");
    const char *tokenizer_root_text = arg_value(argc, argv, "--tokenizer-root");
    const char *prompt = arg_value(argc, argv, "--prompt");
    const char *prompt_ids_text = arg_value(argc, argv, "--prompt-ids");
    const char *expect_ids_text = arg_value(argc, argv, "--expect-ids");
    int serve_mode = has_arg(argc, argv, "--serve");
    int json_output = has_arg(argc, argv, "--json");
    segment_direct_only = has_arg(argc, argv, "--direct-only");
    segment_tracker = tracker;
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--retry-first-run")) retry_first_run = 1;
    if (!engine_id || !model_dir || !model || !tracker ||
        (serve_mode ? (prompt || prompt_ids_text || expect_ids_text || json_output)
                    : (!!prompt == !!prompt_ids_text))) {
        usage(argv[0]); return 2;
    }
    if (strlen(engine_id) >= LMB_SEG_ENGINE_MAX ||
        strlen(model) >= LMB_SEG_MODEL_MAX || strlen(tracker) >= 256) {
        usage(argv[0]); return 2;
    }
    if (segment_backend_mask==LMB_SEG_CAP_CPU && lmb_memlock_startup())
        return LMB_MEMLOCK_EXIT;
    uint8_t model_root[32], tokenizer_root[32];
    uint32_t wanted_tokens = 3;
    const char *value = arg_value(argc, argv, "--tokens");
    if (value && lmb_parse_u32(value, 1, 4096, &wanted_tokens)) {
        usage(argv[0]); return 2;
    }
    double temperature = 0.0, top_p = 0.95;
    if (((value = arg_value(argc, argv, "--temperature")) &&
         parse_double(value, 0.0, 100.0, &temperature)) ||
        ((value = arg_value(argc, argv, "--top-p")) &&
         parse_double(value, 0.000001, 1.0, &top_p)) ||
        (arg_value(argc, argv, "--seed") &&
         parse_u64(arg_value(argc, argv, "--seed"), &(uint64_t){0}))) {
        usage(argv[0]); return 2;
    }
    if (lmb_draft_setting(arg_value(argc, argv, "--drafts"),
                          arg_value(argc, argv, "--draft-rows"), &segment_drafts)) {
        fprintf(stderr, "Drafts setting is not valid: use --drafts off|lookup|head|auto "
                        "(or LUMABRI_DRAFTS) and --draft-rows 2..%u (or LUMABRI_DRAFT_BLOCK)\n",
                LMB_DRAFT_MAX_ROWS);
        return 2;
    }
    if (segment_drafts.mode != LMB_DRAFT_OFF && lmb_draft_script_load(&segment_draft_script)) {
        fprintf(stderr, "LUMABRI_DRAFT_SCRIPT is not a comma-separated list of token IDs\n");
        return 2;
    }
    if (segment_drafts.mode != LMB_DRAFT_OFF)
        fprintf(stderr, "[lumabri] drafts: %s, up to %u rows per round where every "
                        "segment of the chain supports them\n",
                lmb_draft_mode_name(segment_drafts.mode), segment_drafts.rows);
    uint64_t seed = sampler_seed(arg_value(argc, argv, "--seed"));
    LmbSampler sampler;
    lmb_sampler_init(&sampler, seed);
    int32_t *expected = NULL;
    size_t expected_count = 0;
    if (expect_ids_text &&
        (parse_ids(expect_ids_text, &expected, &expected_count) ||
         expected_count != wanted_tokens)) {
        fprintf(stderr, "--expect-ids must contain exactly --tokens IDs\n");
        return 2;
    }
    if (lmb_secure_init()) return 1;
    if (model_identity_resolve(tracker, model, model_root_text,
                               tokenizer_root_text, model_root,
                               tokenizer_root)) {
        fprintf(stderr, "cannot resolve a trusted model identity for %s\n",
                model);
        return 1;
    }
    if (lmb_colibri_register_all()) {
        fprintf(stderr, "cannot register the Colibri adapters\n"); return 1;
    }
    ColiEdgeEngineOptions edge_options = {
        .struct_size = sizeof edge_options,
        .model_dir = model_dir,
        .backend_mask = segment_backend_mask,
    };
    if (segment_drafts.mode >= LMB_DRAFT_HEAD)
        edge_options.reserved_u64[0] = LMB_EDGE_OPEN_DRAFT_HEAD;
    const char *edge_limit = getenv("LUMABRI_EDGE_RAM_BYTES");
    if (edge_limit && (parse_u64(edge_limit, &edge_options.memory_limit_bytes) ||
                        !edge_options.memory_limit_bytes)) {
        fprintf(stderr, "invalid accepted Edge memory limit\n"); return 2;
    }
#ifdef _WIN32
    if (lmb_windows_working_set(edge_options.memory_limit_bytes,"LUMABRI_EDGE_RAM_RESERVE_MB")) return 3;
#endif
    lmb_resident_process_guard.process_budget=edge_options.memory_limit_bytes;
    const char *checkpoint_signer=arg_value(argc,argv,"--checkpoint-signer");
    const char *checkpoint_bytes=arg_value(argc,argv,"--model-bytes");
    if (checkpoint_signer || checkpoint_bytes) {
#ifdef _WIN32
        uint8_t signer[32];uint64_t bytes=0;
        if (!checkpoint_signer || !checkpoint_bytes || !model_root_text || !lmb_resident_required() ||
            strlen(checkpoint_signer)!=64 || lmb_unhex(signer,checkpoint_signer,32) ||
            parse_u64(checkpoint_bytes,&bytes) || !bytes ||
            lmb_checkpoint_windows_prepare(model_dir,tracker,model,signer,model_root,bytes)) {
            fprintf(stderr,"[segment-chat] cannot prepare the approved signed checkpoint\n");return 3;
        }
#else
        fprintf(stderr,"--checkpoint-signer and --model-bytes require the native Windows input bridge\n");return 2;
#endif
    }
    if (lmb_resident_required() && segment_backend_mask==LMB_SEG_CAP_CPU) {
        LmbModelShape shape;
        if (!lmb_shape_from_config(model_dir,&shape) && shape.sizing_verified &&
            shape.memory_contract==1 &&
            lmb_memlock_preflight(shape.edge_resident_bytes,"Edge CPU weight payload"))
            return LMB_MEMLOCK_EXIT;
    }
    EngKind chat_kind=chat_checkpoint_kind(model_dir,engine_id);
    if (serve_mode && chat_kind==EK_INVALID) {
        fprintf(stderr,"Checkpoint chat format is not supported\n"); return 2;
    }
    ColiEdgeEngine *edge = NULL;
    /* Never hand an uninitialised buffer to the engine ABI: a failure that
     * writes nothing would otherwise be reported as whatever was on the
     * stack. */
    char error[256] = "";
    if (coli_edge_engine_open(engine_id, &edge_options, &edge,
                              error, sizeof error)) {
        fprintf(stderr, "cannot open Colibri Edge engine: %s\n",
                engine_error(error));
        return 1;
    }
    ColiEdgeCapabilities cap = { .struct_size = sizeof cap };
    if (lmb_resident_seal()) {
        coli_edge_engine_close(edge);
        return 1;
    }
    error[0] = 0;
    if (coli_edge_engine_capabilities(edge, &cap, error, sizeof error)) {
        fprintf(stderr, "cannot read Edge capabilities: %s\n",
                engine_error(error));
        return 1;
    }
    if (!lmb_backend_matches(segment_backend_mask, cap.flags)) {
        fprintf(stderr, "Edge backend does not match the approved CPU policy\n");
        coli_edge_engine_close(edge);
        return 1;
    }
    fprintf(stderr, "[segment-chat] backend policy=%s adapter_mask=0x%llx\n",
            segment_backend_mask ? "cpu" : "auto",
            (unsigned long long)(cap.flags & LMB_EXEC_BACKEND_MASK));
    /* A stateless Edge (e.g. GLM5.3) can leave its context limit to the
     * caller. Zero is not a ban on every prompt. Still enforce the protocol
     * ceiling and negotiate against the actual Segment session limits. */
    uint32_t context_limit = cap.max_context_tokens ? cap.max_context_tokens : LMB_SEG_MAX_CONTEXT;
    if (context_limit > LMB_SEG_MAX_CONTEXT) context_limit = LMB_SEG_MAX_CONTEXT;
    uint32_t context = context_limit < 4096 ? context_limit : 4096;
    uint32_t max_rows = cap.max_batch_rows < 64 ? cap.max_batch_rows : 64;
    uint32_t discovery_timeout_ms = serve_mode ? 2500u : 15000u;
    if (((value = arg_value(argc, argv, "--context")) &&
         lmb_parse_u32(value, 1, context_limit, &context)) ||
        ((value = arg_value(argc, argv, "--max-rows")) &&
         lmb_parse_u32(value, 1, cap.max_batch_rows, &max_rows)) ||
        ((value = arg_value(argc, argv, "--discovery-timeout-ms")) &&
         lmb_parse_u32(value, 250, 60000, &discovery_timeout_ms))) {
        usage(argv[0]); return 2;
    }
    LmbSegQuery query;
    memset(&query, 0, sizeof query);
    snprintf(query.model, sizeof query.model, "%s", model);
    memcpy(query.model_root, model_root, sizeof model_root);
    memcpy(query.tokenizer_root, tokenizer_root, sizeof tokenizer_root);
    query.layer_end = cap.num_layers;
    /* Ask discovery for capability truth, not for the caller's preferred
     * context. Selection below first tries the preference and only then
     * negotiates down to the largest complete executor chain. */
    query.context_tokens = 1;
    query.rows = max_rows;
    query.state_dtype = cap.state_dtype;
    query.state_width = cap.state_width;
    query.required_capabilities = LMB_SEG_CAP_RANGE_NATIVE |
                                  LMB_SEG_CAP_MULTI_SESSION |
                                  segment_backend_mask;
    if(strcmp(cap.state_schema,LMB_V41_SCHEMA))
        query.required_capabilities |= LMB_SEG_CAP_SNAPSHOT;
    snprintf(query.engine_id, sizeof query.engine_id, "%s", cap.engine_id);
    snprintf(query.state_schema, sizeof query.state_schema, "%s", cap.state_schema);
    snprintf(query.numeric_class, sizeof query.numeric_class, "%s", cap.numeric_class);
    uint32_t discovery_refresh_ms = (uint32_t)lmb_env_int(
        "LUMABRI_SEGMENT_DISCOVERY_MS", 250, 50, 3600000);
    LmbSegDiscovery *discovery = lmb_seg_discovery_start(
        tracker, &query, discovery_refresh_ms);
    if (!discovery) { fprintf(stderr, "cannot start Segment discovery\n"); return 1; }
    LmbSegRouteSnapshot snapshot;
    memset(&snapshot, 0, sizeof snapshot);
    int have = 0, fetched = 0;
    uint32_t discovery_attempts = (discovery_timeout_ms + 249u) / 250u;
    for (uint32_t i = 0; i < discovery_attempts && !have; i++) {
        sleep_ms(250);
        have = lmb_seg_discovery_snapshot(discovery, &snapshot);
        if (have > 0) fetched = 1;
        if (have > 0 && !snapshot.complete) have = 0;
    }
    if (!have) {
        fprintf(stderr, "no complete compatible Segment chain after %.2f seconds "
                        "(snapshot=%s, compatible peers=%u, engine=%s, "
                        "schema=%s, numeric=%s, dtype=%u, width=%u, "
                        "layers=0:%u, rows=%u, context=%u)\n",
                (double)discovery_timeout_ms / 1000.0,
                fetched ? "yes" : "no", fetched ? snapshot.count : 0,
                query.engine_id, query.state_schema, query.numeric_class,
                query.state_dtype, query.state_width, query.layer_end,
                query.rows, query.context_tokens);
        lmb_seg_discovery_stop(discovery); return 1;
    }
    RemoteSegment chain[LMB_SEG_ROUTE_MAX];
    size_t chain_count = 0;
    uint32_t requested_context = context;
    if (select_chain(&snapshot, cap.num_layers, context, max_rows,
                     chain, &chain_count)) {
        uint32_t ceiling = context;
        int selected = 0;
        while (ceiling > 1 && !selected) {
            uint32_t next = 0;
            for (uint32_t i = 0; i < snapshot.count; i++) {
                uint32_t available = snapshot.entries[i].advert.max_context;
                if (available < ceiling && available > next) next = available;
            }
            if (!next) break;
            ceiling = next;
            if (!select_chain(&snapshot, cap.num_layers, ceiling, max_rows,
                              chain, &chain_count)) {
                context = ceiling;
                selected = 1;
            }
        }
        if (!selected) {
            fprintf(stderr, "tracker coverage cannot form an "
                            "executor-aligned chain\n");
            lmb_seg_discovery_stop(discovery); return 1;
        }
    }
    for (size_t i = 0; i < chain_count; i++)
        if (chain[i].route.advert.max_context < context)
            context = chain[i].route.advert.max_context;
    if (context < requested_context) {
        fprintf(stderr, "[lumabri] Segment context negotiated to %u tokens "
                        "(requested %u; executor capability)\n",
                context, requested_context);
    }
    route_print(serve_mode ? stderr : stdout,
                serve_mode ? "[segment-route]" : "[lumabri]",
                &snapshot, chain, chain_count);
    if (serve_mode) {
        uint32_t slots = 1;
        const char *slot_text = arg_value(argc, argv, "--sessions");
        if (slot_text && lmb_parse_u32(slot_text, 1, LMB_HOST_MAX_SESSIONS, &slots)) {
            fprintf(stderr, "invalid hosted session capacity\n");
            lmb_seg_discovery_stop(discovery); coli_edge_engine_close(edge); free(expected); return 2;
        }
        int result = segment_serve_loop(edge, &cap, discovery,
                                        model_root, tokenizer_root,
                                        context, max_rows, seed, slots, discovery_timeout_ms,
                                        engine_format_name(chat_kind));
        lmb_seg_discovery_stop(discovery);
        coli_edge_engine_close(edge);
        free(expected);
        return result;
    }

    size_t prompt_count = 0;
    int32_t *prompt_tokens = NULL;
    if (prompt_ids_text && parse_ids(prompt_ids_text, &prompt_tokens,
                                     &prompt_count)) {
        fprintf(stderr, "invalid --prompt-ids list\n");
        lmb_seg_discovery_stop(discovery);
        coli_edge_engine_close(edge);
        free(expected);
        return 2;
    }
    GenerationResult generated;
    int bad = segment_generate(edge, &cap, chain, chain_count,
                               model_root, tokenizer_root,
                               context, max_rows,
                               prompt, prompt ? strlen(prompt) : 0,
                               prompt_tokens, prompt_count, wanted_tokens,
                               temperature, top_p, &sampler, NULL, discovery,
                               &snapshot, 0,
                               NULL, NULL, &generated, error, sizeof error);
    free(prompt_tokens);
    if (bad) {
        fprintf(stderr, "%s\n", error[0] ? error : "Segment generation failed");
        lmb_seg_discovery_stop(discovery);
        coli_edge_engine_close(edge);
        free(expected);
        return 1;
    }
    if (!json_output) {
        printf("%s\n", generated.text);
        printf("[lumabri] token-ids:");
        for (size_t i = 0; i < generated.token_count; i++)
            printf("%s%d", i ? "," : " ", generated.tokens[i]);
        printf("\n");
    }
    if (expected && (generated.token_count != expected_count ||
        memcmp(generated.tokens, expected,
               expected_count * sizeof *expected))) {
        fprintf(stderr, "generated token IDs differ from independent oracle\n");
        generation_result_free(&generated);
        lmb_seg_discovery_stop(discovery);
        coli_edge_engine_close(edge);
        free(expected);
        return 1;
    }
    if (json_output) {
        printf("{\"token_ids\":[");
        for (size_t i = 0; i < generated.token_count; i++)
            printf("%s%d", i ? "," : "", generated.tokens[i]);
        printf("],\"decode_tokens\":%zu,\"decode_seconds\":%.9f,"
               "\"prefill_decode_seconds\":%.9f,"
               "\"bytes\":{\"segment\":%llu},"
               "\"generation_metrics\":{\"version\":1,\"generated_tokens\":%u,"
               "\"decode_steps\":%u,\"prefill_seconds\":%.9f,"
               "\"decode_seconds\":%.9f,\"total_seconds\":%.9f},",
               generated.token_count, generated.decode_seconds,
               generated.elapsed_seconds,
               (unsigned long long)segment_wire_bytes,
               generated.metrics.generated_tokens,generated.metrics.decode_steps,
               generated.metrics.prefill_seconds,generated.metrics.decode_seconds,
               generated.metrics.total_seconds);
        /* Absent when the reply used no draft round (setting off, an older
         * segment in the chain, a one-token reply). */
        if (lmb_draft_metrics_valid(&generated.drafts))
            printf("\"draft_metrics\":{\"version\":1,\"mode\":\"%s\",\"rounds\":%u,"
                   "\"tokens\":%u,\"proposed\":%u,\"accepted\":%u,\"discards\":%u,"
                   "\"head_proposed\":%u,\"head_accepted\":%u,"
                   "\"rounds_per_token\":%.6f},",
                   lmb_draft_mode_name(segment_drafts.mode),
                   generated.drafts.rounds, generated.drafts.tokens,
                   generated.drafts.proposed, generated.drafts.accepted,
                   generated.drafts.discards,
                   generated.head_proposed, generated.head_accepted,
                   lmb_draft_rounds_per_token(&generated.drafts));
        printf("\"stage_observations\":");
        stage_observations_print(stdout, &generated);
        printf("}\n");
    }
    generation_result_free(&generated);
    lmb_seg_discovery_stop(discovery);
    coli_edge_engine_close(edge);
    free(expected);
    return 0;
}

#ifdef _WIN32
int wmain(int argc,wchar_t **wide) {
    if (GetACP()!=CP_UTF8) {
        fprintf(stderr,"Native Edge requires the UTF-8 runtime manifest and Windows 10 version 1903 or newer\n");return 2;
    }
    /* Codec lengths count UTF-8 bytes. CRT text translation would change
     * embedded newlines and turn control-Z into EOF on Windows pipes. */
    if (_setmode(0,_O_BINARY)<0 || _setmode(1,_O_BINARY)<0) return 1;
    char **argv=calloc((size_t)argc+1,sizeof *argv);if (!argv) return 1;
    int rc=1;
    for (int i=0;i<argc;i++) {
        int n=WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,wide[i],-1,NULL,0,NULL,NULL);
        if (!n || !(argv[i]=malloc((size_t)n)) ||
            !WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,wide[i],-1,argv[i],n,NULL,NULL)) goto done;
    }
    rc=segment_chat_main(argc,argv);
 done:
    for (int i=0;i<argc;i++) free(argv[i]);
    free(argv);return rc;
}
#endif
