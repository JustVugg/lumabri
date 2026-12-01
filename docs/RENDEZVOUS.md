# A computer behind a router

A household computer normally has to be reachable by the others: the chat
host connects to each donor. On one LAN that is the usual case. Across the
internet it is not: a donor at home sits behind a router that accepts no
connections from outside, and until now the only ways were a VPN (see the
README) or forwarded ports.

The rendezvous removes that requirement for donors. Only the household owner
must be reachable, on its tracker port.

## How it works

A donor opens a connection itself, to the household's tracker, and keeps it
as a signalling line. When another household program cannot connect to the
donor directly, it asks the tracker; the tracker tells the donor over that
line; the donor opens a second connection to the tracker and joins it to its
own local service; the tracker joins the two. From then on the ordinary
protocol flows through, exactly as on a direct connection.

- It is automatic. A donor always keeps its line; a program tries the direct
  connection first and the rendezvous when that fails, and remembers which
  addresses needed it. A household on one LAN never uses it.
- It covers every connection to a donor's household ports with one
  mechanism: the request and approval, the Segment's data, speed probes.
- The tracker carries bytes it cannot read. Encryption and the check of the
  donor's pinned identity run between the two ends, through the rendezvous,
  as they do on a direct connection.

The wire format is in `src/protocol/lumabri_rendezvous_wire.h`.

## Using it

On the owner, reachable from the internet (a public address, or the tracker
port forwarded by its router), start with its public address:

```sh
LUMABRI_ADVERTISE=203.0.113.10 ./lumabri start
./lumabri pair
```

On the other computer, anywhere:

```sh
./lumabri join --code XXXX-XXXX 203.0.113.10:47300
./lumabri start
```

Nothing else is configured on the second computer or its router. The owner's
firewall must admit its household ports (the tracker port and the fifteen
after it).

## What it does not do

- **It does not authenticate the rendezvous itself.** Whoever can reach the
  tracker's port can ask for a connection to a donor's household ports, as
  they could if those ports were forwarded. Every service behind them
  authenticates its peer and refuses strangers. Someone who reaches the
  tracker can also claim a donor's address before the donor does; connections
  then fail their identity check, and the donor is unreachable until the
  impostor's line ends. A live line cannot be taken over.
- **Two donors with the same private address and overlapping ports** cannot
  both register (two homes that both use `192.168.1.10`, same port base). The
  second is refused; give it another `LUMABRI_HOME_PORT_BASE`.
- **It does not make the owner reachable.** If no computer of the household
  can be reached from outside, a VPN is still needed.
- **It adds the tracker's hop.** When the chat host is the owner, as usual,
  that hop is on the same computer and costs nothing. Measured between a
  server and a home computer 55 ms away: 60 ms a round trip through the
  rendezvous, 8 KB each way.
- Windows donors do not keep a line yet: the agent starts from the POSIX
  launcher only.

## Tested

`make test-rendezvous`: a service on this computer's loopback, a donor that
names an address nothing answers at, and a program connecting to that
address. It must reach the service through the tracker, only on the ports the
donor named, again after the tracker restarts, and be refused once the donor
is gone; a second donor may not claim a live address.

On real computers: a household owner on a server with a public address and a
laptop behind a home router, no VPN and no tunnel. The laptop was paired over
the internet, received the owner's request and showed it for approval, loaded
all sixteen layers of OLMoE (fetching the weights from the owner), and
answered the owner's chat correctly. Every connection to the laptop went
through the rendezvous.
