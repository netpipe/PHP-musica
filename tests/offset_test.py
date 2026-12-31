#!/usr/bin/env python3
"""offset_test.py PROXY_URL QT_BIN WORKDIR : how far off is the Qt app's clock offset behind a delayed link?"""
import json, os, random, subprocess, sys, time
B, BIN, W = sys.argv[1].rstrip("/") + "/index.php", sys.argv[2], sys.argv[3]
tag = random.randrange(10**6); rep = W + "/offset-%d.jsonl" % tag
subprocess.run([BIN, "--server", B, "--report", rep, "--user", "o%d" % tag, "--password", "secret123", "--create", "r", "--device", "qt",
                "--seconds", "14"], env=dict(os.environ, QT_QPA_PLATFORM="offscreen"), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=60)
truth = time.time() * 1000 - time.monotonic() * 1000          # server clock (wall) minus the app's clock (monotonic)
done = next(json.loads(l) for l in open(rep) if '"done"' in l)
print("app offset error: %+.1f ms (ping measured %.1f ms)" % (done["offset"] - truth, done["rtt"]))
