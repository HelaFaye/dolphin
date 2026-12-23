// AllTheFish SP2 conformance guest (HelaFaye Dolphin fork only; not for upstream).
// SPDX-License-Identifier: GPL-2.0-or-later
//
// A GameCube program that drives EXI channel 2, device 0 through libogc's EXI calls, which use
// the console's real EXI registers (Dolphin's CEXIChannel MMIO). It talks to the AllTheFish SP2
// test mock (Source/Core/Core/HW/EXI/EXI_DeviceAllTheFishSP2Test.h has the protocol) and covers:
// chip select, immediate write/read/read-write of 1-4 bytes, DMA read and write, transfer
// completion, repeated operations in one select, and readiness found by polling the status
// byte, never by an interrupt. Every wait is bounded. The verdict goes back to the mock as a
// report header, which writes it to its trace: that is the machine-readable result.

#include <gccore.h>
#include <ogc/exi.h>
#include <ogc/lwp_watchdog.h>
#include <string.h>

#define CH EXI_CHANNEL_2
#define DEV EXI_DEVICE_0
#define FREQ EXI_SPEED32MHZ

#define OP_POLL 0x00
#define OP_READ 0x10
#define OP_WRITE 0x20
#define OP_REPORT 0xE0
#define STATE_IDLE 0
#define STATE_PREPARING 1
#define STATE_READY 2
#define READY_AFTER_POLLS 3
#define MAX_POLLS 64
#define POLL_TIMEOUT_MS 100

static u32 checks, fails, first_fail_line;

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    checks++;                                                                                      \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fails++;                                                                                     \
      if (!first_fail_line)                                                                        \
        first_fail_line = __LINE__;                                                                \
    }                                                                                              \
  } while (0)

static u8 dma_buf[1024] ATTRIBUTE_ALIGN(32);

static u8 pattern(u32 lba, u32 i)
{
#ifdef ATF_NEGATIVE_TEST
  // Deliberately wrong: proves that the run fails when a payload check fails
  return (u8)(lba * 31 + i * 7 + 1);
#else
  return (u8)(lba * 31 + i * 7);
#endif
}

static void imm(void* buf, u32 len, u32 mode)
{
  EXI_Imm(CH, buf, len, mode, NULL);
  EXI_Sync(CH);  // polls the transfer-start bit until the transfer completes
}

// One header session: the 8-byte header split into immediate transfers of the given sizes,
// in the given mode. status receives what came back (read and read-write modes).
static void header(u8 op, u8 count, u32 lba, u16 pad, const u8* sizes, u32 mode, u8* status)
{
  u8 h[8] = {op, count, (u8)(lba >> 24), (u8)(lba >> 16), (u8)(lba >> 8), (u8)lba,
             (u8)(pad >> 8), (u8)pad};
  u32 pos = 0;
  EXI_Select(CH, DEV, FREQ);
  for (const u8* s = sizes; *s && pos < 8; s++)
  {
    u8 chunk[4];
    memcpy(chunk, h + pos, *s);
    imm(chunk, *s, mode);
    if (status && mode != EXI_WRITE)
      memcpy(status + pos, chunk, *s);
    pos += *s;
  }
  EXI_Deselect(CH);
}

static const u8 S44[] = {4, 4, 0};

static void poll(u8* status)
{
  header(OP_POLL, 0, 0, 0, S44, EXI_READWRITE, status);
}

// Poll until the status byte says ready; returns the polls it took, or 0 on timeout.
static u32 wait_ready(void)
{
  u64 start = gettime();
  u8 st[8];
  for (u32 n = 1; n <= MAX_POLLS; n++)
  {
    poll(st);
    if (st[3] == STATE_READY)
      return n;
    if (diff_msec(start, gettime()) > POLL_TIMEOUT_MS)
      break;
  }
  return 0;
}

static int check_pattern(const u8* buf, u32 lba, u32 n)
{
  for (u32 i = 0; i < n; i++)
    if (buf[i] != pattern(lba, i))
      return 0;
  return 1;
}

// A read request, polling, then the payload by DMA in dma_chunk-byte transfers.
static void read_by_dma(u32 lba, u8 count, u32 dma_chunk)
{
  u8 st[8];
  header(OP_READ, count, lba, 0, S44, EXI_READWRITE, st);
  CHECK(st[3] == STATE_IDLE);
  CHECK(wait_ready() == READY_AFTER_POLLS + 1);
  u32 n = count * 512;
  memset(dma_buf, 0xEE, sizeof(dma_buf));
  DCFlushRange(dma_buf, sizeof(dma_buf));
  EXI_Select(CH, DEV, FREQ);
  for (u32 off = 0; off < n; off += dma_chunk)
  {
    DCInvalidateRange(dma_buf + off, dma_chunk);
    EXI_Dma(CH, dma_buf + off, dma_chunk, EXI_READ, NULL);
    EXI_Sync(CH);
  }
  EXI_Deselect(CH);
  DCInvalidateRange(dma_buf, n);
  CHECK(check_pattern(dma_buf, lba, n));
  poll(st);
  CHECK(st[3] == STATE_IDLE);
}

static u8 write_payload(u32 lba, int corrupt)
{
  u8 st[8];
  header(OP_WRITE, 1, lba, 0, S44, EXI_READWRITE, st);
  for (u32 i = 0; i < 512; i++)
    dma_buf[i] = pattern(lba, i);
  if (corrupt)
    dma_buf[100] ^= 0x5A;
  DCFlushRange(dma_buf, 512);
  EXI_Select(CH, DEV, FREQ);
  EXI_Dma(CH, dma_buf, 512, EXI_WRITE, NULL);
  EXI_Sync(CH);
  EXI_Deselect(CH);
  poll(st);
  return st[4];
}

int main(void)
{
  u8 st[8], st2[8];

  CHECK(EXI_Lock(CH, DEV, NULL) == 1);

  // Status through a plain 4 + 4 read-write header
  poll(st);
  CHECK(st[0] == 0xA7 && st[1] == 0xF1);
  CHECK(st[3] == STATE_IDLE && st[4] == 0);
  u8 seq = st[2];

  // Every immediate size, 1 to 4 bytes, in read-write mode: the status still lines up
  static const u8 S1214[] = {1, 2, 1, 4, 0}, S332[] = {3, 3, 2, 0}, S2222[] = {2, 2, 2, 2, 0};
  header(OP_POLL, 0, 0, 0, S1214, EXI_READWRITE, st);
  CHECK(st[0] == 0xA7 && st[1] == 0xF1 && st[2] == (u8)(seq + 1));
  header(OP_POLL, 0, 0, 0, S332, EXI_READWRITE, st);
  CHECK(st[0] == 0xA7 && st[1] == 0xF1 && st[2] == (u8)(seq + 2));
  header(OP_POLL, 0, 0, 0, S2222, EXI_READWRITE, st);
  CHECK(st[0] == 0xA7 && st[1] == 0xF1 && st[2] == (u8)(seq + 3));

  // Write-only and read-only immediate sessions
  header(OP_POLL, 0, 0, 0, S1214, EXI_WRITE, NULL);
  header(OP_POLL, 0, 0, 0, S1214, EXI_READ, st);  // reading sends zeros: a poll
  CHECK(st[0] == 0xA7 && st[1] == 0xF1 && st[2] == (u8)(seq + 5));

  // A read request, ready by polling, payload by one 512-byte DMA
  read_by_dma(1851, 1, 512);
  // Two sectors, four 256-byte DMAs in one select (repeated operations)
  read_by_dma(7, 2, 256);

  // A payload by immediate reads, 4 bytes at a time
  header(OP_READ, 1, 42, 0, S44, EXI_READWRITE, st);
  CHECK(wait_ready() == READY_AFTER_POLLS + 1);
  {
    u32 ok = 1;
    EXI_Select(CH, DEV, FREQ);
    for (u32 i = 0; i < 512; i += 4)
    {
      u8 w[4];
      imm(w, 4, EXI_READ);
      for (u32 k = 0; k < 4; k++)
        if (w[k] != pattern(42, i + k))
          ok = 0;
    }
    EXI_Deselect(CH);
    CHECK(ok);
  }

  // DMA writes: the mock checks the payload
  CHECK(write_payload(99, 0) == 1);
  CHECK(write_payload(100, 1) == 2);

  // A short header is ignored, but still counted
  poll(st);
  static const u8 S4[] = {4, 0};
  header(OP_READ, 1, 5, 0, S4, EXI_READWRITE, NULL);
  poll(st2);
  CHECK(st2[2] == (u8)(st[2] + 2) && st2[3] == STATE_IDLE);

  // Repeated transactions
  for (u32 k = 0; k < 8; k++)
    read_by_dma(1000 + k * 13, 1 + (k & 1), 512);

  // The verdict, as a report header: count 0 = pass, LBA = checks, pad = first failing line
  header(OP_REPORT, fails ? 1 : 0, checks, (u16)first_fail_line, S44, EXI_READWRITE, NULL);
  EXI_Unlock(CH);

  for (;;)
    ;
  return 0;
}
