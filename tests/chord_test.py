#!/usr/bin/env python3
"""chord_test.py DIRECT_URL DELAYED_URL QT_BIN WORKDIR : two-key taps (15 ms apart) from the Qt app over a delayed link;
how late does each key reach the server, first key vs second key?"""
import json, os, random, subprocess, sys, time, urllib.request, statistics
DIRECT, DELAYED, BIN, W = sys.argv[1].rstrip("/") + "/index.php", sys.argv[2].rstrip("/") + "/index.php", sys.argv[3], sys.argv[4]
def call(action, tok=None, body=None, q=""):
    h = {"Content-Type": "application/json"}
    if tok: h["Authorization"] = "Bearer " + tok
    return json.loads(urllib.request.urlopen(urllib.request.Request(DIRECT + "?action=" + action + q, json.dumps(body).encode() if body is not None else None, h), timeout=40).read())
tag = random.randrange(10**6); tok = call("login", body={"username": "rx%d" % tag, "password": "secret123"})["token"]
room = call("room_create", tok, {"name": "chords"}); dev = call("device", tok, {"room_id": room["room_id"], "device_name": "rx"})["device_id"]
p = subprocess.Popen([BIN, "--server", DELAYED, "--report", W + "/chord-%d.jsonl" % tag, "--user", "tx%d" % tag, "--password", "secret123",
                      "--join", room["code"], "--device", "qt", "--play", os.environ.get("PLAYS", "30"), "--playgap", os.environ.get("PLAYGAP", "400"), "--chordgap", "15", ] + (["--parallel", os.environ["PARALLEL"]] if os.environ.get("PARALLEL") else []) + ["--seconds", "20"],
                     env=dict(os.environ, QT_QPA_PLATFORM="offscreen"), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
got, last, end = [], 0, time.time() + 16
while time.time() < end:
    r = call("events", tok, q="&room_id=%d&after=%d&timeout=2&exclude_device=%d" % (room["room_id"], last, dev)); last = r["last_id"]; got += r["events"]
p.wait(timeout=30)
on = [e for e in got if e["status"] == 0x90]
first = [e["recv"] - e["t"] for e in on if e["data1"] < 80]; second = [e["recv"] - e["t"] for e in on if e["data1"] >= 80]
r1 = {e["data1"] - 48: e["recv"] for e in on if e["data1"] < 80}; r2 = {e["data1"] - 80: e["recv"] for e in on if e["data1"] >= 80}
extra = [r2[i] - r1[i] - 15 for i in sorted(r1) if i in r2][2:]
print("  clock-free: 2nd key reaches the server this much later than it should (after the 1st + 15 ms): median %5.1f ms, max %5.1f" % (statistics.median(extra), max(extra)))
allv = [e["recv"] - e["t"] for e in on][4:]; base = min(allv); lat = sorted(x - base for x in allv)
print("  ALL keys, lateness vs the fastest note: p50 %4.0f  p90 %4.0f  max %4.0f ms | later than 50 ms: %d of %d" % (lat[len(lat)//2], lat[int(len(lat)*.9)], lat[-1], sum(1 for x in lat if x > 50), len(lat)))
late = lambda xs: sum(1 for x in xs if x > 70)
print("  first key : reaches server median %5.1f ms (max %5.1f)  | second key: median %5.1f ms (max %5.1f) | second keys over 70 ms: %d/%d" % (
    statistics.median(first[2:]), max(first[2:]), statistics.median(second[2:]), max(second[2:]), late(second[2:]), len(second[2:])))
