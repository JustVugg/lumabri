/* The rendezvous at the tracker and at a donor (the wire format and its
 * purpose: src/protocol/lumabri_rendezvous_wire.h; the connecting side:
 * lmb_connect_ms_io in lumabri_proto.h).
 *
 * The tracker carries the bytes and never reads them. A rendezvous connection
 * is not authenticated by the tracker: what it gives is the reach a forwarded
 * port would give, to the donor's own household ports only, and every service
 * behind those ports authenticates its peer itself, as it does on a LAN. */
#ifndef LUMABRI_RENDEZVOUS_H
#define LUMABRI_RENDEZVOUS_H

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lumabri_proto.h"

/* ---- both ends: one stream joined to another -------------------------- */

typedef struct { LmbSocket from, to; } LmbRvPipe;

static LMB_MAYBE_UNUSED void *lmb_rv_pump(void *opaque) {
    LmbRvPipe *pipe = (LmbRvPipe *)opaque;
    uint8_t *block = (uint8_t *)malloc(65536);
    for (;;) {
        ptrdiff_t got = block ? lmb_socket_receive(pipe->from, block, 65536) : -1;
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0 || lmb_write_full(pipe->to, block, (size_t)got)) break;
    }
    free(block);
    /* The other direction ends when its reader sees this. */
    lmb_socket_half_close(pipe->to);
    return NULL;
}

/* Carries bytes both ways until both directions have ended, then closes both. */
static LMB_MAYBE_UNUSED void lmb_rv_join(LmbSocket a, LmbSocket b) {
    /* A conversation may be silent for as long as its user is. */
    (void)lmb_socket_timeout(a, 0); (void)lmb_socket_timeout(b, 0);
    (void)lmb_socket_nodelay(a); (void)lmb_socket_nodelay(b);
    LmbRvPipe forward = {a, b}, back = {b, a};
    pthread_t thread;
    if (!pthread_create(&thread, NULL, lmb_rv_pump, &forward)) {
        (void)lmb_rv_pump(&back);
        pthread_join(thread, NULL);
    }
    lmb_socket_close(a); lmb_socket_close(b);
}

static LMB_MAYBE_UNUSED int lmb_rv_write_line(LmbSocket fd, const char *text) {
    return lmb_write_full(fd, text, strlen(text));
}

/* ---- the tracker ------------------------------------------------------- */
#ifdef LMB_RENDEZVOUS_TRACKER

#define LMB_RV_DONORS 64
#define LMB_RV_WAITING 64

typedef struct {
    int used; char ip[64]; unsigned low, high;
    LmbSocket line; pthread_mutex_t write_lock;
} LmbRvDonor;

typedef struct {
    int used, answered; char id[33]; LmbSocket other;
} LmbRvWaiting;

static pthread_mutex_t lmb_rv_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t lmb_rv_answer = PTHREAD_COND_INITIALIZER;
static LmbRvDonor lmb_rv_donors[LMB_RV_DONORS];
static LmbRvWaiting lmb_rv_waiting[LMB_RV_WAITING];

static int lmb_rv_ip_ok(const char *ip) {
    size_t length = strlen(ip);
    if (!length || length >= 64) return 0;
    for (const char *c = ip; *c; c++)
        if (!((*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'f') || (*c >= 'A' && *c <= 'F') ||
              *c == '.' || *c == ':' || *c == '[' || *c == ']')) return 0;
    return 1;
}

/* A donor's signalling line: registered until it closes. */
static void lmb_rv_serve_listen(LmbSocket fd) {
    char line[LMB_RV_LINE], ip[64]; unsigned low = 0, high = 0;
    if (lmb_rv_read_line(fd, line, sizeof line, 5000) || sscanf(line, "%63s %u %u", ip, &low, &high) != 3 ||
        !lmb_rv_ip_ok(ip) || low < 1024 || high > 65535 || high < low || high - low >= LMB_RV_PORTS) {
        lmb_socket_close(fd); return;
    }
    LmbRvDonor *donor = NULL;
    pthread_mutex_lock(&lmb_rv_lock);
    int taken = 0;
    for (int i = 0; i < LMB_RV_DONORS; i++)   /* one live line per address and port */
        if (lmb_rv_donors[i].used && !strcmp(lmb_rv_donors[i].ip, ip) &&
            low <= lmb_rv_donors[i].high && lmb_rv_donors[i].low <= high) taken = 1;
    for (int i = 0; !taken && i < LMB_RV_DONORS && !donor; i++)
        if (!lmb_rv_donors[i].used) {
            donor = &lmb_rv_donors[i];
            memset(donor, 0, sizeof *donor);
            donor->used = 1; donor->low = low; donor->high = high; donor->line = fd;
            snprintf(donor->ip, sizeof donor->ip, "%s", ip);
            pthread_mutex_init(&donor->write_lock, NULL);
        }
    pthread_mutex_unlock(&lmb_rv_lock);
    if (!donor) { (void)lmb_rv_write_line(fd, "E\n"); lmb_socket_close(fd); return; }
    fprintf(stderr, "[tracker] rendezvous: %s ports %u-%u reachable through this tracker\n", ip, low, high);
    (void)lmb_socket_timeout(fd, 20000);
    for (;;) {
        int ready = lmb_socket_wait(fd, 0, 15000);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) break;
        if (ready) {   /* the donor says nothing on this line: readable is its end */
            char byte; ptrdiff_t got = lmb_socket_receive(fd, &byte, 1);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) break;
            continue;
        }
        pthread_mutex_lock(&donor->write_lock);
        int failed = lmb_rv_write_line(fd, "K\n");
        pthread_mutex_unlock(&donor->write_lock);
        if (failed) break;
    }
    pthread_mutex_lock(&lmb_rv_lock);
    /* A connection being announced holds the write lock: wait for it. */
    pthread_mutex_lock(&donor->write_lock); pthread_mutex_unlock(&donor->write_lock);
    pthread_mutex_destroy(&donor->write_lock);
    donor->used = 0;
    pthread_mutex_unlock(&lmb_rv_lock);
    fprintf(stderr, "[tracker] rendezvous: %s ports %u-%u gone\n", ip, low, high);
    lmb_socket_close(fd);
}

/* Someone asks for a donor: announce it on the donor's line, wait for the
 * donor's own connection, join the two. */
static void lmb_rv_serve_connect(LmbSocket fd) {
    char line[LMB_RV_LINE], ip[64] = ""; unsigned port = 0;
    if (lmb_rv_read_line(fd, line, sizeof line, 5000)) { lmb_socket_close(fd); return; }
    char *colon = strrchr(line, ':');
    if (colon && colon != line && (size_t)(colon - line) < sizeof ip) {
        memcpy(ip, line, (size_t)(colon - line)); ip[colon - line] = 0;
        port = (unsigned)strtoul(colon + 1, NULL, 10);
    }
    uint8_t random[16]; char id[33];
    lmb_random(random, sizeof random); lmb_hex(id, random, sizeof random);
    LmbRvWaiting *waiting = NULL; int announced = 0;
    pthread_mutex_lock(&lmb_rv_lock);
    for (int i = 0; i < LMB_RV_WAITING && !waiting; i++)
        if (!lmb_rv_waiting[i].used) {
            waiting = &lmb_rv_waiting[i];
            memset(waiting, 0, sizeof *waiting);
            waiting->used = 1; waiting->other = LMB_INVALID_SOCKET;
            snprintf(waiting->id, sizeof waiting->id, "%s", id);
        }
    for (int i = 0; waiting && lmb_rv_ip_ok(ip) && i < LMB_RV_DONORS && !announced; i++) {
        LmbRvDonor *donor = &lmb_rv_donors[i];
        if (!donor->used || strcmp(donor->ip, ip) || port < donor->low || port > donor->high) continue;
        char order[LMB_RV_LINE];
        snprintf(order, sizeof order, "D %s %u\n", id, port);
        pthread_mutex_lock(&donor->write_lock);
        announced = !lmb_rv_write_line(donor->line, order);
        pthread_mutex_unlock(&donor->write_lock);
    }
    LmbSocket other = LMB_INVALID_SOCKET;
    if (announced) {
        struct timespec until; clock_gettime(CLOCK_REALTIME, &until); until.tv_sec += 8;
        while (!waiting->answered)
            if (pthread_cond_timedwait(&lmb_rv_answer, &lmb_rv_lock, &until)) break;
        if (waiting->answered) other = waiting->other;
    }
    if (waiting) waiting->used = 0;   /* an answer after this finds no one and is closed */
    pthread_mutex_unlock(&lmb_rv_lock);
    if (other == LMB_INVALID_SOCKET) { (void)lmb_rv_write_line(fd, "E\n"); lmb_socket_close(fd); return; }
    if (lmb_rv_write_line(fd, "OK\n")) { lmb_socket_close(fd); lmb_socket_close(other); return; }
    lmb_rv_join(fd, other);
}

/* The donor's own connection for an announced one. */
static void lmb_rv_serve_accept(LmbSocket fd) {
    char line[LMB_RV_LINE];
    if (lmb_rv_read_line(fd, line, sizeof line, 5000)) { lmb_socket_close(fd); return; }
    int taken = 0;
    pthread_mutex_lock(&lmb_rv_lock);
    for (int i = 0; i < LMB_RV_WAITING && !taken; i++)
        if (lmb_rv_waiting[i].used && !lmb_rv_waiting[i].answered && !strcmp(lmb_rv_waiting[i].id, line)) {
            lmb_rv_waiting[i].other = fd; lmb_rv_waiting[i].answered = 1; taken = 1;
        }
    if (taken) pthread_cond_broadcast(&lmb_rv_answer);
    pthread_mutex_unlock(&lmb_rv_lock);
    if (!taken) lmb_socket_close(fd);   /* else the asking thread owns it now */
}

/* A fresh connection to the tracker: 0 when it is an ordinary one (nothing
 * was taken from it), 1 when it was a rendezvous and has been dealt with. */
static int lmb_rv_serve(LmbSocket fd) {
    char first[LMB_RV_PREAMBLE];
    uint64_t until = lmb_socket_now_ms() + 3000;
    for (;;) {
        uint64_t now = lmb_socket_now_ms();
        if (now >= until) return 0;
        int ready = lmb_socket_wait(fd, 0, (int)(until - now));
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) return 0;
        ptrdiff_t seen = lmb_socket_peek(fd, first, sizeof first);
        if (seen < 0 && errno == EINTR) continue;
        if (seen <= 0) return 0;
        if (memcmp(first, LMB_RV_LISTEN, (size_t)seen < 5 ? (size_t)seen : 5)) return 0;
        if (seen == (ptrdiff_t)sizeof first) break;
        struct timespec nap = {0, 5000000}; nanosleep(&nap, NULL);   /* the rest is on its way */
    }
    void (*serve)(LmbSocket) = !memcmp(first, LMB_RV_LISTEN, sizeof first) ? lmb_rv_serve_listen :
                               !memcmp(first, LMB_RV_CONNECT, sizeof first) ? lmb_rv_serve_connect :
                               !memcmp(first, LMB_RV_ACCEPT, sizeof first) ? lmb_rv_serve_accept : NULL;
    if (!serve) return 0;
    if (lmb_socket_read_full(fd, first, sizeof first)) { lmb_socket_close(fd); return 1; }
    serve(fd);
    return 1;
}

#endif /* LMB_RENDEZVOUS_TRACKER */

/* ---- the donor --------------------------------------------------------- */
#ifdef LMB_RENDEZVOUS_DONOR

typedef struct {
    char tracker[64], ip[64]; unsigned low, high;
} LmbRvAgent;

typedef struct { LmbRvAgent agent; char id[33]; unsigned port; } LmbRvDial;

static void *lmb_rv_agent_dial(void *opaque) {
    LmbRvDial *dial = (LmbRvDial *)opaque;
    char line[LMB_RV_LINE], local[32];
    snprintf(local, sizeof local, "127.0.0.1:%u", dial->port);
    int length = snprintf(line, sizeof line, "%s%s\n", LMB_RV_ACCEPT, dial->id);
    /* The local service first: a port nothing listens on is not announced as reachable. */
    LmbSocket service = lmb_connect_raw(local, 3000, 30000);
    LmbSocket out = service == LMB_INVALID_SOCKET ? LMB_INVALID_SOCKET : lmb_connect_raw(dial->agent.tracker, 5000, 30000);
    if (out != LMB_INVALID_SOCKET && length > 0 && !lmb_write_full(out, line, (size_t)length)) lmb_rv_join(out, service);
    else {
        if (out != LMB_INVALID_SOCKET) lmb_socket_close(out);
        if (service != LMB_INVALID_SOCKET) lmb_socket_close(service);
    }
    free(dial);
    return NULL;
}

/* Keeps this donor's signalling line to the tracker, for as long as the
 * process lives: a line that ends is opened again. */
static void *lmb_rv_agent_main(void *opaque) {
    LmbRvAgent *agent = (LmbRvAgent *)opaque;
    for (;;) {
        char line[LMB_RV_LINE];
        int length = snprintf(line, sizeof line, "%s%s %u %u\n", LMB_RV_LISTEN, agent->ip, agent->low, agent->high);
        LmbSocket fd = lmb_connect_raw(agent->tracker, 5000, 60000);
        if (fd != LMB_INVALID_SOCKET && length > 0 && !lmb_write_full(fd, line, (size_t)length)) {
            /* The tracker writes every 15 seconds: a longer silence is a dead line. */
            while (!lmb_rv_read_line(fd, line, sizeof line, 45000)) {
                LmbRvDial *dial = (LmbRvDial *)calloc(1, sizeof *dial);
                if (line[0] != 'D' || !dial || sscanf(line, "D %32s %u", dial->id, &dial->port) != 2 ||
                    dial->port < agent->low || dial->port > agent->high) {
                    free(dial);
                    if (line[0] == 'E') break;   /* the tracker refused this address */
                    continue;
                }
                dial->agent = *agent;
                pthread_t thread;
                if (pthread_create(&thread, NULL, lmb_rv_agent_dial, dial)) free(dial);
                else pthread_detach(thread);
            }
        }
        if (fd != LMB_INVALID_SOCKET) lmb_socket_close(fd);
        struct timespec nap = {3, 0}; nanosleep(&nap, NULL);
    }
    return NULL;
}

/* Starts the donor's side for its household ports. 0 when the thread runs. */
static LMB_MAYBE_UNUSED int lmb_rv_agent_start(const char *tracker, const char *ip, unsigned low, unsigned high) {
    LmbRvAgent *agent = (LmbRvAgent *)calloc(1, sizeof *agent);
    if (!agent || !tracker || !ip || strlen(tracker) >= sizeof agent->tracker || strlen(ip) >= sizeof agent->ip ||
        high < low || high - low >= LMB_RV_PORTS) { free(agent); return -1; }
    snprintf(agent->tracker, sizeof agent->tracker, "%s", tracker);
    snprintf(agent->ip, sizeof agent->ip, "%s", ip);
    agent->low = low; agent->high = high;
    pthread_t thread;
    if (pthread_create(&thread, NULL, lmb_rv_agent_main, agent)) { free(agent); return -1; }
    pthread_detach(thread);
    return 0;
}

#endif /* LMB_RENDEZVOUS_DONOR */

#endif
