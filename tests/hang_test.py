#!/usr/bin/env python3
"""hang_test.py  (note-on arriving 3 s AFTER its note-off, as when the host slows a send down; drop-late off)
reorder_test.py BASE_URL QT_BIN WORKDIR : note-offs arriving BEFORE their note-ons (parallel sends overtaking each
other) must still play every note in order and leave nothing hanging - Qt app and web page"""
import json, os, random, subprocess, sys, time, urllib.request
from playwright.sync_api import sync_playwright
B, BIN, W = sys.argv[1].rstrip("/") + "/index.php", sys.argv[2], sys.argv[3]
P = F = 0
def ok(n, c, i=""):
    global P, F
    c = bool(c); print(("PASS " if c else "FAIL ") + n + ("" if c or not i else "  [" + str(i)[:300] + "]"), flush=True); P += c; F += (not c)
def call(action, tok=None, body=None, q=""):
    h = {"Content-Type": "application/json"}
    if tok: h["Authorization"] = "Bearer " + tok
    return json.loads(urllib.request.urlopen(urllib.request.Request(B + "?action=" + action + q, json.dumps(body).encode() if body is not None else None, h), timeout=40).read())
def lines(p):
    try: return [json.loads(l) for l in open(p) if l.strip()]
    except FileNotFoundError: return []
def send_reordered(tok, dev, n=6):
    now = call("time")["now"] + 300
    for i in range(n):                     # all note-offs first ...
        call("midi", tok, {"device_id": dev, "events": [{"status": 0x80, "data1": 60 + i, "data2": 0, "t": now + 300 * i + 120}]})
    time.sleep(3.0)                        # ... their note-ons only 3 s later
    for i in range(n):
        call("midi", tok, {"device_id": dev, "events": [{"status": 0x90, "data1": 60 + i, "data2": 100, "t": now + 300 * i}]})
    # plus a lone note-off for a key that was never pressed (joined mid-note): must not do anything
    call("midi", tok, {"device_id": dev, "events": [{"status": 0x80, "data1": 90, "data2": 0, "t": now + 50}]})
tag = random.randrange(10**6)
# ---- Qt app as the receiver
rep = W + "/reorder-%d.jsonl" % tag
qt = subprocess.Popen([BIN, "--server", B, "--report", rep, "--user", "q%d" % tag, "--password", "secret123", "--create", "r", "--device", "qt",
                       "--buffer", "400", "--drop", "0", "--seconds", "14"], env=dict(os.environ, QT_QPA_PLATFORM="offscreen"), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
end = time.time() + 20; room = None
while time.time() < end and not room: room = next((l for l in lines(rep) if l["type"] == "room"), None); time.sleep(0.1)
while time.time() < end and not any("Clock synced" in (l.get("text") or "") for l in lines(rep)): time.sleep(0.1)
tok = call("login", body={"username": "p%d" % tag, "password": "secret123"})["token"]
call("room_join", tok, {"code": room["code"]}); dev = call("device", tok, {"room_id": room["room_id"], "device_name": "py"})["device_id"]
time.sleep(1.5); send_reordered(tok, dev); qt.wait(timeout=40)
played = [l for l in lines(rep) if l["type"] == "played" and (l["status"] & 0xF0) in (0x80, 0x90)]
seq = sorted(played, key=lambda l: l["due"]); sounding = {}; order_ok = True
for l in seq:
    k = l["data1"]
    if (l["status"] & 0xF0) == 0x90: sounding[k] = sounding.get(k, 0) + 1
    else:
        if not sounding.get(k): order_ok = False
        sounding[k] = max(0, sounding.get(k, 0) - 1)
ons = sorted(l["data1"] for l in played if (l["status"] & 0xF0) == 0x90)
ok("Qt: all 6 notes played although every note-off arrived first", ons == list(range(60, 66)), ons)
ok("Qt: every note-off played after its note-on, nothing left hanging", order_ok and sum(sounding.values()) == 0, sounding)
ok("Qt: the lone note-off for a key never pressed did nothing", not any(l["data1"] == 90 for l in played))
offs = {l["data1"]: l["due"] for l in played if (l["status"] & 0xF0) == 0x80}; onsd = {l["data1"]: l["due"] for l in played if (l["status"] & 0xF0) == 0x90}
ok("Qt: each note ends (note-off matched although it came 3 s early)", all(k in offs and offs[k] > onsd[k] for k in onsd), {k: round(offs[k] - onsd[k], 1) for k in onsd if k in offs})
# ---- web page as the receiver
with sync_playwright() as pw:
    br = pw.chromium.launch(args=["--autoplay-policy=no-user-gesture-required"]); pg = br.new_context(bypass_csp=True).new_page(); errs = []
    pg.on("pageerror", lambda e: errs.append(str(e)))
    pg.goto(B); pg.fill("#username", "w%d" % tag); pg.fill("#password", "secret123"); pg.click("#loginBtn")
    pg.wait_for_selector("#roomPanel:not(.hidden)"); pg.fill("#joinCode", room["code"]); pg.click("#joinRoomBtn")
    pg.wait_for_selector("#mainPanel:not(.hidden)"); pg.fill("#buffer", "400") if False else None
    pg.evaluate("document.getElementById('buffer').value = 400; document.getElementById('dropLate').checked = false"); pg.click("#connectBtn"); pg.wait_for_function("S.deviceId > 0")
    pg.evaluate("""window.__ev = []; window.__odd = []; const orig = playMidi; playMidi = function (src, s, d1, d2, pr, at) {
        if (src !== 'me') __ev.push([s & 0xF0, d1, at]);
        if (src !== 'me' && (s === undefined || at === undefined || at !== at)) __odd.push(JSON.stringify(Array.from(arguments)));
        return orig.apply(this, arguments); }; true;""")   # a script ending in a function gets called by Playwright
    time.sleep(1.5); send_reordered(tok, dev); time.sleep(3)
    ev = pg.evaluate("__ev"); hanging = pg.evaluate("voices.size"); odd = pg.evaluate("window.__odd || []"); br.close()
    if odd: print("   odd playMidi calls:", odd)
    print("   odd calls:", pg.evaluate("window.__odd || []")) if False else None
    bad = [e for e in ev if e[2] is None]
    if bad: print("   events with no play time:", bad[:6], "of", len(ev))
on_w = sorted(d1 for t, d1, at in ev if t == 0x90); seqw = sorted(ev, key=lambda x: x[2]); snd = {}; ordw = True
for t, d1, at in seqw:
    if t == 0x90: snd[d1] = snd.get(d1, 0) + 1
    else:
        if not snd.get(d1): ordw = False
        snd[d1] = max(0, snd.get(d1, 0) - 1)
ok("web: all 6 notes played although every note-off arrived first", on_w == list(range(60, 66)), on_w)
ok("web: every note-off after its note-on, no hanging voices in the synth", ordw and sum(snd.values()) == 0 and hanging == 0, (snd, hanging))
ok("web: no JavaScript errors", not errs, errs)
print("\n%d passed, %d failed" % (P, F)); sys.exit(1 if F else 0)
