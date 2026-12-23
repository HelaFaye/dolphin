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
