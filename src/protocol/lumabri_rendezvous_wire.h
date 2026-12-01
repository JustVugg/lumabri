/* Reaching a household computer that cannot be reached: the rendezvous.
 *
 * A donor behind a home router accepts no connections from outside. It opens
 * one itself, to the household's tracker, and keeps it as a signalling line.
 * Whoever cannot connect to the donor directly asks the tracker instead; the
 * tracker tells the donor, the donor opens a second connection to the tracker
 * and joins it to its own local service, and the tracker joins the two. What
 * flows through is the ordinary protocol, encrypted between the two ends and
 * checked against the donor's pinned identity as on a direct connection: the
 * tracker carries bytes it cannot read.
 *
 * Each of the three connections starts with eight bytes in the clear, before
 * anything else, then one text line:
 *
 *   LMBRVL1\n  IP LOW HIGH\n   the donor's signalling line: connections to
 *                               IP, ports LOW to HIGH, come to me. The
 *                               tracker then writes "D ID PORT\n" for each
 *                               one and "K\n" while idle.
 *   LMBRVC1\n  IP:PORT\n       connect me to that address. The tracker
 *                               answers "OK\n" and the stream follows, or
 *                               "E\n".
 *   LMBRVA1\n  ID\n            the donor's answer to "D ID PORT": this
 *                               connection is the other half.
 */
#ifndef LUMABRI_RENDEZVOUS_WIRE_H
#define LUMABRI_RENDEZVOUS_WIRE_H

#define LMB_RV_PREAMBLE 8
#define LMB_RV_LISTEN "LMBRVL1\n"
#define LMB_RV_CONNECT "LMBRVC1\n"
#define LMB_RV_ACCEPT "LMBRVA1\n"
#define LMB_RV_LINE 96
#define LMB_RV_PORTS 64   /* the widest port range one donor may claim */

#endif
