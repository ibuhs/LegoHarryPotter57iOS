// LEGO Harry Potter: Years 5-7: game-specific host code.
//
// Every address belongs to the default.xex pinned in disc-manifest.json.

#include "lhp57_pch.h"

#include <sched.h>
#include <time.h>

#include <atomic>
#include <chrono>
#include <cstring>

// The XDK Direct3D library waits for the GPU (ring buffer space, fences) in loops that call
// sub_82986D70 with a wait record (+0 device, +8 last fence seen, +12 tick count at that time). It
// pauses with 32 db16cyc instructions, checks for a GPU hang, and returns 1 to keep waiting. The pause
// translates to nothing, so a waiting thread would spin a whole core. A check that says "keep waiting"
// yields during the first millisecond of a wait, so short waits end as soon as the GPU catches up, and
// sleeps 0.1 ms at a time after that. Checks of one wait follow each other at once, so a pause of more
// than 2 ms since the last one starts a new wait.
REX_EXTERN(__imp__sub_82986D70);
REX_HOOK_RAW(sub_82986D70) {
  using Clock = std::chrono::steady_clock;
  thread_local u32 wait_record = 0;
  thread_local Clock::time_point wait_started, last_check;
  const u32 record = ctx.r3.u32;
  __imp__sub_82986D70(ctx, base);
  if (ctx.r3.u32 == 0) {
    return;
  }
  const auto now = Clock::now();
  if (record != wait_record || now - last_check > std::chrono::milliseconds(2)) {
    wait_record = record;
    wait_started = now;
  }
  if (now - wait_started < std::chrono::milliseconds(1)) {
    sched_yield();
  } else {
    const timespec pause = {0, 100000};
    nanosleep(&pause, nullptr);
  }
  last_check = Clock::now();
}

// The game streams its data in numbered 32 KB blocks: one thread reads compressed blocks, two threads
// unpack them, and the loader takes the unpacked ones strictly in order. An unpacking thread first takes
// the next compressed block and then one of 18 output buffers. If it is held up between the two, the
// other one goes on and fills all 18 with later blocks, the loader waits for the block in the first
// thread's hand, and that thread waits for a buffer: the loading screen never ends (seen on the first
// start on the Mac: block 593 wanted, 594 to 611 unpacked). Here a thread takes both in one step, behind
// a semaphore of the game's own kind, so buffers are handed out in the order of the blocks.
// sub_822C7510 is the unpacking thread's loop, sub_822CD298 the streamer's constructor (r3: its memory).
REX_EXTERN(sub_82978280);  // WaitForSingleObject
REX_EXTERN(sub_82978448);  // ReleaseSemaphore
REX_EXTERN(sub_829783B0);  // CreateSemaphore
REX_EXTERN(__imp__RtlEnterCriticalSection);
REX_EXTERN(__imp__RtlLeaveCriticalSection);
REX_EXTERN(sub_82979EA8);  // memcpy
REX_EXTERN(sub_822C66A8);  // take a block from a queue (queue, number or -1, wait)
REX_EXTERN(sub_822C65C8);  // put a block into a queue, sorted by number
REX_EXTERN(sub_822BBAE0);  // unpack (from, to, packed size, size, scratch)
REX_EXTERN(__imp__sub_822CD298);

static std::atomic<u32> g_claim_semaphore{0};

REX_HOOK_RAW(sub_822CD298) {
  const u64 r3 = ctx.r3.u64;
  ctx.r3.u64 = 0;
  ctx.r4.s64 = 1;
  ctx.r5.s64 = 1;
  ctx.r6.u64 = 0;
  sub_829783B0(ctx, base);
  g_claim_semaphore.store(ctx.r3.u32, std::memory_order_release);
  ctx.r3.u64 = r3;
  __imp__sub_822CD298(ctx, base);
}

REX_HOOK_RAW(sub_822C7510) {
  const u32 streamer = ctx.r3.u32;
  const u32 packed = streamer + 0x89200, unpacked = streamer + 0x178D80;
  const u32 free_out = streamer + 0x89300 + 0xEFA00;  // head, count, semaphore, its count, lock
  const u32 free_in = streamer + 0x8180 + 0x81000;    // the same
  const u32 claim = g_claim_semaphore.load(std::memory_order_acquire);
  const auto wait = [&](u32 handle) {
    ctx.r3.u64 = handle;
    ctx.r4.s64 = -1;
    sub_82978280(ctx, base);
  };
  const auto release = [&](u32 handle) {
    ctx.r3.u64 = handle;
    ctx.r4.s64 = 1;
    ctx.r5.s64 = 0;
    sub_82978448(ctx, base);
  };
  const auto lock = [&](u32 section) { ctx.r3.u64 = section; __imp__RtlEnterCriticalSection(ctx, base); };
  const auto unlock = [&](u32 section) { ctx.r3.u64 = section; __imp__RtlLeaveCriticalSection(ctx, base); };
  ctx.r1.u32 -= 240;
  for (;;) {
    wait(claim);
    ctx.r3.u64 = packed;
    ctx.r4.s64 = -1;
    ctx.r5.s64 = 1;
    sub_822C66A8(ctx, base);
    const u32 in = ctx.r3.u32;
    wait(REX_LOAD_U32(free_out + 8));
    const int32_t left = int32_t(REX_LOAD_U32(free_out + 12)) - 1;
    REX_STORE_U32(free_out + 12, left < 0 ? 0 : left);
    lock(free_out + 16);
    const u32 out = REX_LOAD_U32(free_out);
    REX_STORE_U32(free_out + 4, REX_LOAD_U32(free_out + 4) - 1);
    REX_STORE_U32(free_out, REX_LOAD_U32(out + 4));
    unlock(free_out + 16);
    release(claim);

    REX_STORE_U32(out + 4, 0);
    REX_STORE_U32(out, 0xFFFFFFFF);
    const u32 size = REX_LOAD_U32(in + 32896), stored = REX_LOAD_U32(in + 32900);
    if (size == stored) {
      ctx.r3.u64 = out + 128;
      ctx.r4.u64 = in + 128;
      ctx.r5.u64 = size;
      sub_82979EA8(ctx, base);
    } else {
      REX_STORE_U32(out + 32896, 0xDEADBEEF);
      ctx.r3.u64 = in + 128;
      ctx.r4.u64 = out + 128;
      ctx.r5.s64 = int32_t(stored);
      ctx.r6.s64 = int32_t(size);
      ctx.r7.u64 = out + 32904;
      sub_822BBAE0(ctx, base);
    }
    REX_STORE_U32(out + 32896, size);
    REX_STORE_U32(out + 32900, 0);
    REX_STORE_U32(out, REX_LOAD_U32(in));
    ctx.r3.u64 = unpacked;
    ctx.r4.u64 = out;
    sub_822C65C8(ctx, base);

    lock(free_in + 16);
    REX_STORE_U32(in + 4, REX_LOAD_U32(free_in));
    REX_STORE_U32(free_in, in);
    REX_STORE_U32(free_in + 4, REX_LOAD_U32(free_in + 4) + 1);
    unlock(free_in + 16);
    release(REX_LOAD_U32(free_in + 8));
    REX_STORE_U32(free_in + 12, REX_LOAD_U32(free_in + 12) + 1);
  }
}

namespace lhp57 {
// Called by both hosts at each start; Xenith starts a game more than once in one process.
void ResetGameFixes() { g_claim_semaphore.store(0, std::memory_order_release); }
}  // namespace lhp57
