// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// AllTheFish SP2 test mock. HelaFaye fork only: a deterministic stand-in for the AllTheFish
// SP2 device on EXI channel 2, device 0, for host-side conformance tests (AllTheFish
// docs/engineering/TEST_IMPLEMENTATION_CHECKLIST.md, P3). It is not an emulation of the
// AllTheFish hardware and is not meant for upstream Dolphin.
//
// Protocol v2 (AllTheFish docs/engineering/sp2-p4-bridge-contract.md section 4, as qemu_esp32
// firmware/exi-slave speaks it). Every CS-framed session starts with an 8-byte full-duplex
// exchange: the host sends a header (op, count, LBA big-endian, 2 pad bytes) while the device
// sends its status: A7 F1 seq state wr 00 00 00.
//   seq   counts sessions (mod 256), as the exi-slave firmware does.
//   state 0 idle, 1 preparing, 2 payload ready.
//   wr    result of the last write payload (mock only): 0 none, 1 matched, 2 differed.
// Headers, in a session whose state is not ready:
//   op 0x00 poll: a preparing payload becomes ready after kReadyAfterPolls polls.
//   op 0x10 read: count (1-2) x 512 bytes; state 1, then 2.
//   op 0x20 write (mock only): the next session's bytes after its 8 status bytes are a
//     count x 512 payload, checked against the pattern; the result shows in wr.
//   op 0xE0 report (mock only): the guest's verdict, count = 0 pass / 1 fail, LBA = checks
//     run, the two pad bytes = the guest source line of its first failed check (0 if none).
// A session whose status says ready carries the payload right after the 8 status bytes: the
// host keeps CS asserted and clocks it in the same session. A host that deselects after 8
// bytes has declined it, and the next session carries it again. Its header is not acted on.
// Payloads use the exi-slave pattern: byte i is (LBA x 31 + i x 7) & 0xFF. A session shorter
// than 8 bytes is counted but ignored. Readiness is in the status byte, so a host can poll:
// Dolphin drives channel 2's EXI interrupt from SP1 (channel 0, device 2).
//
// Every session, operation and report is appended as one JSON object per line to the file
// named by ATF_SP2_TRACE, or to AllTheFishSP2Test.jsonl in Dolphin's dump directory.

#pragma once

#include <string>
#include <vector>

#include "Common/CommonTypes.h"
#include "Common/IOFile.h"
#include "Core/HW/EXI/EXI_Device.h"

class PointerWrap;

namespace ExpansionInterface
{
class CEXIAllTheFishSP2Test : public IEXIDevice
{
public:
  explicit CEXIAllTheFishSP2Test(Core::System& system);

  void ImmWrite(u32 data, u32 size) override;
  u32 ImmRead(u32 size) override;
  void ImmReadWrite(u32& data, u32 size) override;
  void DMAWrite(u32 address, u32 size) override;
  void DMARead(u32 address, u32 size) override;
  bool IsPresent() const override;
  void SetCS(int cs) override;
  bool IsInterruptSet() override;
  void DoState(PointerWrap& p) override;

  static constexpr u32 kHeaderLength = 8;
  static constexpr u32 kSectorBytes = 512;
  static constexpr u32 kMaxSectors = 2;
  static constexpr u32 kReadyAfterPolls = 3;

  enum Op : u8
  {
    OP_POLL = 0x00,
    OP_READ = 0x10,
    OP_WRITE = 0x20,
    OP_REPORT = 0xE0,
  };

  enum State : u8
  {
    STATE_IDLE = 0,
    STATE_PREPARING = 1,
    STATE_READY = 2,
    STATE_RECEIVING = 3,  // a write's payload is armed: the next session carries it
  };

  static u8 PatternByte(u32 lba, u32 index);

private:
  enum class Session : u8
  {
    Status,     // the 8 status bytes only
    ReadyRead,  // status (ready), then the read payload out
    WriteIn,    // status, then a write payload in
  };

  void TransferByte(u8& byte) override;
  void BeginSession();
  void EndSession();
  void Note(const char* kind, u32 size);
  void Trace(const std::string& line);

  // STATE_TO_SAVE
  bool m_selected = false;
  Session m_session = Session::Status;
  u32 m_position = 0;
  u8 m_seq = 0;
  u8 m_state = STATE_IDLE;
  u8 m_write_result = 0;
  u32 m_polls = 0;
  u32 m_count = 0;
  u32 m_lba = 0;
  bool m_write_ok = true;
  std::vector<u8> m_header_in;
  std::vector<u8> m_header_out;

  // Per-session record for the trace (not saved in savestates)
  u32 m_session_index = 0;
  std::string m_ops;

  File::IOFile m_trace;
};
}  // namespace ExpansionInterface
