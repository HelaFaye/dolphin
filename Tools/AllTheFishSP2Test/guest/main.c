// AllTheFish SP2 conformance guest (HelaFaye Dolphin fork only; not for upstream).
// SPDX-License-Identifier: GPL-2.0-or-later
//
// A GameCube program that drives EXI channel 2, device 0 through libogc's EXI calls, which use
// the console's real EXI registers (Dolphin's CEXIChannel MMIO). It speaks protocol v2 (AllTheFish
// docs/engineering/sp2-p4-bridge-contract.md; the mock's header has the details) and covers:
// chip select, immediate write/read/read-write of 1-4 bytes, DMA read and write, transfer
// completion, several operations under one select (the status, then the payload by DMA or by
// immediates), readiness found by polling the status byte and never by an interrupt, a declined
// ready payload, a short session and the sequence number of every session. Every wait is
// bounded. The verdict goes back as a report header, which the mock writes to its trace: that
// is the machine-readable result. Built with -DATF_P4 (sp2test-p4.dol) it runs against the real
// ESP-IDF firmware in QEMU through the AllTheFish QEMU bridge: requests are retried while the
// slave is between transactions, seq is checked as the firmware counts it, and the mock-only
// short-session test is left out.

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
#define OP_RESET_HOOK 0xE1  // ATF_P4 test hook: the runner resets the ESP32 when it sees it
#define STATE_IDLE 0
#define STATE_PREPARING 1
#define STATE_READY 2
#define STATE_RECEIVING 3
#define READY_AFTER_POLLS 3
#define DEVICE_MAX_SECTORS 2
#define DECLINE 1  // deselect after the 8 status bytes
#define SHORT 2    // deselect after the status and half the payload
#ifdef ATF_P4
// The firmware in QEMU needs host time to re-arm between transactions (Dolphin and QEMU share
// no clock), so a session it misses is retried after a pause, within wider bounds
#define MAX_POLLS 4000
#define POLL_TIMEOUT_MS 2000
#define RETRY_PAUSE_US 100
#else
#define MAX_POLLS 64
#define POLL_TIMEOUT_MS 100
#define RETRY_PAUSE_US 0
#endif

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

// Sessions this guest has started, and the device's seq at the last answered status. The mock
// is always armed and counts every session, so seq must advance by exactly the sessions since.
// The firmware (ATF_P4, through the QEMU bridge) counts only sessions that found its slave
// armed, so there seq must advance by at least 1 and at most the sessions since.
static u32 sessions, sessions_at_last;
static int seq_known;
static u8 seq_last;

#define MAX_TRIES MAX_POLLS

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

static void select_dev(void)
{
  EXI_Select(CH, DEV, FREQ);
  sessions++;
}

static void deselect_dev(void)
{
  EXI_Deselect(CH);
}

// The 8-byte exchange that opens every session (CS already low): the header split into
// immediates of the given sizes, in the given mode; status gets what came back.
static void exchange(u8 op, u8 count, u32 lba, u16 pad, const u8* sizes, u32 mode, u8* status)
{
  u8 h[8] = {op, count, (u8)(lba >> 24), (u8)(lba >> 16), (u8)(lba >> 8), (u8)lba,
             (u8)(pad >> 8), (u8)pad};
  u32 pos = 0;
  for (const u8* s = sizes; *s && pos < 8; s++)
  {
    u8 chunk[4];
    memcpy(chunk, h + pos, *s);
    imm(chunk, *s, mode);
    if (status && mode != EXI_WRITE)
      memcpy(status + pos, chunk, *s);
    pos += *s;
  }
}

// A device status: A7 F1 and the seq this session should have (every session counts)
static int answered(const u8* st)
{
  return st[0] == 0xA7 && st[1] == 0xF1;
}

static void check_seq(const u8* st)
{
  const u32 since = sessions - sessions_at_last;
  if (seq_known)
  {
    const u8 delta = (u8)(st[2] - seq_last);
#ifdef ATF_P4
    CHECK(delta >= 1 && delta <= since);
#else
    CHECK(delta == since);
#endif
  }
  seq_known = 1;
  seq_last = st[2];
  sessions_at_last = sessions;
}

static const u8 S44[] = {4, 4, 0};

// One status-only session
static void session(u8 op, u8 count, u32 lba, u16 pad, const u8* sizes, u32 mode, u8* status)
{
  select_dev();
  exchange(op, count, lba, pad, sizes, mode, status);
  deselect_dev();
  if (status && mode != EXI_WRITE && answered(status))
    check_seq(status);
}

// A status session that must reach the device: repeated while it does not answer (a slave
// between transactions reads 0xFF), within MAX_TRIES and POLL_TIMEOUT_MS
static void session_answered(u8 op, u8 count, u32 lba, u16 pad, const u8* sizes, u32 mode,
                             u8* status)
{
  u64 start = gettime();
  for (u32 t = 0; t < MAX_TRIES; t++)
  {
    session(op, count, lba, pad, sizes, mode, status);
    if (answered(status) || diff_msec(start, gettime()) > POLL_TIMEOUT_MS)
      return;
    if (RETRY_PAUSE_US)
      udelay(RETRY_PAUSE_US);
  }
}

static int check_pattern(const u8* buf, u32 lba, u32 n)
{
  for (u32 i = 0; i < n; i++)
    if (buf[i] != pattern(lba, i))
      return 0;
  return 1;
}

enum
{
  BY_DMA,
  BY_IMM
};

// A read: the request, polls until the status says ready, then the payload in that same
// select, by DMA in chunk-byte transfers or by 4-byte immediates. With decline set, the first
// ready payload is declined (deselect after the status) and taken on the next poll.
static void read_v2(u32 lba, u8 count, int how, u32 chunk, int decline)
{
  u8 st[8];
  const u32 n = count * 512;
  session_answered(OP_READ, count, lba, 0, S44, EXI_READWRITE, st);
  CHECK(answered(st) && st[3] == STATE_IDLE);

  u32 preparing = 0, declined = 0, taken = 0;
  u64 start = gettime();
  for (u32 tries = 0; tries < MAX_POLLS && !taken; tries++)
  {
    if (diff_msec(start, gettime()) > POLL_TIMEOUT_MS)
      break;
    select_dev();
    exchange(OP_POLL, 0, 0, 0, S44, EXI_READWRITE, st);
    if (!answered(st))
    {
      deselect_dev();  // no device answer (between transactions): try again
      if (RETRY_PAUSE_US)
        udelay(RETRY_PAUSE_US);
      continue;
    }
    check_seq(st);
    if (st[3] != STATE_READY)
    {
      deselect_dev();
      CHECK(st[3] == STATE_PREPARING);
      preparing++;
      continue;
    }
    if (decline && !declined)
    {
      if (decline == SHORT)
      {
        // half the payload, then CS high: not taken, so carried again next time
        DCInvalidateRange(dma_buf, n / 2);
        EXI_Dma(CH, dma_buf, n / 2, EXI_READ, NULL);
        EXI_Sync(CH);
      }
      deselect_dev();  // the device must carry the payload again next time
      declined = 1;
      continue;
    }
    if (how == BY_DMA)
    {
      memset(dma_buf, 0xEE, sizeof(dma_buf));
      DCFlushRange(dma_buf, sizeof(dma_buf));
      for (u32 off = 0; off < n; off += chunk)
      {
        DCInvalidateRange(dma_buf + off, chunk);
        EXI_Dma(CH, dma_buf + off, chunk, EXI_READ, NULL);
        EXI_Sync(CH);
      }
      deselect_dev();
      DCInvalidateRange(dma_buf, n);
      CHECK(check_pattern(dma_buf, lba, n));
    }
    else
    {
      u32 ok = 1;
      for (u32 i = 0; i < n; i += 4)
      {
        u8 w[4];
        imm(w, 4, EXI_READ);
        for (u32 k = 0; k < 4; k++)
          if (w[k] != pattern(lba, i + k))
            ok = 0;
      }
      deselect_dev();
      CHECK(ok);
    }
    taken = 1;
  }
  CHECK(taken);
  CHECK(preparing == READY_AFTER_POLLS);
  CHECK(declined == (decline ? 1u : 0u));
  session_answered(OP_POLL, 0, 0, 0, S44, EXI_READWRITE, st);
  CHECK(answered(st) && st[3] == STATE_IDLE);
}

// A write: the request, then the payload by DMA in the session whose status says receiving
// (state 3), in that same select; optionally declined once first (deselect after the
// status: the write stays armed). Returns the result the next status reports (byte 4).
static u8 write_v2(u32 lba, u8 count, int corrupt, int decline)
{
  u8 st[8];
  const u32 n = count * 512;
  session_answered(OP_WRITE, count, lba, 0, S44, EXI_READWRITE, st);
  CHECK(answered(st) && st[3] == STATE_IDLE);
  for (u32 i = 0; i < n; i++)
    dma_buf[i] = pattern(lba, i);
  if (corrupt)
    dma_buf[100] ^= 0x5A;
  DCFlushRange(dma_buf, n);

  u32 declined = 0, sent = 0;
  u64 start = gettime();
  for (u32 tries = 0; tries < MAX_POLLS && !sent; tries++)
  {
    if (diff_msec(start, gettime()) > POLL_TIMEOUT_MS)
      break;
    select_dev();
    exchange(OP_POLL, 0, 0, 0, S44, EXI_READWRITE, st);
    if (!answered(st))
    {
      deselect_dev();  // between transactions: try again
      if (RETRY_PAUSE_US)
        udelay(RETRY_PAUSE_US);
      continue;
    }
    check_seq(st);
    if (st[3] != STATE_RECEIVING)
    {
      deselect_dev();
      CHECK(st[3] == STATE_RECEIVING);
      break;
    }
    if (decline == SHORT)
    {
      // half the payload, then CS high: the device must report the write mismatched
      EXI_Dma(CH, dma_buf, n / 2, EXI_WRITE, NULL);
      EXI_Sync(CH);
      deselect_dev();
      sent = 1;
      break;
    }
    if (decline && !declined)
    {
      deselect_dev();  // the device must keep the write armed
      declined = 1;
      continue;
    }
    EXI_Dma(CH, dma_buf, n, EXI_WRITE, NULL);
    EXI_Sync(CH);
    deselect_dev();
    sent = 1;
  }
  CHECK(sent);
  CHECK(declined == (decline == DECLINE ? 1u : 0u));
  session_answered(OP_POLL, 0, 0, 0, S44, EXI_READWRITE, st);
  CHECK(answered(st) && st[3] == STATE_IDLE);
  return st[4];
}

// A request the device must refuse (more sectors than it takes): the status stays idle and
// never becomes preparing; a host waiting for ready gives up after its bound, not forever
static void read_refused(u32 lba)
{
  u8 st[8];
  session_answered(OP_READ, DEVICE_MAX_SECTORS + 1, lba, 0, S44, EXI_READWRITE, st);
  CHECK(answered(st) && st[3] == STATE_IDLE);
  u32 idle = 0;
  for (u32 k = 0; k < 2 * READY_AFTER_POLLS + 2; k++)
  {
    session_answered(OP_POLL, 0, 0, 0, S44, EXI_READWRITE, st);
    if (answered(st) && st[3] == STATE_IDLE)
      idle++;
  }
  CHECK(idle == 2 * READY_AFTER_POLLS + 2);
}

#ifdef ATF_P4
// The ESP32 resets with a read pending: the P4 runner resets QEMU once the bridge traces the
// OP_RESET_HOOK header. The slave goes silent (0xFF), then answers again idle, with seq 0 and
// no write result; the abandoned read is gone, and a new one works.
#define RESET_SETTLE_MS 2000
#define RECOVERY_TIMEOUT_MS 20000
static void reset_recovery(void)
{
  u8 st[8];
  session_answered(OP_READ, 1, 777, 0, S44, EXI_READWRITE, st);
  CHECK(answered(st) && st[3] == STATE_IDLE);
  session_answered(OP_POLL, 0, 0, 0, S44, EXI_READWRITE, st);
  CHECK(answered(st) && st[3] == STATE_PREPARING);
  session_answered(OP_RESET_HOOK, 0, 0, 0, S44, EXI_READWRITE, st);
  CHECK(answered(st));
  u64 start = gettime();
  while (diff_msec(start, gettime()) < RESET_SETTLE_MS)
    ;
  seq_known = 0;  // a reset device starts counting again
  u32 silent = 0;
  int back = 0;
  start = gettime();
  while (diff_msec(start, gettime()) < RECOVERY_TIMEOUT_MS)
  {
    session(OP_POLL, 0, 0, 0, S44, EXI_READWRITE, st);
    if (answered(st))
    {
      back = 1;
      break;
    }
    silent++;
    udelay(1000);
  }
  // The reset is shown by the status, not by silence: the device may be back before the
  // settle ends. The read left preparing is gone: idle, seq 0, no write result.
  (void)silent;
  CHECK(back);
  CHECK(st[2] == 0 && st[3] == STATE_IDLE && st[4] == 0);
  read_v2(777, 1, BY_DMA, 512, 0);
}
#endif

int main(void)
{
  u8 st[8];

  CHECK(EXI_Lock(CH, DEV, NULL) == 1);

  // The status through a plain 4 + 4 read-write exchange
  session_answered(OP_POLL, 0, 0, 0, S44, EXI_READWRITE, st);
  CHECK(answered(st));
  CHECK(st[3] == STATE_IDLE && st[4] == 0);

  // Every immediate size, 1 to 4 bytes, in each mode: the status still lines up
  static const u8 S1214[] = {1, 2, 1, 4, 0}, S332[] = {3, 3, 2, 0}, S2222[] = {2, 2, 2, 2, 0};
  session_answered(OP_POLL, 0, 0, 0, S1214, EXI_READWRITE, st);
  CHECK(answered(st));
  session_answered(OP_POLL, 0, 0, 0, S332, EXI_READWRITE, st);
  CHECK(answered(st));
  session_answered(OP_POLL, 0, 0, 0, S2222, EXI_READWRITE, st);
  CHECK(answered(st));
  session(OP_POLL, 0, 0, 0, S1214, EXI_WRITE, NULL);
  session_answered(OP_POLL, 0, 0, 0, S1214, EXI_READ, st);  // reading sends zeros: a poll
  CHECK(answered(st));

  // Reads: one 512-byte DMA; four 256-byte DMAs; 4-byte immediates; a declined payload
  read_v2(1851, 1, BY_DMA, 512, 0);
  read_v2(7, 2, BY_DMA, 256, 0);
  read_v2(42, 1, BY_IMM, 0, 0);
  read_v2(77, 2, BY_DMA, 512, DECLINE);

  // Writes: the device checks the payload against the pattern; one corrupted, one declined
  // once first, one of 2 sectors
  CHECK(write_v2(99, 1, 0, 0) == 1);
  CHECK(write_v2(100, 1, 1, 0) == 2);
  CHECK(write_v2(101, 1, 0, DECLINE) == 1);
  CHECK(write_v2(102, 2, 0, 0) == 1);

#ifndef ATF_P4
  // A short session is ignored, but still counted (check_seq on the next status)
  {
    static const u8 S4[] = {4, 0};
    session(OP_READ, 1, 5, 0, S4, EXI_READWRITE, NULL);
    session(OP_POLL, 0, 0, 0, S44, EXI_READWRITE, st);
    CHECK(answered(st) && st[3] == STATE_IDLE);
  }

#endif

  // Short transfers: a read taken halfway is carried again; a write cut short is mismatched
  read_v2(55, 2, BY_DMA, 512, SHORT);
  CHECK(write_v2(103, 2, 0, SHORT) == 2);
  CHECK(write_v2(104, 1, 0, 0) == 1);  // and the next write is fine

  // A refused request: the host's wait for ready is bounded
  read_refused(66);

#ifdef ATF_P4
  // A reset with a read pending, and recovery
  reset_recovery();
#endif

  // Repeated transactions
  for (u32 k = 0; k < 8; k++)
    read_v2(1000 + k * 13, 1 + (k & 1), BY_DMA, 512, k == 5 ? DECLINE : 0);

  // The verdict, as a report header: count 0 = pass, LBA = checks, pad = first failing line
  // (ATF_P4: the firmware ignores it; the QEMU bridge records it as the verdict)
  session(OP_REPORT, fails ? 1 : 0, checks, (u16)first_fail_line, S44, EXI_READWRITE, NULL);
  EXI_Unlock(CH);

  for (;;)
    ;
  return 0;
}
