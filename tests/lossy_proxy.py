#!/usr/bin/env python3
"""Unreliable-network emulator for testing ./reliable.

Peer A runs `reliable PA localhost:P1`, peer B runs `reliable PB localhost:P2`.
The proxy listens on P1 (talks to A) and P2 (talks to B) and forwards
datagrams between them, randomly dropping, duplicating, delaying
(reordering), bit-flipping, truncating and padding them.
"""
import argparse
import heapq
import random
import select
import signal
import socket
import sys
import time

ap = argparse.ArgumentParser()
ap.add_argument("p1", type=int)
ap.add_argument("a_port", type=int)
ap.add_argument("p2", type=int)
ap.add_argument("b_port", type=int)
ap.add_argument("--drop", type=float, default=0)
ap.add_argument("--dup", type=float, default=0)
ap.add_argument("--reorder", type=float, default=0, help="prob. of extra delay")
ap.add_argument("--delay-ms", type=float, default=100, help="max extra delay")
ap.add_argument("--corrupt", type=float, default=0, help="prob. of 1-bit flip")
ap.add_argument("--trunc", type=float, default=0)
ap.add_argument("--pad", type=float, default=0)
ap.add_argument("--seed", type=int, default=None)
args = ap.parse_args()

rng = random.Random(args.seed)
signal.signal(signal.SIGTERM, lambda *_: (_ for _ in ()).throw(KeyboardInterrupt))
host = "127.0.0.1"
s1 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s1.bind((host, args.p1))
s2 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s2.bind((host, args.p2))
route = {s1: (s2, (host, args.b_port)), s2: (s1, (host, args.a_port))}

queue = []  # (due time, counter, socket, addr, data)
counter = 0
stats = dict(fwd=0, drop=0, dup=0, reorder=0, corrupt=0, trunc=0, pad=0)


def mangle(data):
    data = bytearray(data)
    if rng.random() < args.corrupt:
        bit = rng.randrange(len(data) * 8)
        data[bit // 8] ^= 1 << (bit % 8)
        stats["corrupt"] += 1
    if len(data) > 1 and rng.random() < args.trunc:
        data = data[: rng.randrange(1, len(data))]
        stats["trunc"] += 1
    if rng.random() < args.pad:
        data += bytes(rng.randrange(256) for _ in range(rng.randrange(1, 20)))
        stats["pad"] += 1
    return bytes(data)


def schedule(out, addr, data):
    global counter
    delay = 0.0
    if rng.random() < args.reorder:
        delay = rng.uniform(0, args.delay_ms) / 1000
        stats["reorder"] += 1
    counter += 1
    heapq.heappush(queue, (time.monotonic() + delay, counter, out, addr, data))


try:
    while True:
        timeout = None
        if queue:
            timeout = max(0, queue[0][0] - time.monotonic())
        ready, _, _ = select.select([s1, s2], [], [], timeout)
        for sock in ready:
            try:
                data = sock.recv(2048)
            except OSError:
                continue  # ICMP unreachable from a peer that exited
            out, addr = route[sock]
            if rng.random() < args.drop:
                stats["drop"] += 1
                continue
            copies = 2 if rng.random() < args.dup else 1
            stats["dup"] += copies - 1
            for _ in range(copies):
                schedule(out, addr, mangle(data))
        now = time.monotonic()
        while queue and queue[0][0] <= now:
            _, _, out, addr, data = heapq.heappop(queue)
            try:
                out.sendto(data, addr)
                stats["fwd"] += 1
            except OSError:
                pass
except KeyboardInterrupt:
    pass
finally:
    print("proxy stats:", stats, file=sys.stderr)
