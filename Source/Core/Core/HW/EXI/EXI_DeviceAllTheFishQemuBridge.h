// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// AllTheFish SP2 bridge to QEMU. HelaFaye fork only, test use, not for upstream (AllTheFish
// docs/engineering/TEST_IMPLEMENTATION_CHECKLIST.md, P4; contract in
// docs/engineering/sp2-p4-bridge-contract.md).
//
// On Serial Port 2 (EXI channel 2, device 0), selected only by Dolphin.Core.SerialPort2=16, it
// carries the guest's EXI traffic to qemu_esp32's esp32s3.exi-host (patch 0047), where the real
// ESP-IDF firmware runs as an emulated ESP32-S3 GP-SPI slave:
//   SetCS(1)                  -> "sel"            (one ESP32 transaction starts: CS low)
//   immediate and DMA bytes   -> "clk HZ HEX"     (the slave's bytes come back in their place)
//   SetCS(0)                  -> "desel", "int"   (CS high; the slave's TRANS_DONE; INT's level)
// One chip select is one ESP32 transaction (contract section 1). Bytes go in issue order,
// most significant bit first, with no swapping (section 2). The kind of EXI operation is
// recorded but never changes what QEMU sees (section 3). INT is traced, never delivered to the
// guest: hosts poll (section 4).
//
// It does not know the SP2 protocol, with one test hook: a session whose first byte is 0xE0
// (the AllTheFish test guest's report header) is also written to the trace as the run's
// verdict, as the P3 mock does: count 0 = PASS, LBA = checks, pad = first failing line.
//
// Configuration (environment):
//   ATF_SP2_BRIDGE  path of the exi-host chardev's Unix socket (required)
//   ATF_SP2_HZ      SPI clock for clk, default 27000000 (no timing is claimed: section 5)
//   ATF_SP2_TRACE   JSON-lines trace, default AllTheFishQemuBridge.jsonl in the dump directory
// If QEMU does not answer within 10 s, or the socket fails, the guest reads 0xFF (as from an
// unarmed slave) and the error is traced. Unix sockets only; on Windows it is not available.

#pragma once

#include <string>
#include <vector>

#include "Common/CommonTypes.h"
#include "Common/IOFile.h"
#include "Core/HW/EXI/EXI_Device.h"

class PointerWrap;

namespace ExpansionInterface
{
class CEXIAllTheFishQemuBridge : public IEXIDevice
{
public:
  explicit CEXIAllTheFishQemuBridge(Core::System& system);
  ~CEXIAllTheFishQemuBridge() override;

  void ImmWrite(u32 data, u32 size) override;
  u32 ImmRead(u32 size) override;
  void ImmReadWrite(u32& data, u32 size) override;
  void DMAWrite(u32 address, u32 size) override;
  void DMARead(u32 address, u32 size) override;
  bool IsPresent() const override;
  void SetCS(int cs) override;
  void DoState(PointerWrap& p) override;

private:
  bool Connect();
  // One command line to QEMU and its one-line answer; false (and the error traced) on failure
  bool Ask(const std::string& command, std::string* answer);
  // Clocks bytes through QEMU: out are the guest's bytes, in gets the slave's (0xFF on failure)
  void Clock(const u8* out, u8* in, u32 n, const char* kind);
  void Trace(const std::string& line);

  int m_fd = -1;
  std::string m_path;
  u64 m_hz = 27000000;
  std::string m_rx_buffer;

  bool m_selected = false;
  bool m_armed = false;
  u32 m_session_index = 0;
  u32 m_bytes = 0;
  std::string m_ops;
  std::string m_t_sel;
  std::vector<u8> m_first_out;  // the guest's first 8 bytes of the session
  std::vector<u8> m_first_in;   // the slave's first 8 bytes
  std::string m_error;

  File::IOFile m_trace;
};
}  // namespace ExpansionInterface
