// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HW/EXI/EXI_DeviceAllTheFishSP2Test.h"

#include <cstdlib>
#include <string>

#include <fmt/format.h>

#include "Common/ChunkFile.h"
#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"

namespace ExpansionInterface
{
CEXIAllTheFishSP2Test::CEXIAllTheFishSP2Test(Core::System& system) : IEXIDevice(system)
{
  const char* env = std::getenv("ATF_SP2_TRACE");
  const std::string path =
      (env && *env) ? std::string(env) : File::GetUserPath(D_DUMP_IDX) + "AllTheFishSP2Test.jsonl";
  m_trace.Open(path, "ab");
  if (!m_trace.IsOpen())
    ERROR_LOG_FMT(EXPANSIONINTERFACE, "AllTheFish SP2 test mock: cannot open trace {}", path);
  else
    INFO_LOG_FMT(EXPANSIONINTERFACE, "AllTheFish SP2 test mock: trace {}", path);
  Trace("{\"event\":\"attach\",\"device\":\"AllTheFishSP2Test\",\"channel\":2,\"device_num\":0}");
}

u8 CEXIAllTheFishSP2Test::PatternByte(u32 lba, u32 index)
{
  return static_cast<u8>(lba * 31 + index * 7);
}

void CEXIAllTheFishSP2Test::Trace(const std::string& line)
{
  if (!m_trace.IsOpen())
    return;
  const std::string out = line + '\n';
  m_trace.WriteBytes(out.data(), out.size());
  m_trace.Flush();
}

void CEXIAllTheFishSP2Test::Note(const char* kind, u32 size)
{
  if (!m_ops.empty())
    m_ops += ',';
  m_ops += fmt::format("\"{}:{}\"", kind, size);
}

bool CEXIAllTheFishSP2Test::IsPresent() const
{
  return true;
}

// Mirrors the AllTheFish INT line (low while a read payload is ready). Dolphin overwrites
// channel 2's EXIINT from SP1, so hosts must not rely on it: the status byte carries the state.
bool CEXIAllTheFishSP2Test::IsInterruptSet()
{
  return m_state == STATE_READY;
}

void CEXIAllTheFishSP2Test::SetCS(int cs)
{
  const bool selected = cs != 0;
  if (selected == m_selected)
    return;
  m_selected = selected;
  if (selected)
    BeginSession();
  else
    EndSession();
}

void CEXIAllTheFishSP2Test::BeginSession()
{
  m_position = 0;
  m_ops.clear();
  if (m_state == STATE_READY && m_ready_reported)
  {
    m_session = Session::ReadPayload;
  }
  else if (m_write_armed)
  {
    m_session = Session::WritePayload;
    m_write_ok = true;
  }
  else
  {
    m_session = Session::Header;
    m_header_in.assign(kHeaderLength, 0);
    m_header_out = {0xA7, 0xF1, m_seq, m_state, m_write_result, 0, 0, 0};
  }
}

void CEXIAllTheFishSP2Test::EndSession()
{
  const u32 index = m_session_index++;
  const u32 bytes = m_position;
  std::string extra;
  switch (m_session)
  {
  case Session::Header:
  {
    const u8 op = m_header_in[0];
    const u32 count = m_header_in[1];
    const u32 lba = (u32(m_header_in[2]) << 24) | (u32(m_header_in[3]) << 16) |
                    (u32(m_header_in[4]) << 8) | m_header_in[5];
    extra = fmt::format(",\"kind\":\"header\",\"op\":{},\"count\":{},\"lba\":{},\"status\":\"{:02x}"
                        "{:02x}{:02x}{:02x}{:02x}\"",
                        op, count, lba, m_header_out[0], m_header_out[1], m_header_out[2],
                        m_header_out[3], m_header_out[4]);
    m_seq++;
    if (m_header_out[3] == STATE_READY)
      m_ready_reported = true;
    if (bytes != kHeaderLength)
    {
      extra += ",\"ignored\":\"length\"";
      break;
    }
    switch (op)
    {
    case OP_POLL:
      if (m_state == STATE_PREPARING && ++m_polls >= kReadyAfterPolls)
        m_state = STATE_READY;
      break;
    case OP_READ:
    case OP_WRITE:
      if (count == 0 || count > kMaxSectors || m_state != STATE_IDLE)
      {
        extra += ",\"ignored\":\"request\"";
        break;
      }
      m_count = count;
      m_lba = lba;
      if (op == OP_READ)
      {
        m_state = STATE_PREPARING;
        m_polls = 0;
      }
      else
      {
        m_write_armed = true;
      }
      break;
    case OP_REPORT:
      Trace(fmt::format(
          "{{\"event\":\"result\",\"verdict\":\"{}\",\"checks\":{},\"first_fail_line\":{}}}",
          count == 0 ? "PASS" : "FAIL", lba, (u32(m_header_in[6]) << 8) | m_header_in[7]));
      break;
    default:
      extra += ",\"ignored\":\"op\"";
      break;
    }
    break;
  }
  case Session::ReadPayload:
    extra = fmt::format(",\"kind\":\"read_payload\",\"lba\":{},\"expected\":{}", m_lba,
                        m_count * kSectorBytes);
    if (bytes >= m_count * kSectorBytes)
    {
      m_state = STATE_IDLE;
      m_ready_reported = false;
    }
    else
    {
      extra += ",\"short\":true";  // the payload stays ready for another try
    }
    break;
  case Session::WritePayload:
    extra = fmt::format(",\"kind\":\"write_payload\",\"lba\":{},\"expected\":{}", m_lba,
                        m_count * kSectorBytes);
    m_write_result = (m_write_ok && bytes == m_count * kSectorBytes) ? 1 : 2;
    m_write_armed = false;
    extra += fmt::format(",\"matched\":{}", m_write_result == 1 ? "true" : "false");
    break;
  }
  Trace(fmt::format("{{\"event\":\"session\",\"index\":{},\"bytes\":{},\"ops\":[{}]{}}}", index,
                    bytes, m_ops, extra));
}

void CEXIAllTheFishSP2Test::TransferByte(u8& byte)
{
  const u32 i = m_position++;
  switch (m_session)
  {
  case Session::Header:
    if (i < kHeaderLength)
    {
      m_header_in[i] = byte;
      byte = m_header_out[i];
    }
    else
    {
      byte = 0;
    }
    break;
  case Session::ReadPayload:
    byte = i < m_count * kSectorBytes ? PatternByte(m_lba, i) : 0;
    break;
  case Session::WritePayload:
    if (i >= m_count * kSectorBytes || byte != PatternByte(m_lba, i))
      m_write_ok = false;
    byte = 0;
    break;
  }
}

void CEXIAllTheFishSP2Test::ImmWrite(u32 data, u32 size)
{
  Note("imm_w", size);
  IEXIDevice::ImmWrite(data, size);
}

u32 CEXIAllTheFishSP2Test::ImmRead(u32 size)
{
  Note("imm_r", size);
  return IEXIDevice::ImmRead(size);
}

// A full-duplex exchange: each byte out of the host returns the device's byte in its place.
// (Dolphin's default ImmReadWrite does nothing.)
void CEXIAllTheFishSP2Test::ImmReadWrite(u32& data, u32 size)
{
  Note("imm_rw", size);
  u32 result = 0;
  for (u32 k = 0; k < size; ++k)
  {
    u8 byte = static_cast<u8>(data >> (24 - 8 * k));
    TransferByte(byte);
    result |= u32(byte) << (24 - 8 * k);
  }
  data = result;
}

void CEXIAllTheFishSP2Test::DMAWrite(u32 address, u32 size)
{
  Note("dma_w", size);
  IEXIDevice::DMAWrite(address, size);
}

void CEXIAllTheFishSP2Test::DMARead(u32 address, u32 size)
{
  Note("dma_r", size);
  IEXIDevice::DMARead(address, size);
}

void CEXIAllTheFishSP2Test::DoState(PointerWrap& p)
{
  p.Do(m_selected);
  p.Do(m_session);
  p.Do(m_position);
  p.Do(m_seq);
  p.Do(m_state);
  p.Do(m_write_result);
  p.Do(m_polls);
  p.Do(m_ready_reported);
  p.Do(m_count);
  p.Do(m_lba);
  p.Do(m_write_armed);
  p.Do(m_write_ok);
  p.Do(m_header_in);
  p.Do(m_header_out);
}
}  // namespace ExpansionInterface
