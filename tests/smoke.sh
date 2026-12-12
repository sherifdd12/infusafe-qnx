#!/usr/bin/env bash
# End-to-end smoke test for InfuSafe running on QNX 8.0 (host -> dashd :8080).
# Verifies:
#   1. Drug library hard-limit refusal (Heparin 60 > 40 mL/h)
#   2. Drug library soft-limit confirmation (Heparin 30 > 20 mL/h)
#   3. Line occlusion safety trip (ALARM_OCCLUSION with measured latency)
#   4. safetyd crash recovery (kernel-closed safety link stops pump + guardian restarts safetyd)
set -euo pipefail

API="${API:-http://localhost:8080}"

python3 - "$API" <<'PY'
import json, sys, time, urllib.error, urllib.request

API = sys.argv[1]

def get_state():
    with urllib.request.urlopen(f"{API}/api/state", timeout=5) as r:
        return json.loads(r.read().decode())

def post_cmd(q):
    req = urllib.request.Request(f"{API}/api/cmd?{q}", method="POST")
    try:
        with urllib.request.urlopen(req, timeout=5) as r:
            return r.status, json.loads(r.read().decode())
    except urllib.error.HTTPError as e:
        return e.code, json.loads(e.read().decode())

def wait_for(pred, timeout=4.0, step=0.1):
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        last = get_state()
        if pred(last):
            return last
        time.sleep(step)
    raise AssertionError(f"timed out waiting for condition; last state={json.dumps(last)[:400]}")

# Clean baseline
post_cmd("fault=none")
post_cmd("load=0")
post_cmd("stop")
time.sleep(0.2)

# 1. Hard-limit refusal: Heparin (drug=2) 60 mL/h > hard max 40 mL/h
code, body = post_cmd("start=60&drug=2&confirm=0")
assert code == 400 and body.get("err") == "hard-limit", f"expected hard-limit, got {code} {body}"
st = get_state()
assert st["pump"]["state"] == 0, f"pump should stay STOPPED after hard-limit refusal: {st['pump']}"
print("PASS 1/4: hard-limit refusal (Heparin 60 mL/h rejected, pump STOPPED)")

# 2. Soft-limit confirmation: Heparin (drug=2) 30 mL/h > soft max 20 mL/h
code, body = post_cmd("start=30&drug=2&confirm=0")
assert code == 400 and body.get("err") == "soft-limit", f"expected soft-limit, got {code} {body}"
code, body = post_cmd("start=30&drug=2&confirm=1")
assert code == 200 and body.get("ok") is True, f"expected confirmed soft-limit start, got {code} {body}"
st = get_state()
assert st["pump"]["state"] == 1 and st["pump"]["drug"] == 2 and st["pump"]["rate"] == 30, f"unexpected pump state: {st['pump']}"
print("PASS 2/4: soft-limit confirmation (Heparin 30 mL/h required confirm, then RUNNING)")

# 3. Occlusion trip
post_cmd("stop")
post_cmd("fault=none")
code, body = post_cmd("start=120")
assert code == 200 and body.get("ok") is True, f"failed to start basic infusion: {code} {body}"
time.sleep(0.2)
post_cmd("fault=occlusion")
st = wait_for(lambda s: s["pump"] and s["pump"]["state"] == 2 and s["pump"]["alarm"] == 1, timeout=4.0)
lat = st["safety"]["last_latency_us"]
assert any("SAFETY TRIP: occlusion" in e["text"] for e in st["events"]), "missing occlusion trip in event log"
print(f"PASS 3/4: occlusion trip (ALARM_OCCLUSION, stop latency {lat} us)")

# 4. safetyd crash recovery (kernel-closed safety link + guardian restart)
post_cmd("fault=none")
time.sleep(0.2)
before = get_state()
old_safety = next(p for p in before["procs"] if p["name"] == "safetyd")
old_pid = old_safety["pid"]
old_restarts = old_safety["restarts"]
assert old_pid > 0, f"safetyd not alive before crash test: {old_safety}"

code, body = post_cmd("start=120")
assert code == 200 and body.get("ok") is True, f"failed to start infusion before crash: {code} {body}"
time.sleep(0.2)
code, body = post_cmd("crash=safety")
assert code == 200 and body.get("ok") is True, f"crash=safety failed: {code} {body}"

st = wait_for(
    lambda s: (
        s["pump"] and s["pump"]["state"] == 2 and s["pump"]["alarm"] == 4
        and any(p["name"] == "safetyd" and p["alive"] == 1 and p["pid"] != old_pid and p["restarts"] > old_restarts for p in s["procs"])
        and any("Safety link stopped the pump" in e["text"] for e in s["events"])
    ),
    timeout=5.0,
)
new_safety = next(p for p in st["procs"] if p["name"] == "safetyd")
link_ev = next(e["text"] for e in st["events"] if "Safety link stopped the pump" in e["text"])
print(f"PASS 4/4: safetyd crash recovery (PID {old_pid} -> {new_safety['pid']}; {link_ev})")

# Leave target clean
post_cmd("fault=none")
post_cmd("stop")
print("ALL 4/4 SMOKE CHECKS PASSED")
PY
