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
  - **Protocol.** The header comment has the full protocol. It is the qemu_esp32
    `firmware/exi-slave` fixture's two-phase protocol: an 8-byte header and status `A7 F1
    seq state`, then count × 512 bytes of the pattern `(LBA × 31 + i × 7) & 0xFF`. On top of
    that come write, poll and report operations, and a ready state in the status byte.
  - **Trace.** It writes every chip-select session to `ATF_SP2_TRACE` as JSON lines:
    operations and sizes, header fields, payload checks and the guest's verdict.
  - **Full duplex.** It implements immediate read-write as a real exchange. Dolphin's default
    `ImmReadWrite` does nothing.
- **The guest.** `guest/main.c`, built with devkitPPC and libogc (`guest/Makefile`), drives
  EXI channel 2, device 0 through libogc's EXI calls, which use the real EXI registers. It
  covers:
  - chip select;
  - immediate read-write of 1, 2, 3 and 4 bytes, and write-only and read-only sessions;
  - DMA reads (512 bytes, and 4 × 256 bytes in one select) and DMA writes, one matching and
    one deliberately corrupted;
  - transfer completion by polling the transfer-start bit (`EXI_Sync`);
  - readiness found by polling the status byte, never by an interrupt;
  - a short header that must be ignored, and ten repeated reads.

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
`IsInterruptSet()` still mirrors the AllTheFish INT line, for completeness. The qemu_esp32
fixture signals readiness only on INT, so the P4 bridge needs an explicit contract for this.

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
