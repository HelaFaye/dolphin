// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HW/EXI/EXI_DeviceAllTheFishQemuBridge.h"

#include <cstdlib>
#include <cstring>
#include <string>

#ifndef _WIN32
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include <fmt/format.h>

#include "Common/ChunkFile.h"
#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Core/HW/Memmap.h"
#include "Core/System.h"

namespace ExpansionInterface
{
namespace
{
std::string Hex(const u8* p, size_t n)
{
  std::string s;
  s.reserve(n * 2);
  for (size_t i = 0; i < n; ++i)
    s += fmt::format("{:02x}", p[i]);
  return s;
}

bool Unhex(const std::string& hex, u8* out, size_t n)
{
  if (hex.size() != n * 2)
    return false;
  for (size_t i = 0; i < n; ++i)
  {
    char* end = nullptr;
    const std::string pair = hex.substr(i * 2, 2);
    const unsigned long v = std::strtoul(pair.c_str(), &end, 16);
    if (end != pair.c_str() + 2)
      return false;
    out[i] = static_cast<u8>(v);
  }
  return true;
}

// The value after "t=" in an exi-host answer, or "" if absent
std::string VirtualTime(const std::string& answer)
{
  const size_t at = answer.rfind(" t=");
  return at == std::string::npos ? std::string() : answer.substr(at + 3);
}
}  // namespace

CEXIAllTheFishQemuBridge::CEXIAllTheFishQemuBridge(Core::System& system) : IEXIDevice(system)
{
  const char* trace = std::getenv("ATF_SP2_TRACE");
  const std::string trace_path = (trace && *trace) ?
                                     std::string(trace) :
                                     File::GetUserPath(D_DUMP_IDX) + "AllTheFishQemuBridge.jsonl";
  m_trace.Open(trace_path, "ab");
  if (const char* hz = std::getenv("ATF_SP2_HZ"); hz && *hz)
    m_hz = std::strtoull(hz, nullptr, 10);
  if (const char* path = std::getenv("ATF_SP2_BRIDGE"); path && *path)
    m_path = path;
  const bool connected = Connect();
  Trace(fmt::format("{{\"event\":\"attach\",\"device\":\"AllTheFishQemuBridge\",\"channel\":2,"
                    "\"device_num\":0,\"socket\":\"{}\",\"hz\":{},\"connected\":{}{}}}",
                    m_path, m_hz, connected ? "true" : "false",
                    m_error.empty() ? "" : fmt::format(",\"error\":\"{}\"", m_error)));
  m_error.clear();
}

CEXIAllTheFishQemuBridge::~CEXIAllTheFishQemuBridge()
{
#ifndef _WIN32
  if (m_fd >= 0)
    close(m_fd);
#endif
}

bool CEXIAllTheFishQemuBridge::Connect()
{
#ifdef _WIN32
  m_error = "Unix sockets only";
  return false;
#else
  if (m_path.empty())
  {
    m_error = "ATF_SP2_BRIDGE is not set";
    ERROR_LOG_FMT(EXPANSIONINTERFACE, "AllTheFish QEMU bridge: {}", m_error);
    return false;
  }
  sockaddr_un addr{};
  if (m_path.size() >= sizeof(addr.sun_path))
  {
    m_error = "socket path too long";
    return false;
  }
  m_fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (m_fd < 0)
  {
    m_error = "socket() failed";
    return false;
  }
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, m_path.c_str(), m_path.size() + 1);
  if (connect(m_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
  {
    m_error = fmt::format("connect({}) failed", m_path);
    ERROR_LOG_FMT(EXPANSIONINTERFACE, "AllTheFish QEMU bridge: {}", m_error);
    close(m_fd);
    m_fd = -1;
    return false;
  }
  timeval tv{};
  tv.tv_sec = 10;
  setsockopt(m_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  INFO_LOG_FMT(EXPANSIONINTERFACE, "AllTheFish QEMU bridge: connected to {}", m_path);
  return true;
#endif
}

bool CEXIAllTheFishQemuBridge::Ask(const std::string& command, std::string* answer)
{
#ifdef _WIN32
  return false;
#else
  if (m_fd < 0)
  {
    if (m_error.empty())
      m_error = "not connected";
    return false;
  }
  const std::string line = command + "\n";
  size_t sent = 0;
  while (sent < line.size())
  {
    const ssize_t k = send(m_fd, line.data() + sent, line.size() - sent, 0);
    if (k <= 0)
    {
      m_error = "send failed";
      return false;
    }
    sent += static_cast<size_t>(k);
  }
  for (;;)
  {
    const size_t nl = m_rx_buffer.find('\n');
    if (nl != std::string::npos)
    {
      *answer = m_rx_buffer.substr(0, nl);
      m_rx_buffer.erase(0, nl + 1);
      if (answer->rfind("ok", 0) != 0 && answer->rfind("int", 0) != 0)
      {
        m_error = "QEMU answered: " + *answer;
        return false;
      }
      return true;
    }
    char buf[4096];
    const ssize_t k = recv(m_fd, buf, sizeof(buf), 0);
    if (k <= 0)
    {
      m_error = k == 0 ? "QEMU closed the socket" : "no answer from QEMU within 10 s";
      return false;
    }
    m_rx_buffer.append(buf, static_cast<size_t>(k));
  }
#endif
}

void CEXIAllTheFishQemuBridge::Trace(const std::string& line)
{
  if (!m_trace.IsOpen())
    return;
  const std::string out = line + '\n';
  m_trace.WriteBytes(out.data(), out.size());
  m_trace.Flush();
}

bool CEXIAllTheFishQemuBridge::IsPresent() const
{
  return true;
}

void CEXIAllTheFishQemuBridge::SetCS(int cs)
{
  const bool selected = cs != 0;
  if (selected == m_selected)
    return;
  m_selected = selected;
  std::string answer;
  if (selected)
  {
    m_bytes = 0;
    m_ops.clear();
    m_first_out.clear();
    m_first_in.clear();
    m_error.clear();
    m_armed = false;
    m_t_sel.clear();
    if (Ask("sel", &answer))
    {
      m_armed = answer.rfind("ok 1", 0) == 0;
      m_t_sel = VirtualTime(answer);
    }
    return;
  }

  std::string bits, t_desel, int_level;
  if (Ask("desel", &answer))
  {
    const size_t sp = answer.find(' ', 3);
    bits = answer.substr(3, sp == std::string::npos ? std::string::npos : sp - 3);
    t_desel = VirtualTime(answer);
  }
  if (Ask("int", &answer) && answer.size() >= 5)
    int_level = answer.substr(4, 1);

  const u32 index = m_session_index++;
  Trace(fmt::format("{{\"event\":\"session\",\"index\":{},\"bytes\":{},\"ops\":[{}],\"armed\":{},"
                    "\"host_first8\":\"{}\",\"slave_first8\":\"{}\",\"bits\":{},\"t_sel_ns\":{},"
                    "\"t_desel_ns\":{},\"int_after\":{}{}}}",
                    index, m_bytes, m_ops, m_armed ? "true" : "false",
                    Hex(m_first_out.data(), m_first_out.size()),
                    Hex(m_first_in.data(), m_first_in.size()), bits.empty() ? "null" : bits,
                    m_t_sel.empty() ? "null" : m_t_sel, t_desel.empty() ? "null" : t_desel,
                    int_level.empty() ? "null" : int_level,
                    m_error.empty() ? "" : fmt::format(",\"error\":\"{}\"", m_error)));

  // Test hook: the AllTheFish test guest's report header (op 0xE0) is the run's verdict
  if (m_first_out.size() == 8 && m_first_out[0] == 0xE0)
  {
    const u32 checks = (u32(m_first_out[2]) << 24) | (u32(m_first_out[3]) << 16) |
                       (u32(m_first_out[4]) << 8) | m_first_out[5];
    Trace(fmt::format(
        "{{\"event\":\"result\",\"verdict\":\"{}\",\"checks\":{},\"first_fail_line\":{}}}",
        m_first_out[1] == 0 ? "PASS" : "FAIL", checks,
        (u32(m_first_out[6]) << 8) | m_first_out[7]));
  }
}

void CEXIAllTheFishQemuBridge::Clock(const u8* out, u8* in, u32 n, const char* kind)
{
  if (!m_ops.empty())
    m_ops += ',';
  m_ops += fmt::format("\"{}:{}\"", kind, n);
  std::memset(in, 0xFF, n);
  if (n == 0)
    return;
  std::string answer;
  if (m_selected && Ask(fmt::format("clk {} {}", m_hz, Hex(out, n)), &answer))
  {
    // "ok HEX t=T"
    const size_t sp = answer.find(' ', 3);
    const std::string hex = answer.substr(3, sp == std::string::npos ? std::string::npos : sp - 3);
    if (!Unhex(hex, in, n))
    {
      m_error = "bad clk answer";
      std::memset(in, 0xFF, n);
    }
  }
  for (u32 i = 0; i < n && m_first_out.size() < 8; ++i)
  {
    m_first_out.push_back(out[i]);
    m_first_in.push_back(in[i]);
  }
  m_bytes += n;
}

void CEXIAllTheFishQemuBridge::ImmWrite(u32 data, u32 size)
{
  u8 out[4] = {}, in[4];
  for (u32 k = 0; k < size; ++k)
    out[k] = static_cast<u8>(data >> (24 - 8 * k));
  Clock(out, in, size, "imm_w");
}

u32 CEXIAllTheFishQemuBridge::ImmRead(u32 size)
{
  u8 out[4] = {}, in[4];
  Clock(out, in, size, "imm_r");
  u32 result = 0;
  for (u32 k = 0; k < size; ++k)
    result |= u32(in[k]) << (24 - 8 * k);
  return result;
}

// A full-duplex exchange (Dolphin's default ImmReadWrite does nothing)
void CEXIAllTheFishQemuBridge::ImmReadWrite(u32& data, u32 size)
{
  u8 out[4] = {}, in[4];
  for (u32 k = 0; k < size; ++k)
    out[k] = static_cast<u8>(data >> (24 - 8 * k));
  Clock(out, in, size, "imm_rw");
  u32 result = 0;
  for (u32 k = 0; k < size; ++k)
    result |= u32(in[k]) << (24 - 8 * k);
  data = result;
}

void CEXIAllTheFishQemuBridge::DMAWrite(u32 address, u32 size)
{
  auto& memory = m_system.GetMemory();
  std::vector<u8> out(size), in(size);
  for (u32 i = 0; i < size; ++i)
    out[i] = memory.Read_U8(address + i);
  Clock(out.data(), in.data(), size, "dma_w");
}

void CEXIAllTheFishQemuBridge::DMARead(u32 address, u32 size)
{
  auto& memory = m_system.GetMemory();
  std::vector<u8> out(size, 0), in(size);
  Clock(out.data(), in.data(), size, "dma_r");
  for (u32 i = 0; i < size; ++i)
    memory.Write_U8(in[i], address + i);
}

// The QEMU side cannot be saved with Dolphin's state: a savestate keeps only the select flag
void CEXIAllTheFishQemuBridge::DoState(PointerWrap& p)
{
  p.Do(m_selected);
}
}  // namespace ExpansionInterface
