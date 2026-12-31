#!/usr/bin/env python3
"""nagle_check_https.py HOST PATH : HTTPS POST over one kept-alive connection - headers+body in 2 writes vs 1 write"""
import socket, ssl, sys, time, statistics
HOST, PATH = sys.argv[1], sys.argv[2]
def read_response(s):
    buf = b""
    while b"\r\n\r\n" not in buf: buf += s.recv(4096)
    hdr, rest = buf.split(b"\r\n\r\n", 1); h = hdr.lower()
    if b"transfer-encoding: chunked" in h:
        while not rest.endswith(b"0\r\n\r\n"): rest += s.recv(4096)
    else:
        ln = int([l.split(b":")[1] for l in h.split(b"\r\n") if l.startswith(b"content-length")][0])
        while len(rest) < ln: rest += s.recv(4096)
    return b"connection: close" not in h
def run(split, nodelay, n=12):
    raw = socket.create_connection((HOST, 443))
    if nodelay: raw.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    s = ssl.create_default_context().wrap_socket(raw, server_hostname=HOST)
    times, alive = [], True
    for i in range(n):
        body = b'{"x":1}'
        head = ("POST %s HTTP/1.1\r\nHost: %s\r\nContent-Type: application/json\r\nContent-Length: %d\r\n\r\n" % (PATH, HOST, len(body))).encode()
        t = time.perf_counter()
        if split: s.sendall(head); s.sendall(body)
        else: s.sendall(head + body)
        alive = read_response(s) and alive; times.append((time.perf_counter() - t) * 1000)
        time.sleep(0.3)
    s.close(); return statistics.median(times[2:]), min(times[2:]), alive
for name, split, nd in (("2 writes, Nagle on (what Qt does)", True, False), ("1 write (the fix)", False, False), ("2 writes, TCP_NODELAY", True, True)):
    med, mn, alive = run(split, nd)
    print("%-36s median %6.1f ms   fastest %6.1f ms   connection kept: %s" % (name, med, mn, alive))
