# Reliable Transport over UDP

A sliding-window transport protocol in C that delivers a byte stream intact and
in order over UDP, even when the network drops, duplicates, reorders, corrupts,
truncates or pads packets.

Two peers connect their stdin and stdout through the protocol, so it behaves
like a small, reliable, bidirectional `netcat`.

## Features

- **Sliding window** of configurable size, with equal send and receive windows
- **Per-packet retransmission timers**, so only packets that time out are resent
- **Cumulative acks**, piggybacked on data in both directions
- **Out-of-order buffering** at the receiver
- **Corruption checks** using the 16-bit Internet checksum and length validation
- **Flow control**: data the receiver has no room for is left unacknowledged
- **Nagle-style batching** of small writes
- **Clean shutdown**: EOF in each direction, then a 2 × timeout linger in case
  the last ack is lost
- **Dead-peer detection** after 20 unanswered retransmissions

## Quick start

Needs a C compiler and `make`, on Linux or macOS.

```sh
make

# Terminal 1: listen on UDP port 6666, talk to port 5555
./build/reliable -w 5 6666 localhost:5555

# Terminal 2: the other way round
./build/reliable -w 5 5555 localhost:6666
```

Once both are running, type in either terminal and the text appears in the
other. Press Ctrl-D in both to close the connection. A peer that sends data
before the other side has started will exit, because the port is unreachable.

To send a file, start the receiver first:

```sh
./build/reliable -w 32 5555 localhost:6666 > received.bin

# In another terminal
./build/reliable -w 32 6666 localhost:5555 < original.bin
```

The receiver's own input is still open, so press Ctrl-D there to finish.

| Option | Meaning | Default |
|---|---|---|
| `-w N` | Window size, in packets | 1 (stop-and-wait) |
| `-t MS` | Retransmission timeout, in milliseconds | 2000 |
| `-d` | Print every packet sent and received to stderr | off |

## How it works

```mermaid
flowchart LR
    in[stdin] -->|rel_read| sbuf[Send window<br/>per-packet timers]
    sbuf -->|data + ackno| net((UDP))
    net -->|rel_recvpkt<br/>validate| rbuf[Receive window<br/>reorder buffer]
    rbuf -->|deliver, in order| out[stdout]
    rbuf -.->|cumulative ack| net
    net -.->|ack opens window| sbuf
    timer[rel_timer] -.->|resend expired| sbuf
```

Each peer runs both halves. There are two packet types, told apart by length:

```
 0        2        4                 8                 12            up to 512
 +--------+--------+-----------------+-----------------+---------------------+
 | cksum  |  len   |      ackno      |      seqno      |  payload (0–500 B)  |
 +--------+--------+-----------------+-----------------+---------------------+
 |<------- Ack packet (8 B) -------->|
 |<------------------------- Data packet (12–512 B) ------------------------>|
```

A data packet with no payload marks the end of the stream. See
[docs/DESIGN.md](docs/DESIGN.md) for the sender, receiver, flow control and
teardown logic.

## Testing

```sh
make test                                   # all 24 cases, about 4 minutes
ONLY='drop|reorder' tests/run.sh            # only the cases matching a regex
make asan && tests/run.sh build/reliable-asan   # with AddressSanitizer + UBSan
```

The tests need Bash and Python 3. Each one runs two real processes, sends random
data through them, and checks that every byte arrives and that both sides exit
on their own. The lossy cases go through
[`tests/lossy_proxy.py`](tests/lossy_proxy.py), a UDP proxy that injects faults:

| Case | Injected faults (per packet) | Data | Window |
|---|---|---|---|
| `drop20` | 20% dropped | 300 KB | 8 |
| `dup30` | 30% duplicated | 300 KB | 8 |
| `reorder50` | 50% delayed by up to 150 ms | 300 KB | 8 |
| `bitflip20` | 20% with one flipped bit | 300 KB | 8 |
| `trunc-pad20` | 10% truncated, 10% padded | 300 KB | 8 |
| `everything-w1` | all of the above combined | 64 KB | 1 |
| `everything-w16` | all of the above combined | 2 MB | 16 |
| `heavy-drop40` | 40% dropped | 64 KB | 4 |

The other 16 cases use a clean network and cover packet-size boundaries,
stop-and-wait, large windows and transfers in both directions.

## Project layout

```
src/reliable.c         the protocol implementation
lib/rlib.c, rlib.h     provided event loop and socket library (unmodified)
tests/run.sh           end-to-end test suite
tests/lossy_proxy.py   fault-injecting UDP proxy
docs/DESIGN.md         design notes
```

## Limitations

- No congestion control and no round-trip estimation: the timeout is fixed.
- Sequence numbers do not wrap around.
- Peer-to-peer mode only. The library's multi-client server mode is not
  implemented.
- A bit flip in the length field can, in rare cases, pass the checksum. See the
  [design notes](docs/DESIGN.md#packets) for an example.

## Credits

Built as a team project by Group 26 for CS3104L (Networks Lab) at IIT Guwahati,
July–November 2026.

The protocol and tests were written in October 2026 in the team's private
repository. This is a cleaned-up copy, so its commit history starts later.

<!-- TODO: add the remaining group members, and who did what. -->
- Rahul Sannapureddy ([@RahulSannapureddy](https://github.com/RahulSannapureddy))
- Naveen Thumati

The assignment is adapted from a Stanford CS 144 lab. `lib/rlib.c` and
`lib/rlib.h` were provided with it and are not our work; everything the team
wrote is in `src/`, `tests/` and `docs/`.
