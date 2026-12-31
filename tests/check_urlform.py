#!/usr/bin/env python3
"""check_urlform.py BASE_URL : the compact URL form of ?action=midi (used by the Qt app) keeps every check of the body form"""
import json, random, sys, urllib.request, urllib.error, urllib.parse
B = sys.argv[1].rstrip("/") + "/index.php"; P = F = 0
def ok(n, c, i=""):
    global P, F
    c = bool(c); print(("PASS " if c else "FAIL ") + n + ("" if c or not i else "  [" + str(i)[:200] + "]")); P += c; F += (not c)
def call(action, tok=None, body=None, q="", method=None):
    h = {"Content-Type": "application/json"}
    if tok: h["Authorization"] = "Bearer " + tok
    r = urllib.request.Request(B + "?action=" + action + q, json.dumps(body).encode() if body is not None else b"" if method == "POST" else None, h, method=method)
    try: x = urllib.request.urlopen(r, timeout=20); return x.status, json.loads(x.read())
    except urllib.error.HTTPError as e: return e.code, json.loads(e.read() or b"{}")
u = lambda n: "%s%06d" % (n, random.randrange(10**6))
ta = call("login", body={"username": u("a"), "password": "secret123"})[1]["token"]; tc = call("login", body={"username": u("c"), "password": "secret123"})[1]["token"]
room = call("room_create", ta, {"name": "r"})[1]; da = call("device", ta, {"room_id": room["room_id"], "device_name": "qt"})[1]["device_id"]
t0 = call("time")[1]["now"]
q = lambda dev, ev, t=t0: "&" + urllib.parse.urlencode({"device_id": dev, "t0": "%.1f" % t, "ev": ev})
st, j = call("midi", ta, q=q(da, "144:60:100:0.0,128:60:0:120.5"), method="POST")
ok("URL form with empty body accepted (2 notes)", st == 200 and j.get("count") == 2, (st, j))
evs = call("events", ta, q="&room_id=%d&after=0&timeout=0" % room["room_id"])[1]["events"]
ok("time stamps from the URL form kept (t0 + 120.5 ms)", len(evs) == 2 and abs(evs[1]["t"] - evs[0]["t"] - 120.5) < 0.2, [e["t"] for e in evs])
ok("someone else's device refused in the URL form", call("midi", tc, q=q(da, "144:60:100:0"), method="POST")[0] == 404)
ok("no token: refused", call("midi", None, q=q(da, "144:60:100:0"), method="POST")[0] == 401)
ok("GET not allowed (still POST only)", call("midi", ta, q=q(da, "144:60:100:0"))[0] == 405)
ok("malformed item refused", call("midi", ta, q=q(da, "144:60:100"), method="POST")[0] == 400)
ok("invalid MIDI refused (status 0xF0)", call("midi", ta, q=q(da, "240:0:0:0"), method="POST")[0] == 400)
ok("more than 256 notes refused", call("midi", ta, q=q(da, ",".join(["144:60:1:0"] * 257)), method="POST")[0] == 400)
ok("time stamp far off replaced by arrival time", call("midi", ta, q=q(da, "144:61:1:0", t0 - 600000), method="POST")[0] == 200 and
   abs((lambda e: e["t"] - e["recv"])(call("events", ta, q="&room_id=%d&after=%d&timeout=0" % (room["room_id"], evs[-1]["id"]))[1]["events"][0])) < 5)
print("\n%d passed, %d failed" % (P, F)); sys.exit(1 if F else 0)
