#!/usr/bin/env python3
"""nagle_check.py PORT : POST over one kept-alive connection - headers and body in 2 writes vs 1 write"""
import socket, sys, time, statistics
port = int(sys.argv[1])
def read_response(s):
    buf = b""
    while b"\r\n\r\n" not in buf: buf += s.recv(4096)
    hdr, rest = buf.split(b"\r\n\r\n", 1); h = hdr.lower()
    if b"transfer-encoding: chunked" in h:
        while not rest.endswith(b"0\r\n\r\n"): rest += s.recv(4096)
    else:
        ln = int([l.split(b":")[1] for l in h.split(b"\r\n") if l.startswith(b"content-length")][0])
        while len(rest) < ln: rest += s.recv(4096)
def run(split, nodelay, n=15):
    s = socket.create_connection(("127.0.0.1", port))
    if nodelay: s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    times = []
    for i in range(n):
        body = b'{"x":1}'
        head = ("POST /index.php?action=time HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\nContent-Length: %d\r\n\r\n" % len(body)).encode()
        t = time.perf_counter()
        if split: s.sendall(head); s.sendall(body)
        else: s.sendall(head + body)
        read_response(s); times.append((time.perf_counter() - t) * 1000)
    s.close(); return statistics.median(times[2:])
print("headers + body in two writes, Nagle on (what Qt does): median %.1f ms" % run(True, False))
print("headers + body in two writes, TCP_NODELAY:             median %.1f ms" % run(True, True))
print("headers + body in ONE write,  Nagle on:                median %.1f ms" % run(False, False))
