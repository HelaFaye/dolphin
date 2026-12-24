#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Unit tests for run_p4.cross_check on synthetic traces (HelaFaye fork only).

Each fault is one the guest's own checks need not see; the cross-check must catch it.
    python3 Tools/AllTheFishSP2Test/test_run_p4.py
"""
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import run_p4  # noqa: E402


def session(index, seq, state, host, nbytes, armed=True, bits=None):
    return {"event": "session", "index": index, "bytes": nbytes, "armed": armed,
            "host_first8": host.hex(), "slave_first8": "a7f1%02x%02x00000000" % (seq & 0xFF, state),
            "bits": nbytes * 8 if bits is None else bits}


def good_chain():
    """Two reads (the second declined once), as the firmware and the bridge see them."""
    e, log, seq, i = [], [], 0, 0

    def add(state, host, nbytes):
        nonlocal seq, i
        e.append(session(i, seq, state, host, nbytes))
        seq += 1
        i += 1

    poll = bytes([0x01, 0, 0, 0, 0, 0, 0, 0])
    for lba, count, decline in ((7, 2, False), (42, 1, True)):
        add(0, bytes([0x10, count]) + lba.to_bytes(4, "big") + b"\0\0", 8)  # request
        for _ in range(3):
            add(1, poll, 8)  # preparing
        e.append(session(i, 0, 0, poll, 8, armed=False))  # between transactions
        i += 1
        if decline:
            add(2, poll, 8)
            log.append("exi-slave: ready payload declined: 64 bits")
        add(2, poll, 8 + count * 512)
        log.append("exi-slave: read lba %d x%d: %d bits out, armed 900 us after the header"
                   % (lba, count, count * 4096))
    # Writes: one matched after a decline, one mismatched; the result shows in the next status
    result = 0
    for lba, count, ok, decline in ((99, 1, True, True), (100, 2, False, False)):
        e.append(session(i, seq, 0, bytes([0x20, count]) + lba.to_bytes(4, "big") + b"\0\0", 8))
        e[-1]["slave_first8"] = e[-1]["slave_first8"][:8] + "%02x" % result + e[-1]["slave_first8"][10:]
        seq += 1
        i += 1
        if decline:
            add(3, poll, 8)
            log.append("exi-slave: write payload declined: 64 bits")
        add(3, poll, 8 + count * 512)
        result = 1 if ok else 2
        log.append("exi-slave: write lba %d x%d: %d bits in, %s" % (lba, count, count * 4096,
                   "matched" if ok else "mismatched (first at byte 100)"))
        e.append(session(i, seq, 0, poll, 8))
        e[-1]["slave_first8"] = e[-1]["slave_first8"][:8] + "%02x" % result + e[-1]["slave_first8"][10:]
        seq += 1
        i += 1
    add(0, bytes([0xE0, 0, 0, 0, 0, 193, 0, 0]), 8)
    log.append("exi-slave: header ignored: op e0, count 0, state 0")
    return e, "\n".join(log) + "\n"


def failed(events, log):
    checks, _ = run_p4.cross_check(events, log)
    return [w for w, ok, _ in checks if not ok]


class CrossCheck(unittest.TestCase):
    def test_good_chain_passes(self):
        self.assertEqual(failed(*good_chain()), [])

    def test_bridge_error(self):
        e, log = good_chain()
        e[3]["error"] = "no answer from QEMU within 10 s"
        self.assertIn("the bridge traced no errors", failed(e, log))

    def test_bad_magic(self):
        e, log = good_chain()
        e[1]["slave_first8"] = "ffff" + e[1]["slave_first8"][4:]
        self.assertIn("every armed session got A7 F1", failed(e, log))

    def test_bytes_lost_in_qemu(self):
        e, log = good_chain()
        e[2]["bits"] = 32
        self.assertIn("QEMU took every byte clocked into the armed slave", failed(e, log))

    def test_seq_skips(self):
        e, log = good_chain()
        e[2]["slave_first8"] = e[2]["slave_first8"][:4] + "63" + e[2]["slave_first8"][6:]
        self.assertIn("the firmware's seq goes up by 1 per completed transaction", failed(e, log))

    def test_firmware_served_another_lba(self):
        e, log = good_chain()
        self.assertIn("the firmware's reads are the guest's requests, in order",
                      failed(e, log.replace("read lba 42 ", "read lba 43 ")))

    def test_firmware_read_missing(self):
        e, log = good_chain()
        log = "\n".join(l for l in log.split("\n") if "lba 7 " not in l)
        self.assertIn("the firmware's reads are the guest's requests, in order", failed(e, log))

    def test_short_read_reported(self):
        e, log = good_chain()
        self.assertIn("every reported read is full length",
                      failed(e, log.replace("x2: 8192 bits", "x2: 4096 bits")))

    def test_payload_size_mismatch(self):
        e, log = good_chain()
        ready = [s for s in e if s["slave_first8"][6:8] == "02" and s["bytes"] > 8][0]
        ready["bytes"] -= 512
        ready["bits"] = ready["bytes"] * 8
        self.assertIn("each payload was taken in a ready session of its size", failed(e, log))

    def test_decline_not_seen_by_firmware(self):
        e, log = good_chain()
        self.assertIn("declines match: 8-byte ready sessions = the firmware's 64-bit declines",
                      failed(e, log.replace("exi-slave: ready payload declined: 64 bits\n", "")))

    def test_other_header_ignored(self):
        e, log = good_chain()
        log += "exi-slave: header ignored: op 10, count 1, state 1\n"
        self.assertIn("no header was ignored but the guest's report", failed(e, log))

    def test_firmware_wrote_another_lba(self):
        e, log = good_chain()
        self.assertIn("the firmware's writes are the guest's requests, in order, at full length",
                      failed(e, log.replace("write lba 100 ", "write lba 101 ")))

    def test_write_short_in_firmware(self):
        e, log = good_chain()
        self.assertIn("the firmware's writes are the guest's requests, in order, at full length",
                      failed(e, log.replace("x2: 8192 bits in", "x2: 4096 bits in")))

    def test_write_payload_wrong_size(self):
        e, log = good_chain()
        w = [x for x in e if x["slave_first8"][6:8] == "03" and x["bytes"] > 8][1]
        w["bytes"] -= 512
        w["bits"] = w["bytes"] * 8
        self.assertIn("each write payload went out in a receiving session of its size", failed(e, log))

    def test_status_reports_another_result(self):
        e, log = good_chain()
        self.assertIn("each write result the firmware logged is the one its next status reported",
                      failed(e, log.replace("bits in, matched", "bits in, mismatched (first at byte 3)")))

    def test_write_decline_unseen(self):
        e, log = good_chain()
        self.assertIn("write declines match: 8-byte receiving sessions = the firmware's",
                      failed(e, log.replace("exi-slave: write payload declined: 64 bits\n", "")))

    def test_report_unseen_is_fine(self):
        e, log = good_chain()
        self.assertEqual(failed(e, log.replace("exi-slave: header ignored: op e0, count 0, state 0\n", "")), [])


if __name__ == "__main__":
    unittest.main()
