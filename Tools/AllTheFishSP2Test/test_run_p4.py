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

READY = "exi-slave: ready, protocol v2 (SPI2 slave mode 0, CS 10 SCLK 12 IN 11 OUT 13, INT 14)"
POLL = bytes(8)


def hdr(op, count=0, lba=0):
    return bytes([op, count]) + lba.to_bytes(4, "big") + b"\0\0"


class Chain:
    """A synthetic bridge trace and firmware console, built as the firmware behaves."""

    def __init__(self):
        self.e, self.log, self.seq, self.i, self.result = [], [READY], 0, 0, 0

    def add(self, state, host, nbytes, armed=True):
        self.e.append({"event": "session", "index": self.i, "bytes": nbytes, "armed": armed,
                       "host_first8": host.hex(),
                       "slave_first8": ("a7f1%02x%02x%02x000000" % (self.seq & 0xFF, state, self.result))
                       if armed else "ff" * 8,
                       "bits": nbytes * 8 if armed else 0})
        self.i += 1
        if armed:
            self.seq += 1

    def read(self, lba, count, decline=None):
        self.add(0, hdr(0x10, count, lba), 8)
        for _ in range(3):
            self.add(1, POLL, 8)
        self.add(0, POLL, 8, armed=False)          # between transactions
        if decline == "decline":
            self.add(2, POLL, 8)
            self.log.append("exi-slave: ready payload declined: 64 bits")
        elif decline == "short":
            self.add(2, POLL, 8 + count * 256)
            self.log.append("exi-slave: ready payload declined: %d bits" % ((8 + count * 256) * 8))
        self.add(2, POLL, 8 + count * 512)
        self.log.append("exi-slave: read lba %d x%d: %d bits out, armed 900 us after the header"
                        % (lba, count, count * 4096))

    def write(self, lba, count, ok=True, decline=None):
        self.add(0, hdr(0x20, count, lba), 8)
        if decline == "decline":
            self.add(3, POLL, 8)
            self.log.append("exi-slave: write payload declined: 64 bits")
        n = count * 512 if decline != "short" else count * 256
        self.add(3, POLL, 8 + n)
        good = ok and decline != "short"
        self.result = 1 if good else 2
        self.log.append("exi-slave: write lba %d x%d: %d bits in, %s" % (
            lba, count, n * 8, "matched" if good else "mismatched (first at byte %d)" % (100 if decline != "short" else n)))
        self.add(0, POLL, 8)

    def refused(self, lba):
        self.add(0, hdr(0x10, 3, lba), 8)
        self.log.append("exi-slave: header ignored: op 10, count 3, state 0")
        for _ in range(8):
            self.add(0, POLL, 8)

    def reset(self):
        self.add(0, hdr(0x10, 1, 777), 8)
        self.add(1, POLL, 8)
        self.add(1, hdr(0xE1), 8)
        self.log.append("exi-slave: header ignored: op e1, count 0, state 1")
        self.log.append(READY)
        self.seq, self.result = 0, 0
        for _ in range(3):
            self.add(0, POLL, 8, armed=False)      # booting: 0xFF
        self.add(0, POLL, 8)
        self.read(777, 1)

    def report(self):
        self.add(0, hdr(0xE0, 0, 226), 8)
        self.log.append("exi-slave: header ignored: op e0, count 0, state 0")
        return self.e, "\n".join(self.log) + "\n"


def good_chain(with_reset=True):
    c = Chain()
    c.read(7, 2)
    c.read(42, 1, "decline")
    c.write(99, 1, decline="decline")
    c.write(100, 2, ok=False)
    c.read(55, 2, "short")
    c.write(103, 2, decline="short")
    c.refused(66)
    if with_reset:
        c.reset()
    return c.report()


def failed(events, log, reset_done=True):
    checks, _ = run_p4.cross_check(events, log, reset_done)
    return [w for w, ok, _ in checks if not ok]


def edit_log(log, old, new):
    assert old in log, old
    return log.replace(old, new, 1)


class CrossCheck(unittest.TestCase):
    def test_good_chain_passes(self):
        self.assertEqual(failed(*good_chain()), [])

    def test_good_chain_without_reset_passes(self):
        e, log = good_chain(with_reset=False)
        self.assertEqual(failed(e, log, reset_done=False), [])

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
        self.assertIn("the firmware's seq goes up by 1 per completed transaction (from 0 after a reset)",
                      failed(e, log))

    def test_firmware_served_another_lba(self):
        e, log = good_chain()
        self.assertIn("the firmware's reads are the reads the guest took, in order",
                      failed(e, edit_log(log, "read lba 42 ", "read lba 43 ")))

    def test_firmware_read_missing(self):
        e, log = good_chain()
        log = "\n".join(l for l in log.split("\n") if "read lba 7 " not in l)
        self.assertIn("the firmware's reads are the reads the guest took, in order", failed(e, log))

    def test_short_read_reported(self):
        e, log = good_chain()
        self.assertIn("every reported read is full length",
                      failed(e, edit_log(log, "x2: 8192 bits out", "x2: 4096 bits out")))

    def test_decline_not_seen_by_firmware(self):
        e, log = good_chain()
        self.assertIn("declines match: 8-byte ready sessions = the firmware's 64-bit declines",
                      failed(e, edit_log(log, "exi-slave: ready payload declined: 64 bits\n", "")))

    def test_short_read_not_kept_ready(self):
        e, log = good_chain()
        self.assertIn("short reads match: each one the firmware kept ready, at the bits the guest clocked",
                      failed(e, edit_log(log, "declined: 4160 bits", "declined: 4096 bits")))

    def test_short_read_taken_as_full(self):
        # the firmware logged the half-clocked payload as a delivered read
        e, log = good_chain()
        log = edit_log(log, "exi-slave: ready payload declined: 4160 bits",
                       "exi-slave: read lba 55 x2: 4096 bits out, armed 900 us after the header")
        self.assertIn("the firmware's reads are the reads the guest took, in order", failed(e, log))

    def test_firmware_wrote_another_lba(self):
        e, log = good_chain()
        self.assertIn("the firmware's writes are the guest's requests, in order",
                      failed(e, edit_log(log, "write lba 100 ", "write lba 101 ")))

    def test_write_bits_differ_from_the_session(self):
        e, log = good_chain()
        self.assertIn("the firmware took each write payload as clocked in its receiving session",
                      failed(e, edit_log(log, "x2: 8192 bits in", "x2: 4096 bits in")))

    def test_short_write_matched(self):
        e, log = good_chain()
        self.assertIn("every matched write is full length, and every short one mismatched",
                      failed(e, edit_log(log, "x2: 4096 bits in, mismatched (first at byte 512)",
                                         "x2: 4096 bits in, matched")))

    def test_status_reports_another_result(self):
        e, log = good_chain()
        self.assertIn("each write result the firmware logged is the one its next status reported",
                      failed(e, edit_log(log, "x1: 4096 bits in, matched", "x1: 4096 bits in, mismatched (first at byte 3)")))

    def test_write_decline_unseen(self):
        e, log = good_chain()
        self.assertIn("write declines match: 8-byte receiving sessions = the firmware's",
                      failed(e, edit_log(log, "exi-slave: write payload declined: 64 bits\n", "")))

    def test_refused_request_accepted(self):
        e, log = good_chain()
        self.assertIn("the refused request was ignored by the firmware, once",
                      failed(e, edit_log(log, "exi-slave: header ignored: op 10, count 3, state 0\n", "")))

    def test_other_header_ignored(self):
        e, log = good_chain()
        self.assertIn("no other header was ignored (the report at most once)",
                      failed(e, log + "exi-slave: header ignored: op 10, count 1, state 1\n"))

    def test_report_unseen_is_fine(self):
        e, log = good_chain()
        self.assertEqual(failed(e, edit_log(log, "exi-slave: header ignored: op e0, count 0, state 0\n", "")), [])

    def test_no_reboot_after_the_reset(self):
        e, log = good_chain()
        parts = log.split(READY + "\n")
        log = READY + "\n" + parts[1] + parts[2]
        self.assertIn("the reset: the firmware booted again, and answered idle with seq 0", failed(e, log))

    def test_seq_not_restarted_after_the_reset(self):
        e, log = good_chain()
        hook = [k for k, x in enumerate(e) if x["host_first8"].startswith("e1")][0]
        after = [x for x in e[hook + 1:] if x["armed"]][0]
        after["slave_first8"] = after["slave_first8"][:4] + "2a" + after["slave_first8"][6:]
        self.assertIn("the reset: the firmware booted again, and answered idle with seq 0", failed(e, log))

    def test_pending_read_delivered_before_the_reset(self):
        e, log = good_chain()
        log = edit_log(log, "exi-slave: header ignored: op e1",
                       "exi-slave: read lba 777 x1: 4096 bits out, armed 1 us after the header\n"
                       "exi-slave: header ignored: op e1")
        self.assertIn("the read pending at the reset was abandoned, never delivered before it", failed(e, log))

    def test_unexpected_reboot(self):
        e, log = good_chain(with_reset=False)
        self.assertIn("no reset: the firmware booted once", failed(e, log + READY + "\n", reset_done=False))


class TraceReading(unittest.TestCase):
    def test_polling_skips_a_bad_line_but_the_final_read_fails_on_it(self):
        import json
        import tempfile
        with tempfile.NamedTemporaryFile("w", suffix=".jsonl", delete=False) as f:
            f.write('{"event":"attach"}\n23,"x":1}\n{"event":"result"}\n')
        try:
            self.assertEqual(run_p4.read_jsonl(f.name, strict=False), [{"event": "attach"}, {"event": "result"}])
            with self.assertRaises(json.JSONDecodeError):
                run_p4.read_jsonl(f.name)
        finally:
            os.unlink(f.name)

    def test_a_partly_written_last_line_is_left_for_later(self):
        import tempfile
        with tempfile.NamedTemporaryFile("w", suffix=".jsonl", delete=False) as f:
            f.write('{"event":"attach"}\n{"event":"sess')
        try:
            self.assertEqual(run_p4.read_jsonl(f.name), [{"event": "attach"}])
        finally:
            os.unlink(f.name)


if __name__ == "__main__":
    unittest.main()
