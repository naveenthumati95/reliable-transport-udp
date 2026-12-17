# Design notes

How the protocol in [`src/reliable.c`](../src/reliable.c) works and why. For
build and usage instructions see the [README](../README.md).

## Packets
- Ack packets are 8 bytes. Data packets are 12 bytes of header plus 0–500
  bytes of payload. A Data packet with no payload (`len == 12`) means EOF.
- `len`, `ackno` and `seqno` are sent in network byte order. The checksum is
  `cksum()` computed over `len` bytes with the `cksum` field set to 0.
- A received packet is dropped without any reply if any of these is true
  (`pkt_ok`):
  - fewer than 8 bytes arrived;
  - the `len` field is larger than the number of bytes received (the packet
    was truncated);
  - `len` is larger than 512, or is between 9 and 11;
  - the checksum does not match.

  Padded packets are fine, because only `len` bytes are used.
- **Known gap:** a single flipped bit is always caught as long as the checksum
  covers the same bytes, but a flip *in the `len` field* also changes how many
  bytes are covered. If it shortens `len` and the bytes that fall outside
  happen to cancel the change, the packet passes. Example: the 20-byte packet
  `ffed 0014 00000001 00000001 00000000 fffb0000` still validates when `len`
  is flipped from 20 to 16, and its last 4 payload bytes are lost. Rejecting
  every packet with extra bytes would catch this, but would break the
  requirement to accept padded packets. A real fix needs a different packet
  format, for example a separate header checksum.

## Sender (`rel_read`, `rel_timer`)
- Sequence numbers count packets and start at 1. `snd_una` is the oldest
  unacknowledged packet and `snd_nxt` is the next number to assign. A new
  packet may be sent only while `snd_nxt - snd_una < window`.
- Each unacknowledged packet is kept in a ring buffer slot
  (`sbuf[seqno % window]`) together with the time it was last sent.
- `rel_timer` (called every timeout/5 ms) retransmits **only** the packets
  whose own timer has expired, and then restarts that packet's timer.
- Retransmission is unlimited while the other side is alive. The oldest
  unacknowledged packet can be resent `MAX_SILENT` (20) times in a row with
  no valid packet received from the peer. If that happens, the peer is
  assumed gone and the connection is destroyed. During flow control the
  receiver still re-acks old packets, which resets the count, so a slow
  receiver is never mistaken for a dead one.
- Nagle-style batching (described in `lib/rlib.h`): at most one Data packet
  shorter than 500 bytes may be unacknowledged at a time. Input that arrives
  meanwhile collects in `pend[]` until it fills a packet or the short packet
  is acknowledged. Typed lines are still sent immediately, because nothing
  is outstanding then.
- The library stops polling stdin after calling `rel_read` and resumes only
  once `conn_input` is called again. So when the window is full,
  `rel_read` simply returns, and `rel_recvpkt` calls `rel_read` again when
  an ack opens the window.

## Receiver (`rel_recvpkt`, `rel_output`)
- `rcv_nxt` is the next sequence number expected. It is also the cumulative
  `ackno` sent back.
- Packets with `rcv_nxt <= seqno < rcv_nxt + window` are stored in
  `rbuf[seqno % window]`, even if they arrive out of order. The receive
  window equals the send window equals `-w`.
- `deliver()` passes in-order packets to `conn_output` while there is room
  (`conn_bufspace`). `rcv_nxt` advances only for delivered data, so data
  that doesn't fit stays unacknowledged, which is the flow control. When
  output drains the library calls `rel_output`, which delivers more and acks.
- Every Data packet received, including duplicates and packets outside the
  window, triggers an ack. This way a lost ack is repaired by the sender's
  retransmission.
- Every packet carries an `ackno`, so acks also ride along on Data packets in
  both directions.

## Connection teardown
The connection is finished when all of these hold (`check_done`):
1. the peer's EOF has been received and passed on with `conn_output(c, NULL, 0)`;
2. `conn_input` returned -1, and our own EOF packet has been sent;
3. every packet we sent has been acknowledged.

The connection then lingers for 2×MSL, taken as 2×timeout, before
`rel_destroy`. During the linger it keeps re-acking anything the peer
retransmits, for example the peer's EOF if our last ack was lost. Every
packet received during the linger restarts it. Both sides linger.

## Where each behaviour lives

| Behaviour | Where |
|---|---|
| a. first seqno is 1 | `rel_create` sets `snd_nxt = rcv_nxt = 1` |
| b. acks + retransmit lost or corrupt packets | `handle_ack`, `rel_timer` |
| c. detect errors and bad header length | `pkt_ok` |
| d. cumulative acks | `ackno = rcv_nxt` in `send_ack` / `send_slot` |
| e. window > 1 from `-w` | `cc->window` → `sbuf`/`rbuf` rings |
| f. in-order output despite reordering, RWS = SWS | `rbuf` + `deliver` |
| g. timeout from `-t` | `cc->timeout`, per-packet timers |
| h. retry ≥ 5 times | unlimited while the peer responds, `MAX_SILENT` = 20 |
| i. proper close | `check_done` + linger in `rel_timer` |
| debug only on stderr | the library's `-d`, plus `fprintf(stderr, …)` |
