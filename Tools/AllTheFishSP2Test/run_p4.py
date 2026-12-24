#!/usr/bin/env python3
# AllTheFish P4 run: Dolphin guest -> QEMU bridge -> qemu_esp32 firmware (HelaFaye fork only).
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the P4 guest in headless Dolphin against the real ESP-IDF firmware in QEMU.

    Tools/AllTheFishSP2Test/run_p4.py --dolphin build/Binaries/dolphin-emu-nogui \\
        --dol guest/sp2test-p4.dol --qemu qemu-system-xtensa --qemu-bios BIOSDIR \\
        --flash exi-slave/flash.bin --out results/ [--timeout 180]

QEMU boots qemu_esp32's firmware/exi-slave (protocol v2) with esp32s3.exi-host (patch 0047) on
a Unix socket and -icount shift=2,sleep=off. Once the firmware prints its ready line, Dolphin
starts with the AllTheFish QEMU bridge on Serial Port 2 and the P4 guest. When the guest's
verdict reaches the bridge trace, both are stopped and the two sides are checked against each
other, not only the guest's word:

  - the guest says PASS and the bridge traced no errors;
  - every armed session got A7 F1 back, and QEMU took every byte the guest clocked;
  - the firmware's seq goes up by exactly 1 per completed transaction, as Dolphin saw it;
  - the reads the firmware reports (LBA, count, full length, in order) are the read requests
    in the bridge trace, each taken in the session whose status said ready;
  - the declines (8-byte ready sessions) match the firmware's 64-bit declines;
  - the only header the firmware ignored is the guest's report.

results/result.json holds the verdict, the checks, the counts and the inputs' hashes; the
bridge trace and both QEMU consoles are kept. Exit status 0 = pass, 1 = fail, 2 = no verdict.
This is evidence for the emulated chain only: no console, board or timing claim.
"""
import argparse
import hashlib
import json
import os
import re
import socket
import subprocess
import sys
import tempfile
import time

BRIDGE_DEVICE = 16  # ExpansionInterface::EXIDeviceType::AllTheFishQemuBridge
READY_LINE = "exi-slave: ready, protocol v2"
STATE_IDLE, STATE_READY, STATE_RECEIVING = 0, 2, 3
OP_READ, OP_WRITE, OP_REPORT = 0x10, 0x20, 0xE0


def sha256(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def read_jsonl(path, strict=True):
    """The trace's complete lines. While the bridge is writing, the last line may be only
    partly written: a line without its newline is left for the next read. strict=False, for
    polling while the bridge still writes, also skips a line that does not parse (seen once,
    2026-12-24, on a trace that was valid when read again); the final read, once both
    emulators have exited, is strict, so a corrupt trace still fails the run."""
    out = []
    if os.path.exists(path):
        with open(path) as f:
            for line in f:
                if not (line.endswith("\n") and line.strip()):
                    continue
                try:
                    out.append(json.loads(line))
                except json.JSONDecodeError:
                    if strict:
                        raise
    return out


def read_text(*paths):
    text = ""
    for p in paths:
        if os.path.exists(p):
            with open(p, errors="replace") as f:
                text += f.read()
    return text


def reset_esp32(monitor_path):
    """QEMU's system_reset through its monitor: the emulated ESP32-S3 reboots, its EXI host
    connection stays up (the slave reads 0xFF until the firmware arms again)."""
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as m:
        m.connect(monitor_path)
        m.settimeout(2)
        try:
            m.recv(4096)        # the monitor's banner
        except socket.timeout:
            pass
        m.sendall(b"system_reset\n")
        time.sleep(0.2)


def wait_for(predicate, timeout, step=0.25):
    end = time.time() + timeout
    while time.time() < end:
        if predicate():
            return True
        time.sleep(step)
    return predicate()


MAX_SECTORS = 2       # exi-slave main.c
OP_RESET_HOOK = 0xE1  # the guest's test hook: the runner resets the ESP32 when it is traced
REFUSED = "op 10, count 3, state 0"  # the guest's refused request (more sectors than allowed)


def valid_request(host, op):
    return len(host) == 8 and host[0] == op and 1 <= host[1] <= MAX_SECTORS


def cross_check(events, firmware_log, reset_done=False):
    """(description, ok, detail) for every check of the two sides against each other.
    reset_done: the runner reset the ESP32 after the guest's reset hook session."""
    sessions = [e for e in events if e.get("event") == "session"]
    armed = [e for e in sessions if e.get("armed")]
    checks = []

    errors = [e for e in events if "error" in e]
    checks.append(("the bridge traced no errors", not errors, "%d" % len(errors)))
    checks.append(("some sessions reached the armed slave", len(armed) > 0, "%d" % len(armed)))
    bad_magic = [e["index"] for e in armed if not e.get("slave_first8", "").startswith("a7f1")]
    checks.append(("every armed session got A7 F1", not bad_magic, str(bad_magic[:5])))
    short = [e["index"] for e in armed if e.get("bits") != e["bytes"] * 8]
    checks.append(("QEMU took every byte clocked into the armed slave", not short, str(short[:5])))

    hooks = [k for k, e in enumerate(armed) if bytes.fromhex(e["host_first8"])[:1] == bytes([OP_RESET_HOOK])]
    reset_at = hooks[0] + 1 if reset_done and hooks else None   # the first armed session after it

    # seq: one per completed transaction; after a reset, from 0 again
    seq_breaks = []
    prev = None
    for k, e in enumerate(armed):
        seq = int(e["slave_first8"][4:6], 16)
        if k == reset_at:
            if seq != 0:
                seq_breaks.append((e["index"], "after reset", seq))
        elif prev is not None and seq != (prev + 1) & 0xFF:
            seq_breaks.append((e["index"], prev, seq))
        prev = seq
    checks.append(("the firmware's seq goes up by 1 per completed transaction (from 0 after a reset)",
                   not seq_breaks, str(seq_breaks[:3])))

    # Reads: valid requests, then the ready sessions: 8 bytes a decline, the full payload taken,
    # anything else a short transfer (not taken). A request pending at a reset is abandoned.
    requests = []         # [lba, count, outcome]: outcome None, "taken" or "abandoned"
    partial_bits, declined = [], 0
    pending = None
    for k, e in enumerate(armed):
        if k == reset_at and pending:
            pending[2] = "abandoned"
            pending = None
        host = bytes.fromhex(e["host_first8"])
        state = int(e["slave_first8"][6:8], 16)
        if state == STATE_IDLE and valid_request(host, OP_READ):
            pending = [int.from_bytes(host[2:6], "big"), host[1], None]
            requests.append(pending)
        elif state == STATE_READY and pending:
            if e["bytes"] == 8:
                declined += 1
            elif e["bytes"] == 8 + pending[1] * 512:
                pending[2] = "taken"
                pending = None
            else:
                partial_bits.append(e["bytes"] * 8)
    taken = [(l, c) for l, c, o in requests if o == "taken"]
    abandoned = [(l, c) for l, c, o in requests if o == "abandoned"]
    reported = [(int(m.group(1)), int(m.group(2)), int(m.group(3)))
                for m in re.finditer(r"exi-slave: read lba (\d+) x(\d+): (\d+) bits out", firmware_log)]
    checks.append(("the firmware's reads are the reads the guest took, in order",
                   bool(taken) and [(l, c) for l, c, _ in reported] == taken,
                   "firmware %d, taken %d" % (len(reported), len(taken))))
    checks.append(("every reported read is full length",
                   bool(reported) and all(b == c * 4096 for _, c, b in reported), "%d" % len(reported)))
    checks.append(("every read request was taken, or abandoned at the reset",
                   bool(requests) and all(o for _, _, o in requests),
                   "requests %d, taken %d, abandoned %s" % (len(requests), len(taken), abandoned)))
    fw_declines = len(re.findall(r"exi-slave: ready payload declined: 64 bits", firmware_log))
    checks.append(("declines match: 8-byte ready sessions = the firmware's 64-bit declines",
                   declined == fw_declines and declined > 0, "bridge %d, firmware %d" % (declined, fw_declines)))
    fw_partial = [int(b) for b in re.findall(r"exi-slave: ready payload declined: (\d+) bits", firmware_log) if b != "64"]
    checks.append(("short reads match: each one the firmware kept ready, at the bits the guest clocked",
                   bool(partial_bits) and fw_partial == partial_bits,
                   "bridge %s, firmware %s" % (partial_bits, fw_partial)))

    # Writes: valid requests, the sessions in state 3 (8 bytes a decline, else the payload as
    # clocked), and the result each later status reports in byte 4
    w_requests, w_payloads, w_declined, w_results_seen = [], [], 0, []
    expect_result = False
    for k, e in enumerate(armed):
        host = bytes.fromhex(e["host_first8"])
        state = int(e["slave_first8"][6:8], 16)
        if expect_result and state != STATE_RECEIVING:
            w_results_seen.append(int(e["slave_first8"][8:10], 16))
            expect_result = False
        if state == STATE_IDLE and valid_request(host, OP_WRITE):
            w_requests.append((int.from_bytes(host[2:6], "big"), host[1]))
        if state == STATE_RECEIVING:
            if e["bytes"] == 8:
                w_declined += 1
            else:
                w_payloads.append((e["bytes"] - 8) * 8)
                expect_result = True
    w_reported = [(int(m.group(1)), int(m.group(2)), int(m.group(3)), m.group(4))
                  for m in re.finditer(r"exi-slave: write lba (\d+) x(\d+): (\d+) bits in, (matched|mismatched)",
                                       firmware_log)]
    checks.append(("the firmware's writes are the guest's requests, in order",
                   bool(w_requests) and [(l, c) for l, c, _, _ in w_reported] == w_requests,
                   "firmware %d, requests %d" % (len(w_reported), len(w_requests))))
    checks.append(("the firmware took each write payload as clocked in its receiving session",
                   [b for _, _, b, _ in w_reported] == w_payloads,
                   "bridge %s, firmware %s" % (w_payloads, [b for _, _, b, _ in w_reported])))
    checks.append(("every matched write is full length, and every short one mismatched",
                   bool(w_reported) and all(b == c * 4096 for _, c, b, r in w_reported if r == "matched")
                   and all(r == "mismatched" for _, c, b, r in w_reported if b < c * 4096),
                   str(w_reported[:4])))
    checks.append(("each write result the firmware logged is the one its next status reported",
                   w_results_seen == [1 if r == "matched" else 2 for _, _, _, r in w_reported],
                   "status %s, firmware %s" % (w_results_seen, [r for _, _, _, r in w_reported])))
    fw_w_declines = len(re.findall(r"exi-slave: write payload declined: 64 bits", firmware_log))
    checks.append(("write declines match: 8-byte receiving sessions = the firmware's",
                   w_declined == fw_w_declines and w_declined > 0,
                   "bridge %d, firmware %d" % (w_declined, fw_w_declines)))

    # Ignored headers: the refused request exactly once, the reset hook exactly once if a reset
    # was asked for, the report at most once (sent once, so perhaps unseen); nothing else
    ignored = re.findall(r"exi-slave: header ignored: (.*)", firmware_log)
    other = [i for i in ignored if not (i.startswith("op e0") or i.startswith("op e1") or i == REFUSED)]
    checks.append(("the refused request was ignored by the firmware, once",
                   ignored.count(REFUSED) == 1, str(ignored[:4])))
    checks.append(("no other header was ignored (the report at most once)",
                   not other and sum(i.startswith("op e0") for i in ignored) <= 1, str(other[:3])))

    # The reset: the firmware booted twice; after it, idle with seq 0; one read abandoned
    boots = firmware_log.count(READY_LINE)
    if reset_done:
        after = armed[reset_at] if reset_at is not None and reset_at < len(armed) else None
        checks.append(("the reset: the firmware booted again, and answered idle with seq 0",
                       boots == 2 and after is not None and after["slave_first8"][4:8] == "0000"
                       and sum(i.startswith("op e1") for i in ignored) == 1,
                       "boots %d, first status after %s" % (boots, after and after["slave_first8"])))
        before = firmware_log.split(READY_LINE)
        before = READY_LINE.join(before[:2]) if len(before) > 2 else firmware_log
        delivered = [(int(l), int(c)) for l, c in re.findall(r"exi-slave: read lba (\d+) x(\d+):", before)]
        checks.append(("the read pending at the reset was abandoned, never delivered before it",
                       len(abandoned) == 1 and delivered.count(abandoned[0]) == 0, "abandoned %s" % abandoned))
    else:
        checks.append(("no reset: the firmware booted once", boots == 1 and not hooks, "boots %d" % boots))
    counts = {"sessions": len(sessions), "armed": len(armed), "requests": len(requests),
              "firmware_reads": len(reported), "declines": declined, "short_reads": len(partial_bits),
              "write_requests": len(w_requests), "firmware_writes": len(w_reported),
              "write_declines": w_declined, "abandoned": len(abandoned), "boots": boots}
    return checks, counts


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dolphin", required=True)
    ap.add_argument("--dol", required=True, help="the P4 guest, sp2test-p4.dol")
    ap.add_argument("--qemu", required=True, help="qemu-system-xtensa with qemu_esp32's patches")
    ap.add_argument("--qemu-bios", required=True, help="directory with the ESP32-S3 ROM (-L)")
    ap.add_argument("--flash", required=True, help="qemu_esp32 firmware/exi-slave flash.bin (protocol v2)")
    ap.add_argument("--out", required=True)
    ap.add_argument("--timeout", type=float, default=180.0, help="seconds for the guest's verdict")
    ap.add_argument("--hz", type=int, default=27000000)
    a = ap.parse_args(argv)
    out = os.path.abspath(a.out)
    os.makedirs(out, exist_ok=True)
    sock = os.path.join(out, "exi.sock")
    mon = os.path.join(out, "monitor.sock")
    trace = os.path.join(out, "bridge.jsonl")
    for p in (sock, mon, trace):
        if os.path.exists(p):
            os.unlink(p)
    usb, uart = os.path.join(out, "qemu-usb.log"), os.path.join(out, "qemu-uart.log")
    qemu_cmd = [a.qemu, "-machine", "esp32s3", "-display", "none", "-nic", "none",
                "-monitor", "unix:%s,server=on,wait=off" % mon,
                "-drive", "file=%s,if=mtd,format=raw" % os.path.abspath(a.flash),
                "-serial", "file:" + uart, "-serial", "null", "-serial", "null", "-serial", "file:" + usb,
                "-L", os.path.abspath(a.qemu_bios), "-m", "2M",
                "-chardev", "socket,id=exi,path=%s,server=on,wait=off" % sock,
                "-device", "esp32s3.exi-host,chardev=exi,spi=2,int-pin=14",
                "-icount", "shift=2,sleep=off"]
    user = tempfile.mkdtemp(prefix="dolphin-user-")
    dolphin_cmd = [a.dolphin, "-u", user, "-p", "headless", "-v", "Null", "-a", "HLE",
                   "-C", "Dolphin.Core.SerialPort2=%d" % BRIDGE_DEVICE,
                   "-C", "Dolphin.Core.SlotA=255", "-C", "Dolphin.Core.SlotB=255",
                   "-e", os.path.abspath(a.dol)]
    start = time.time()
    verdict, stage = None, "qemu"
    qlog = open(os.path.join(out, "qemu.out"), "w")
    dlog = open(os.path.join(out, "dolphin.log"), "w")
    qemu = subprocess.Popen(qemu_cmd, stdout=qlog, stderr=subprocess.STDOUT)
    dolphin = None
    reset_done = False
    try:
        if wait_for(lambda: READY_LINE in read_text(usb, uart) or qemu.poll() is not None, 120) \
                and READY_LINE in read_text(usb, uart):
            stage = "dolphin"
            env = dict(os.environ, ATF_SP2_BRIDGE=sock, ATF_SP2_TRACE=trace, ATF_SP2_HZ=str(a.hz))
            dolphin = subprocess.Popen(dolphin_cmd, stdout=dlog, stderr=subprocess.STDOUT, env=env)
            reset = {"done": False}

            def progress():
                events = read_jsonl(trace, strict=False)
                if not reset["done"] and any(e.get("event") == "session" and e.get("armed")
                                             and e.get("host_first8", "")[:2] == "%02x" % OP_RESET_HOOK
                                             for e in events):
                    reset_esp32(mon)    # the guest waits RESET_SETTLE_MS (2 s) for this
                    reset["done"] = True
                return (any(e.get("event") == "result" for e in events)
                        or dolphin.poll() is not None or qemu.poll() is not None)

            got = wait_for(progress, a.timeout, step=0.05)
            reset_done = reset["done"]
            results = [e for e in read_jsonl(trace, strict=False) if e.get("event") == "result"]
            verdict = results[-1] if results else None
            stage = "done" if got else "timeout"
            time.sleep(0.5)  # let the firmware print its last report
    finally:
        for p in (dolphin, qemu):
            if p and p.poll() is None:
                p.terminate()
                try:
                    p.wait(10)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait()
        qlog.close()
        dlog.close()
    events = read_jsonl(trace)
    firmware_log = read_text(usb, uart)
    checks, counts = cross_check(events, firmware_log, reset_done)
    if verdict is None:
        status, code = "NO_VERDICT", 2
    elif verdict.get("verdict") == "PASS" and all(ok for _, ok, _ in checks):
        status, code = "PASS", 0
    else:
        status, code = "FAIL", 1
    result = {
        "status": status,
        "stage": stage,
        "reset_sent": reset_done,
        "guest": verdict,
        "cross_checks": [{"what": w, "ok": ok, "detail": d} for w, ok, d in checks],
        "counts": counts,
        "seconds": round(time.time() - start, 2),
        "inputs": {"dol_sha256": sha256(a.dol), "dolphin_sha256": sha256(a.dolphin),
                   "qemu_sha256": sha256(a.qemu), "flash_sha256": sha256(a.flash), "hz": a.hz},
    }
    with open(os.path.join(out, "result.json"), "w") as f:
        json.dump(result, f, indent=1)
    print("AllTheFish P4 (Dolphin -> bridge -> QEMU firmware): %s (guest %s, %s checks; %s; %.1f s)"
          % (status, verdict and verdict.get("verdict"), verdict and verdict.get("checks"),
             ", ".join("%s %s" % (k, v) for k, v in counts.items()), result["seconds"]))
    for w, ok, d in checks:
        print("  %s %s%s" % ("ok  " if ok else "FAIL", w, "" if ok else "  (%s)" % d))
    if verdict and verdict.get("first_fail_line"):
        print("  first failing guest check: main.c line %d" % verdict["first_fail_line"])
    return code


if __name__ == "__main__":
    sys.exit(main())
