# AllTheFish SP2 conformance test (HelaFaye fork only)

**Fork-only test code.** Upstream Dolphin does not accept AI-assisted contributions
(`AGENTS.md`, `Contributing.md`). Nothing here is to be submitted upstream.

This is P3 of AllTheFish's test plan (`docs/engineering/TEST_IMPLEMENTATION_CHECKLIST.md` in
HelaFaye/AllTheFish). The GameCube side of the AllTheFish SP2 interface is tested against
Dolphin's real EXI controller and device dispatch, with a deterministic mock in place of the
AllTheFish hardware and no ESP32 model involved.

## Parts

- **The mock.** `Source/Core/Core/HW/EXI/EXI_DeviceAllTheFishSP2Test.{h,cpp}` adds the EXI
  device type `AllTheFishSP2Test` (value 15). It is selected only through
  `Dolphin.Core.SerialPort2=15`, and the Qt settings do not offer it.
  - **Protocol.** The header comment has the full protocol. It is protocol v2, as qemu_esp32
    `firmware/exi-slave` speaks it (`exi-slave-2`, qemu_esp32 `98b78b9`): every session opens
    with an 8-byte header/status exchange, `A7 F1 seq state`. A read is ready after 3 polls,
    and the ready session carries the count × 512-byte payload of the pattern
    `(LBA × 31 + i × 7) & 0xFF` right after the status, in the same chip select. A host may
    decline it by deselecting after 8 bytes. Write and report operations are mock-only.
  - **Trace.** It writes every chip-select session to `ATF_SP2_TRACE` as JSON lines:
    operations and sizes, header fields, payload checks and the guest's verdict.
  - **Full duplex.** It implements immediate read-write as a real exchange. Dolphin's default
    `ImmReadWrite` does nothing.
- **The guest.** `guest/main.c`, built with devkitPPC and libogc (`guest/Makefile`), drives
  EXI channel 2, device 0 through libogc's EXI calls, which use the real EXI registers. It
  covers:
  - chip select, and the sequence number of every session;
  - immediate read-write of 1, 2, 3 and 4 bytes, and write-only and read-only sessions;
  - the status and the payload under one select, the payload by DMA (512 bytes, or 4 × 256)
    or by 4-byte immediates;
  - DMA writes, one matching and one deliberately corrupted;
  - transfer completion by polling the transfer-start bit (`EXI_Sync`);
  - readiness found by polling the status byte, never by an interrupt;
  - two declined ready payloads, a short session that must be ignored, and twelve reads.

  Every wait is bounded by a poll limit (64) and a 100 ms timeout.
- **The runner.** `run_test.py` starts `dolphin-emu-nogui` headless: Null video, HLE audio, a
  throwaway user folder and the mock on SP2. It waits a bounded time for the verdict, stops
  Dolphin and checks that the trace shows every operation type above. It writes
  `result.json` with the status, the coverage and the SHA-256 of the guest and the Dolphin
  binary, and exits 0 for pass, 1 for fail and 2 for no verdict.

## P4: the QEMU bridge

`Source/Core/Core/HW/EXI/EXI_DeviceAllTheFishQemuBridge.{h,cpp}` adds the EXI device type
`AllTheFishQemuBridge` (value 16), selected only through `Dolphin.Core.SerialPort2=16`. It
carries the guest's SP2 traffic to qemu_esp32's `esp32s3.exi-host` (patch 0047), where the
real ESP-IDF firmware runs as an emulated ESP32-S3 GP-SPI slave. This follows AllTheFish's
`docs/engineering/sp2-p4-bridge-contract.md`.

- **Mapping.** Select sends `sel`. Every immediate or DMA byte sends `clk HZ HEX`, and the
  slave's bytes come back in their place. Deselect sends `desel`, then `int`. One chip select
  is one ESP32 transaction.
- **Configuration** (environment):
  - `ATF_SP2_BRIDGE`: the exi-host chardev's Unix socket;
  - `ATF_SP2_HZ`: the clock; default 27 MHz, and no timing is claimed;
  - `ATF_SP2_TRACE`: the JSON-lines trace. Per session it records the operations, QEMU's armed
    flag, the first 8 bytes each way, the bits at deselect, QEMU's virtual times and INT's
    level afterwards.
- **Protocol knowledge.** None, except one test hook: a session that starts with `0xE0` (the
  guest's report header) is also written to the trace as the verdict.
- **Failures.** If QEMU doesn't answer within 10 s, or there is no socket, the guest reads 0xFF,
  as from an unarmed slave, and the error is traced.
- **Platforms.** Unix sockets only.

**The P4 guest** is `make -C guest p4`, giving `sp2test-p4.dol`, built with `-DATF_P4`:
- the same reads as the P3 guest: by DMA and by immediates, with two declines;
- requests retried while the slave is between transactions, with a 100 µs pause and within
  2 s;
- seq checked as the firmware counts it: up by at least 1 and at most the sessions since;
- writes by DMA, the same as P3: matching and corrupted, 1 and 2 sectors, and one declined
  once first;
- no mock-only short session.

**The runner** is `run_p4.py`. It starts QEMU with the firmware and waits for the ready line,
then starts Dolphin with the bridge and the P4 guest. Once the verdict reaches the trace, it
stops both and checks the two sides against each other, not only the guest's word:
- the bridge traced no errors;
- every armed session got `A7 F1`, and QEMU took every byte;
- seq goes up by 1 per completed transaction;
- the firmware's reported reads are the guest's requests, by LBA and count, in order, and at
  full length;
- each payload was taken in a ready session of its size;
- the declines match;
- no header was ignored except the report.

It writes `result.json` with the verdict, the checks, counts and input hashes, and keeps the
trace and the consoles. Exit status: 0 pass, 1 fail, 2 no verdict.

```
python3 run_p4.py --dolphin dolphin-emu-nogui --dol guest/sp2test-p4.dol \
    --qemu qemu-system-xtensa --qemu-bios BIOSDIR --flash exi-slave/flash.bin --out results/
```

`test_run_p4.py` runs 12 unit tests of the cross-checks on synthetic traces. Each fault in them
is one the guest need not see: a bridge error, wrong magic, bytes lost in QEMU, a seq skip,
another LBA served, a missing read, a short read, a payload of the wrong size, an unseen
decline, and another header ignored.

Local results for the runner, 2026-12-24: 6 of 6 passes in about 4 s each. A wrong-payload
guest gives FAIL (exit 1); blank flash, so no firmware, gives NO_VERDICT (exit 2).

**A run by hand.** Boot qemu_esp32's `firmware/exi-slave` (protocol v2) with
`-chardev socket,id=exi,path=SOCK,server=on,wait=off -device esp32s3.exi-host,chardev=exi,spi=2,int-pin=14 -icount shift=2,sleep=off`.
Wait for `exi-slave: ready, protocol v2`. Then start `dolphin-emu-nogui` with
`-C Dolphin.Core.SerialPort2=16`, `ATF_SP2_BRIDGE=SOCK` and the P4 guest.

**Local results**, 2026-12-24:
- three runs: PASS with 193 guest checks each. The firmware reported 12 of 12 full-length reads
  and 2 declines at 64 bits; there were no bridge errors.
- Between 688 and 969 sessions found the slave between transactions. That count varies,
  because Dolphin and QEMU share no clock; the results do not.
- A guest expecting the wrong payload fails at its payload check. With no QEMU behind the
  bridge, the guest fails.

The run is a pass only for the emulated chain: this firmware, this ESP32-S3 model and
Dolphin's EXI. It is not a claim about a console, a board or timing.

## Why the guest polls

Dolphin drives channel 2's EXI interrupt from SP1, channel 0 device 2
(`ExpansionInterfaceManager::UpdateInterrupts`). An SP2 device's own interrupt line only
counts while it is selected, and is overwritten on the next update. So the mock reports
readiness in its status byte, and the guest never relies on an interrupt. The mock's
`IsInterruptSet()` still mirrors the AllTheFish INT line, for completeness. This is why
protocol v2 exists: the qemu_esp32 fixture used to signal readiness only on INT, and now
reports it in the status as the mock does, so the P4 bridge's guest can poll either one.

## Build and run

```sh
cmake -S . -B build -G Ninja -DENABLE_QT=OFF -DENABLE_NOGUI=ON -DENABLE_HEADLESS=ON \
  -DENABLE_TESTS=OFF -DENABLE_X11=OFF -DENABLE_EGL=OFF -DENABLE_VULKAN=OFF ...
ninja -C build dolphin-emu-nogui
make -C Tools/AllTheFishSP2Test/guest          # in the devkitpro/devkitppc image
Tools/AllTheFishSP2Test/run_test.py --dolphin build/Binaries/dolphin-emu-nogui \
  --dol Tools/AllTheFishSP2Test/guest/sp2test.dol --out results
```

## What a pass shows, and what it does not

- **A pass shows** that a libogc host driver can carry out the SP2 protocol over Dolphin's
  emulated EXI channel 2, device 0, by polling, with these transfer types.
- **It does not show** anything about the AllTheFish hardware or firmware: the mock stands in
  for both. Nor does it show real console EXI timing, or how Swiss or any game uses SP2.

## Writes (2026-12-24)

Protocol v2's writes now run against the mock (P3) and the real firmware (P4,
qemu_esp32 `exi-slave-3`):
- **The request** is `0x20` with count 1–2, from idle. It takes the state to 3 (receiving).
- **The payload:** a host that reads state 3 clocks count × 512 bytes in the same select.
- **Declining:** a host that deselects after 8 bytes declines, and the write stays armed.
- **The result** is in status byte 4 of every later status: 1 if it matched the pattern, 2 if
  it didn't or was short.

The mock gains state 3 and write declines to match.

The guest, in both builds, writes:
- LBA 99, matching;
- LBA 100, corrupted at byte 100;
- LBA 101, declined once first;
- LBA 102, 2 sectors.

P3 requires that coverage, and that every write session shows state 3. `run_p4.py` adds four
write cross-checks, and `test_run_p4.py` adds five write faults (17 tests in all):
- the firmware's writes are the guest's requests, in order, at full length;
- each payload went out in a receiving session of its size;
- each logged result is the one the next status reported;
- the write declines match on both sides.

Local, 2026-12-24:
- P3: PASS, 228 checks; the negative guest fails.
- P4 against `exi-slave-3`, built with ESP-IDF v6.1.1: 3 of 3 PASS, 226 checks, every cross-check.

## Failure paths (2026-12-24, local; not yet in AllTheFish CI)

New scenarios, with the mock (P3) and the firmware (P4):
- **Short transfers.** A read clocked halfway (status plus half the payload, then CS high) is
  kept ready and taken in full later. A write cut short is reported mismatched, and the next
  write is fine.
- **A refused request.** A read of 3 sectors, over the maximum, leaves the status idle. The
  guest's wait for ready ends at its bound.
- **A reset with a read pending** (P4 only). The guest sends the test-hook header `0xE1`, and
  `run_p4.py` resets the ESP32 through QEMU's monitor (`system_reset`) once the bridge traces
  it. The guest must then see the device idle with seq 0 and no write result, and a fresh read
  must work. Silence before that isn't required: the device may be back before the guest's
  2 s settle ends.

The runner's cross-checks (25 unit tests) add:
- short reads at the bits clocked;
- every matched write at full length, every short write mismatched;
- the refused request ignored exactly once;
- the reset: two boots, seq 0 after, the pending read abandoned and never delivered.

The trace reader now leaves a partly written last line for the next read. The new 50 ms
polling for the reset hook had exposed a crash on such a line.

**Local results:**
- P3: PASS, 271 checks.
- P4, 21 runs in all:
  - 18 passed, guest and cross-checks;
  - 1 crashed on the trace-reader bug above, since fixed;
  - 2 had one firmware console line missing, failing a cross-check. The first of these was
    also the run whose guest required silence after the reset, an expectation since dropped.
  - A diagnostic build counted failed `printf`s: in the second, one `printf` failed (`EIO`),
    exactly where the line went missing.

**The cause:** ESP-IDF's USB-Serial-JTAG console drops all output while its connection
monitor thinks no host is attached. The monitor decides that when at least 4 FreeRTOS ticks
pass with no SOF. `SysTickIsrHandler` in `freertos/port_systick.c` runs late ticks back to
back, and only the first can see a fresh SOF. So a core whose tick interrupt is serviced 4 ms
or more late reads as an unplug.

Why that happens in emulation, and only under Dolphin's load, is not established. The
hypothesis is QEMU's scheduling of the two emulated cores. Until it is fixed, a P4 run, the
existing one included, can lose a console line and fail a cross-check.

**With qemu_esp32's UART-report fixture** (`3492d3d`, reports on UART0), 40 P4 runs:
- no firmware report was lost in any;
- runs 1–20 used the old trace polling: 19 passed, and 1 crashed reading a line mid-write;
- runs 21–40 used the fixed polling (`0a7a2d6`): 20 of 20 passed.

`0a7a2d6`'s commit message says "40/40 after the change"; the right figure is 20 of 20.
