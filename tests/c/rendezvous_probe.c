/* The two ends of a rendezvous, for tests/integration/rendezvous_test.py:
 *   rendezvous-probe agent TRACKER IP LOW HIGH     a donor's signalling line, until killed
 *   rendezvous-probe connect ADDR TEXT [TIMES]     connect as any household program does,
 *                                                  send TEXT, print what comes back and
 *                                                  how long the connection took
 */
#define LMB_RENDEZVOUS_DONOR
#include "src/runtime/lumabri_rendezvous.h"

int main(int argc, char **argv) {
    if (argc == 6 && !strcmp(argv[1], "agent")) {
        if (lmb_rv_agent_start(argv[2], argv[3], (unsigned)atoi(argv[4]), (unsigned)atoi(argv[5]))) return 1;
        puts("agent started"); fflush(stdout);
        for (;;) { struct timespec nap = {3600, 0}; nanosleep(&nap, NULL); }
    }
    if (argc >= 4 && !strcmp(argv[1], "connect")) {
        int times = argc > 4 ? atoi(argv[4]) : 1, failed = 0;
        for (int i = 0; i < times; i++) {
            uint64_t began = lmb_socket_now_ms();
            LmbSocket fd = lmb_connect_ms_io(argv[2], 1000, 5000);
            unsigned took = (unsigned)(lmb_socket_now_ms() - began);
            if (fd == LMB_INVALID_SOCKET) { printf("refused after %u ms: %s\n", took, lmb_connect_why()); failed = 1; continue; }
            char back[256] = ""; size_t length = strlen(argv[3]);
            if (length >= sizeof back || lmb_write_full(fd, argv[3], length) || lmb_socket_read_full(fd, back, length)) {
                printf("connected in %u ms, no echo\n", took); failed = 1;
            } else printf("connected in %u ms, echo %s\n", took, back);
            lmb_close(fd);
        }
        return failed;
    }
    fprintf(stderr, "usage: %s agent TRACKER IP LOW HIGH | connect ADDR TEXT [TIMES]\n", argv[0]);
    return 2;
}
