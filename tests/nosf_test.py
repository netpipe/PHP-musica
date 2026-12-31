#!/usr/bin/env python3
"""nosf_test.py BASE_URL ISOLATED_BIN BUILD_BIN WORKDIR : sound with and without a SoundFont next to the app"""
import json, os, random, subprocess, sys, time, urllib.request
B = sys.argv[1].rstrip("/") + "/index.php"; ISO, BUILD, W = sys.argv[2], sys.argv[3], sys.argv[4]
P = F = 0
def ok(n, c, i=""):
    global P, F
    c = bool(c); print(("PASS " if c else "FAIL ") + n + ("" if c or not i else "  [" + str(i)[:300] + "]"), flush=True); P += c; F += (not c)
def call(action, tok=None, body=None, q=""):
    h = {"Content-Type": "application/json"}
    if tok: h["Authorization"] = "Bearer " + tok
    r = urllib.request.Request(B + "?action=" + action + q, json.dumps(body).encode() if body is not None else None, h)
    return json.loads(urllib.request.urlopen(r, timeout=40).read())
def lines(p):
    try: return [json.loads(l) for l in open(p) if l.strip()]
    except FileNotFoundError: return []
def run(bin_, name):
    tag = random.randrange(10**6); rep = W + "/nosf-%s-%d.jsonl" % (name, tag)
    qt = subprocess.Popen([bin_, "--server", B, "--report", rep, "--user", "q%d" % tag, "--password", "secret123", "--create", "r", "--device", "qt",
                           "--seconds", "12"], cwd=os.path.dirname(bin_), env=dict(os.environ, QT_QPA_PLATFORM="offscreen"),
                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    end = time.time() + 20; room = None
    while time.time() < end and not room:
        room = next((l for l in lines(rep) if l["type"] == "room"), None); time.sleep(0.1)
    while time.time() < end and not any(l["type"] == "device" for l in lines(rep)): time.sleep(0.1)
    tok = call("login", body={"username": "p%d" % tag, "password": "secret123"})["token"]
    call("room_join", tok, {"code": room["code"]}); dev = call("device", tok, {"room_id": room["room_id"], "device_name": "py"})["device_id"]
    time.sleep(2); now = call("time")["now"]
    call("midi", tok, {"device_id": dev, "events": [{"status": 0x90, "data1": 60 + i, "data2": 100, "t": now + 200 * i} for i in range(4)]
                                                   + [{"status": 0x80, "data1": 60 + i, "data2": 0, "t": now + 200 * i + 150} for i in range(4)]})
    qt.wait(timeout=40)
    L = lines(rep); logs = [l["text"] for l in L if l["type"] == "log"]; done = next((l for l in L if l["type"] == "done"), {})
    return logs, done
logs, done = run(ISO, "isolated")
ok("no SoundFont anywhere: the app does not load one", not any(t.startswith("SoundFont ") for t in logs), [t for t in logs if "ound" in t])
ok("... audio still starts", done.get("synth_on") is True, done)
ok("... and the notes go into the synth (simple built-in tones), 8 messages + instrument", done.get("synth_msgs") == 9, done)
ok("... sound is rendered", done.get("synth_frames", 0) > 44100, done)
logs, done = run(BUILD, "build")
ok("normal build folder: soundfont.sf2 (copied next to the program by the build) is found by itself",
   any(t.startswith("SoundFont soundfont.sf2") for t in logs), [t for t in logs if "ound" in t])
ok("... and plays", done.get("synth_on") is True and done.get("synth_msgs") == 9 and done.get("synth_frames", 0) > 44100, done)
print("\n%d passed, %d failed" % (P, F)); sys.exit(1 if F else 0)
