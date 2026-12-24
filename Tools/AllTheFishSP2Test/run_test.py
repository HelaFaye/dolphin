#!/usr/bin/env python3
# AllTheFish SP2 conformance run (HelaFaye Dolphin fork only; not for upstream).
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the AllTheFish SP2 guest in headless Dolphin against the SP2 test mock.

    Tools/AllTheFishSP2Test/run_test.py --dolphin build/Binaries/dolphin-emu-nogui \\
        --dol guest/sp2test.dol --out results/ [--timeout 120]

Dolphin runs with a throwaway user folder, the Null video backend, HLE audio and the mock
on Serial Port 2 (EXI channel 2, device 0). The guest reports its verdict through the mock,
which writes it to the trace (one JSON object per line). The run passes if the guest says
PASS and the trace shows every kind of operation the guest is meant to cover: immediate
write, read and read-write of 1 to 4 bytes, DMA read and write, the polls, the short header
and the report. results/result.json holds the verdict, the counts and the inputs' hashes.
Exit status 0 = pass, 1 = fail, 2 = no verdict before the timeout.
"""
import argparse
import hashlib
import json
import os
import subprocess
import sys
import tempfile
import time

SP2_DEVICE = 15  # ExpansionInterface::EXIDeviceType::AllTheFishSP2Test


def sha256(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def read_trace(path):
    events = []
    if os.path.exists(path):
        with open(path) as f:
            for line in f:
                line = line.strip()
                if line:
                    events.append(json.loads(line))
    return events


def coverage(events):
    """What the trace shows was exercised (protocol v2 session kinds: status, ready, write)."""
    sessions = [e for e in events if e.get("event") == "session"]
    ops = set()
    for e in sessions:
        ops.update(e.get("ops", []))
    status = [e for e in sessions if e.get("kind") == "status"]
    ready = [e for e in sessions if e.get("kind") == "ready"]
    taken = [e for e in ready if e.get("taken")]
    return {
        "sessions": len(sessions),
        "ops": sorted(ops),
        "imm_rw_sizes": sorted({int(o.split(":")[1]) for o in ops if o.startswith("imm_rw:")}),
        "polls": sum(1 for e in status if e.get("op") == 0 and "ignored" not in e),
        "payloads_taken": len(taken),
        "payloads_in_status_select": sum(1 for e in taken if e["bytes"] == 8 + e["payload_bytes"]),
        "payloads_declined": sum(1 for e in ready if e.get("declined")),
        "write_payloads": [e.get("matched") for e in sessions if e.get("kind") == "write" and not e.get("declined")],
        "writes_declined": sum(1 for e in sessions if e.get("kind") == "write" and e.get("declined")),
        "write_status_receiving": all(e["status"][6:8] == "03" for e in sessions if e.get("kind") == "write"),
        "short_sessions": sum(1 for e in status if e.get("ignored") == "length"),
        "short_reads": sum(1 for e in ready if e.get("taken") is False),
        "refused_requests": sum(1 for e in status if e.get("ignored") == "request"),
    }


def required(cov):
    """(description, ok) for everything P3 asks the run to show, under protocol v2."""
    ops = set(cov["ops"])
    return [
        ("immediate read-write of 1, 2, 3 and 4 bytes", cov["imm_rw_sizes"] == [1, 2, 3, 4]),
        ("immediate write of 1, 2 and 4 bytes", {"imm_w:1", "imm_w:2", "imm_w:4"} <= ops),
        ("immediate read of 1, 2 and 4 bytes", {"imm_r:1", "imm_r:2", "imm_r:4"} <= ops),
        ("DMA read", any(o.startswith("dma_r:") for o in ops)),
        ("DMA write", any(o.startswith("dma_w:") for o in ops)),
        ("readiness by polling", cov["polls"] >= 4),
        ("repeated reads", cov["payloads_taken"] >= 10),
        ("every payload in the same select as its ready status",
         cov["payloads_taken"] > 0 and cov["payloads_in_status_select"] == cov["payloads_taken"]),
        ("ready payloads declined and carried again", cov["payloads_declined"] == 2),
        ("matching and differing writes, of 1 and 2 sectors, and one cut short",
         cov["write_payloads"] == [True, False, True, True, False, True]),
        ("a read clocked halfway not taken, then carried again", cov["short_reads"] == 1),
        ("a request for too many sectors refused", cov["refused_requests"] == 1),
        ("a write declined and carried again, every write session in state 3",
         cov["writes_declined"] == 1 and cov["write_status_receiving"]),
        ("a short session ignored", cov["short_sessions"] == 1),
    ]


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dolphin", required=True, help="dolphin-emu-nogui")
    ap.add_argument("--dol", required=True, help="the guest, sp2test.dol")
    ap.add_argument("--out", required=True, help="result directory")
    ap.add_argument("--timeout", type=float, default=120.0, help="seconds to wait for the verdict")
    ap.add_argument("--sp2-device", type=int, default=SP2_DEVICE,
                    help="EXI device type on SP2 (default 15, the mock; 255 = none, a negative check)")
    a = ap.parse_args(argv)
    os.makedirs(a.out, exist_ok=True)
    trace = os.path.abspath(os.path.join(a.out, "trace.jsonl"))
    if os.path.exists(trace):
        os.unlink(trace)
    user = tempfile.mkdtemp(prefix="dolphin-user-")
    cmd = [a.dolphin, "-u", user, "-p", "headless", "-v", "Null", "-a", "HLE",
           "-C", "Dolphin.Core.SerialPort2=%d" % a.sp2_device,
           "-C", "Dolphin.Core.SlotA=255", "-C", "Dolphin.Core.SlotB=255",
           "-e", os.path.abspath(a.dol)]
    env = dict(os.environ, ATF_SP2_TRACE=trace)
    log_path = os.path.join(a.out, "dolphin.log")
    start = time.time()
    verdict = None
    with open(log_path, "w") as log:
        proc = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT, env=env)
        try:
            while time.time() - start < a.timeout:
                results = [e for e in read_trace(trace) if e.get("event") == "result"]
                if results:
                    verdict = results[-1]
                    break
                if proc.poll() is not None:
                    break
                time.sleep(0.2)
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(10)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
    events = read_trace(trace)
    cov = coverage(events)
    reqs = required(cov)
    if verdict is None:
        status, code = "NO_VERDICT", 2
    elif verdict.get("verdict") == "PASS" and all(ok for _, ok in reqs):
        status, code = "PASS", 0
    else:
        status, code = "FAIL", 1
    result = {
        "status": status,
        "guest": verdict,
        "required": [{"what": w, "ok": ok} for w, ok in reqs],
        "coverage": cov,
        "seconds": round(time.time() - start, 2),
        "dolphin_exit": proc.returncode,
        "inputs": {"dol_sha256": sha256(a.dol), "dolphin_sha256": sha256(a.dolphin)},
        "command": cmd[:1] + ["-u", "<tmp>"] + cmd[3:-1] + ["<dol>"],
    }
    with open(os.path.join(a.out, "result.json"), "w") as f:
        json.dump(result, f, indent=1)
    print("AllTheFish SP2 conformance: %s (guest %s, %s checks, %.1f s)"
          % (status, verdict and verdict.get("verdict"), verdict and verdict.get("checks"), result["seconds"]))
    for w, ok in reqs:
        print("  %s %s" % ("ok  " if ok else "MISS", w))
    if verdict and verdict.get("first_fail_line"):
        print("  first failing guest check: main.c line %d" % verdict["first_fail_line"])
    return code


if __name__ == "__main__":
    sys.exit(main())
