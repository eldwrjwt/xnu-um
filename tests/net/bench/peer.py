#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Throughput / latency peer for the UMNet guest benchmark (tests/net/bench/README in STATUS: drivers/UMNet/STATUS.md).

Runs ONLY inside its own throwaway container on docker's default bridge with no published port (`docker run` without
-p): nothing listens on the host. The guest reaches it outbound through the slirp NAT (10.0.2.15 -> 172.17.0.x).
  tcp 5001  sink:   reads until EOF, prints "sink <bytes> <seconds> <MB/s>"
  tcp 5002  source: sends N bytes (N = first line the client sends, default 256 MiB), then closes
  udp 5003  echo:   for request/response latency (the guest's nc / a tiny loop)
  tcp 5004  http:   GET /<N> returns N bytes; PUT/POST reads the body and prints "http-put <bytes> <seconds> <MB/s>"
                    (a real client's numbers: curl -o /dev/null http://PEER:5004/N, curl -T FILE http://PEER:5004/)
"""
import socket
import sys
import threading
import time

BUF = bytes(256 * 1024)


def sink(c):
    n, t0 = 0, time.monotonic()
    while True:
        b = c.recv(1 << 20)
        if not b:
            break
        n += len(b)
    dt = time.monotonic() - t0
    print(f"sink {n} {dt:.3f} {n / dt / 1e6 if dt else 0:.1f}", flush=True)
    c.close()


def source(c):
    c.settimeout(5)
    try:
        line = c.recv(64).split(b"\n")[0].strip()
        n = int(line) if line else 256 << 20
    except (ValueError, OSError):
        n = 256 << 20
    c.settimeout(None)
    t0, left = time.monotonic(), n
    while left > 0:
        k = c.send(BUF[:min(left, len(BUF))])
        left -= k
    c.shutdown(socket.SHUT_WR)
    dt = time.monotonic() - t0
    print(f"source {n} {dt:.3f} {n / dt / 1e6 if dt else 0:.1f}", flush=True)
    c.close()


def http(c):
    f = c.makefile("rb")
    req = f.readline().split()
    hdr = {}
    while True:
        h = f.readline()
        if h in (b"\r\n", b"\n", b""):
            break
        k, _, v = h.decode("latin-1").partition(":")
        hdr[k.strip().lower()] = v.strip()
    if len(req) < 2:
        c.close()
        return
    if req[0] == b"GET":
        try:
            n = int(req[1].lstrip(b"/") or 0)
        except ValueError:
            n = 0
        c.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %d\r\n"
                  b"Connection: close\r\n\r\n" % n)
        t0, left = time.monotonic(), n
        while left > 0:
            left -= c.send(BUF[:min(left, len(BUF))])
        dt = time.monotonic() - t0
        print(f"http-get {n} {dt:.3f} {n / dt / 1e6 if dt else 0:.1f}", flush=True)
    else:
        if hdr.get("expect", "").lower() == "100-continue":
            c.sendall(b"HTTP/1.1 100 Continue\r\n\r\n")
        n, left, t0 = 0, int(hdr.get("content-length", "0")), time.monotonic()
        while left > 0:
            b = f.read1(min(left, 1 << 20))
            if not b:
                break
            n += len(b)
            left -= len(b)
        dt = time.monotonic() - t0
        print(f"http-put {n} {dt:.3f} {n / dt / 1e6 if dt else 0:.1f}", flush=True)
        c.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
    c.close()


def serve(port, fn):
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("0.0.0.0", port))  # inside this container's network namespace only; the container publishes nothing
    s.listen(4)
    while True:
        c, _ = s.accept()
        threading.Thread(target=fn, args=(c,), daemon=True).start()


def udp_echo(port):
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    u.bind(("0.0.0.0", port))  # same: container-local
    while True:
        b, a = u.recvfrom(65535)
        u.sendto(b, a)


if __name__ == "__main__":
    threading.Thread(target=serve, args=(5001, sink), daemon=True).start()
    threading.Thread(target=serve, args=(5002, source), daemon=True).start()
    threading.Thread(target=udp_echo, args=(5003,), daemon=True).start()
    threading.Thread(target=serve, args=(5004, http), daemon=True).start()
    print("peer ready", flush=True)
    life = float(sys.argv[1]) if len(sys.argv) > 1 else 900
    time.sleep(life)  # bounded lifetime: the container exits (and --rm removes it) on its own
