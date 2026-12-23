// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// AllTheFish SP2 test mock. HelaFaye fork only: a deterministic stand-in for the AllTheFish
// SP2 device on EXI channel 2, device 0, for host-side conformance tests (AllTheFish
// docs/engineering/TEST_IMPLEMENTATION_CHECKLIST.md, P3). It is not an emulation of the
// AllTheFish hardware and is not meant for upstream Dolphin.
//
// Protocol (CS-framed sessions; every byte is a full-duplex exchange):
//   Header session, 8 bytes in: op, count, LBA (big-endian u32), 2 pad bytes.
//     Bytes out at the same time: A7 F1 seq state wr 00 00 00.
//       seq   counts header sessions (mod 256), as the qemu_esp32 exi-slave fixture does.
//       state 0 idle, 1 preparing, 2 payload ready.
//       wr    result of the last write payload: 0 none, 1 matched, 2 differed.
//     op 0x00 poll: nothing else; a preparing payload becomes ready after kReadyAfterPolls polls.
//     The payload session starts only after a header session has reported state 2, so a host
//     always sees "ready" before it clocks the payload.
//     op 0x10 read: count (1-2) x 512 bytes; state 1, then 2.
//     op 0x20 write: count (1-2) x 512 bytes; the next session's input is checked.
//     op 0xE0 report: the guest's verdict, count = 0 pass / 1 fail, LBA = checks run, the two
//       pad bytes = the guest source line of its first failed check (0 if none).
//   Payload session (after a read is ready, or after a write header): count x 512 bytes.
//     Read and write payloads use the exi-slave pattern: byte i is (LBA x 31 + i x 7) & 0xFF.
//   Unlike the exi-slave fixture, readiness is reported in the status byte, so a host can
//   poll it: Dolphin drives channel 2's EXI interrupt from SP1 (channel 0, device 2).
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
  };

  static u8 PatternByte(u32 lba, u32 index);

private:
  enum class Session : u8
  {
    Header,
    ReadPayload,
    WritePayload,
  };

  void TransferByte(u8& byte) override;
  void BeginSession();
  void EndSession();
  void Note(const char* kind, u32 size);
  void Trace(const std::string& line);

  // STATE_TO_SAVE
  bool m_selected = false;
  Session m_session = Session::Header;
  u32 m_position = 0;
  u8 m_seq = 0;
  u8 m_state = STATE_IDLE;
  u8 m_write_result = 0;
  u32 m_polls = 0;
  bool m_ready_reported = false;
  u32 m_count = 0;
  u32 m_lba = 0;
  bool m_write_armed = false;
  bool m_write_ok = true;
  std::vector<u8> m_header_in;
  std::vector<u8> m_header_out;

  // Per-session record for the trace (not saved in savestates)
  u32 m_session_index = 0;
  std::string m_ops;

  File::IOFile m_trace;
};
}  // namespace ExpansionInterface
