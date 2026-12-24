// The collision tasks and the main thread.
//
// sub_829569E0 runs a frame of collision processing: sub_82954C48 queues N
// tasks (N at 0x82B1B1A0, handles stored at 0x831CC970), each running
// sub_82954A98, which takes batches of collision pairs and processes them
// (contact manifolds from the pool guarded in android_stale_object_guard.cpp).
// sub_82955D10 then waits for all of them through sub_8285D170 (a
// WaitForMultipleObjects on the tasks' events, wait-all) before it works on
// the results, and the main thread's own physics step (sub_82955F60 ->
// sub_8297CE78) touches the same manifolds later.
//
// The logs of 2026-12-12 showed three worker threads giving back the same
// manifold within a millisecond and the main thread crashing on its stale
// child tables shortly after: the main thread and the tasks, or the tasks of
// two frames, seem to work on the same manifolds at once. This counts the
// collision tasks that were queued and have not finished. When the wait for
// them returns with tasks still running, or the main physics step or a new
// round of tasks starts while some still run, it is logged and the main thread
// waits for them (bounded) before it goes on.
#include <android/log.h>
#include <sys/resource.h>
#include <time.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <rex/cvar.h>
#include <rex/runtime.h>

#include "gta4_init.h"

REXCVAR_DEFINE_BOOL(gta4_collision_task_sync, true, "GTA IV/Stability",
                    "Make the main thread wait until the collision tasks have really finished "
                    "before it uses their results or queues new ones, and log when they had not");

namespace {

// Guest addresses read from sub_82954C48 / sub_82955D10.
constexpr uint32_t kCollisionTaskCountAddress = 0x82B1B1A0;    // lis -32078, -20064
constexpr uint32_t kCollisionTaskHandlesAddress = 0x831CC970;  // lis -31971, -13968
// A real wait for the tasks takes milliseconds. If one runs out, the count is
// wrong (a task that never runs, or a task that runs more than once): the
// sync then turns itself off for the session instead of stalling every frame.
constexpr auto kMaxWait = std::chrono::milliseconds(200);

std::atomic<int32_t> g_pending{0};
std::atomic<uint64_t> g_events{0};
std::atomic<bool> g_disabled{false};
std::atomic<uint32_t> g_physics_steps{0};

bool SyncOn() {
  return REXCVAR_GET(gta4_collision_task_sync) && !g_disabled.load(std::memory_order_relaxed);
}

uint32_t LoadGuestU32(uint32_t address) {
  uint8_t* base = rex::Runtime::instance()->memory()->virtual_membase();
  return REX_LOAD_U32(address);
}

// Waits until no queued collision task is left (bounded); logs what it found.
void WaitForCollisionTasks(const char* where) {
  const int32_t pending = g_pending.load(std::memory_order_acquire);
  if (pending <= 0) return;
  const auto start = std::chrono::steady_clock::now();
  bool timed_out = false;
  while (g_pending.load(std::memory_order_acquire) > 0) {
    if (std::chrono::steady_clock::now() - start > kMaxWait) {
      timed_out = true;
      break;
    }
    const timespec delay{0, 100 * 1000};
    nanosleep(&delay, nullptr);
  }
  const auto waited = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - start);
  const uint64_t count = g_events.fetch_add(1, std::memory_order_relaxed) + 1;
  if (count <= 64 || !(count % 1024)) {
    __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                        "collision-task-sync: #%llu %s with %d collision tasks still running; "
                        "waited %lld us%s",
                        static_cast<unsigned long long>(count), where, pending,
                        static_cast<long long>(waited.count()),
                        timed_out ? " (gave up: sync off for this session)" : "");
  }
  if (timed_out) {
    g_disabled.store(true, std::memory_order_relaxed);
    g_pending.store(0, std::memory_order_release);
  }
}

}  // namespace

// Follows objects that hit the matrix guard (android_stale_object_guard.cpp).
extern "C" void GTA4_StaleObjectWatchStep();
extern "C" bool GTA4_PlayerPosition(float xyz[3]);

// Main physics steps so far, for the log lines of the object guards.
extern "C" uint32_t GTA4_PhysicsStep() { return g_physics_steps.load(std::memory_order_relaxed); }

// Queues the collision tasks.
extern "C" void sub_82954C48(PPCContext& ctx, uint8_t* base) {
  if (!SyncOn()) {
    __imp__sub_82954C48(ctx, base);
    return;
  }
  WaitForCollisionTasks("new collision round queued");
  const int32_t tasks = int32_t(LoadGuestU32(kCollisionTaskCountAddress));
  if (tasks > 0 && tasks < 64) g_pending.fetch_add(tasks, std::memory_order_acq_rel);
  __imp__sub_82954C48(ctx, base);
}

// The body of one collision task.
extern "C" void sub_82954A98(PPCContext& ctx, uint8_t* base) {
  __imp__sub_82954A98(ctx, base);
  if (SyncOn()) {
    // Never below zero: a task queued before the cvar was read counts nothing.
    int32_t pending = g_pending.load(std::memory_order_acquire);
    while (pending > 0 &&
           !g_pending.compare_exchange_weak(pending, pending - 1, std::memory_order_acq_rel)) {
    }
  }
}

// Waits for a set of tasks (count r3, handles r4, wait-all r5).
extern "C" void sub_8285D170(PPCContext& ctx, uint8_t* base) {
  const uint32_t handles = ctx.r4.u32;
  __imp__sub_8285D170(ctx, base);
  if (SyncOn() && handles == kCollisionTaskHandlesAddress) {
    const uint64_t result = ctx.r3.u64;
    WaitForCollisionTasks("the wait for the collision tasks returned");
    ctx.r3.u64 = result;
  }
}

REXCVAR_DEFINE_BOOL(gta4_step_timing_log, true, "GTA IV/Stability",
                    "Diagnostic: log gaps of 100 ms or more between main physics steps (the "
                    "game halting for a moment) and a timing summary every 5 s");

namespace {

using Clock = std::chrono::steady_clock;

double Ms(Clock::duration d) {
  return std::chrono::duration<double, std::milli>(d).count();
}

// Main thread only (sub_82955F60 runs there).
struct StepTiming {
  Clock::time_point last_start{};
  double last_step_ms = 0, last_wait_ms = 0, last_watch_ms = 0;
  // The current summary window.
  Clock::time_point window_start{};
  uint32_t steps = 0, gaps_50 = 0, gaps_100 = 0;
  double max_gap_ms = 0, max_step_ms = 0, sum_gap_ms = 0;
  uint64_t hitches = 0;
};
StepTiming g_timing;

// What the main thread did during a gap: ran, waited, was preempted, or read
// its memory back from storage.
struct ThreadUse {
  double cpu_ms = 0;
  long waits = 0, preempted = 0, major_faults = 0;
};
ThreadUse CurrentThreadUse() {
  rusage use{};
  if (getrusage(RUSAGE_THREAD, &use)) return {};
  return {(use.ru_utime.tv_sec + use.ru_stime.tv_sec) * 1000.0 +
              (use.ru_utime.tv_usec + use.ru_stime.tv_usec) / 1000.0,
          use.ru_nvcsw, use.ru_nivcsw, use.ru_majflt};
}
ThreadUse g_last_use;

// Real time, the title's own time step (f1 of sub_82955F60, summed over the
// frame's steps) and the player's move, frame by frame: 20 frames to a line as
// real-ms/game-ms/cm. Uneven motion shows as a move that fits neither.
struct FramePacing {
  Clock::time_point frame_start{};
  double game_ms = 0;
  float pos[3] = {};
  bool have_pos = false;
  char line[512] = {};
  size_t length = 0;
  uint32_t frames = 0;
};
FramePacing g_pacing;

void PaceFrame(Clock::time_point now) {
  FramePacing& p = g_pacing;
  float pos[3];
  const bool have_pos = GTA4_PlayerPosition(pos);
  if (p.frame_start != Clock::time_point{}) {
    float cm = 0;
    if (have_pos && p.have_pos) {
      const float dx = pos[0] - p.pos[0], dy = pos[1] - p.pos[1], dz = pos[2] - p.pos[2];
      cm = std::sqrt(dx * dx + dy * dy + dz * dz) * 100.0f;
    }
    if (p.length + 40 < sizeof(p.line)) {
      p.length += size_t(std::snprintf(p.line + p.length, sizeof(p.line) - p.length,
                                       " %.0f/%.1f/%.0f", Ms(now - p.frame_start), p.game_ms, cm));
    }
    if (++p.frames >= 20) {
      __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp", "frames: step=%u real/game/cm%s",
                          GTA4_PhysicsStep(), p.line);
      p.frames = 0;
      p.length = 0;
      p.line[0] = 0;
    }
  }
  p.frame_start = now;
  p.game_ms = 0;
  p.have_pos = have_pos;
  if (have_pos) std::memcpy(p.pos, pos, sizeof(pos));
}

}  // namespace

// The main thread's physics step, which works on the same manifolds.
extern "C" void sub_82955F60(PPCContext& ctx, uint8_t* base) {
  g_physics_steps.fetch_add(1, std::memory_order_relaxed);
  const bool timing = REXCVAR_GET(gta4_step_timing_log);
  const auto start = Clock::now();
  const ThreadUse use = timing ? CurrentThreadUse() : ThreadUse{};
  if (timing) {
    // The steps of one frame follow each other directly.
    const double outside = Ms(start - g_timing.last_start) - g_timing.last_step_ms;
    if (g_timing.last_start == Clock::time_point{} || outside > 4.0) PaceFrame(start);
    g_pacing.game_ms += ctx.f1.f64 * 1000.0;
  }
  if (timing && g_timing.last_start != Clock::time_point{}) {
    const double gap = Ms(start - g_timing.last_start);
    StepTiming& t = g_timing;
    ++t.steps;
    t.sum_gap_ms += gap;
    if (gap > t.max_gap_ms) t.max_gap_ms = gap;
    if (gap >= 50) ++t.gaps_50;
    // 100 ms to 5 s: a halt in play. Longer is a pause, the background or a load.
    if (gap >= 100 && gap < 5000) {
      ++t.gaps_100;
      if (++t.hitches <= 3000) {
        __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                            "hitch: step=%u gap=%.1f ms between physics steps; the previous "
                            "step took %.1f ms (collision wait %.1f ms, diagnostics %.1f ms), so "
                            "%.1f ms were spent outside the physics step; main thread: cpu %.1f ms, "
                            "waits %ld, preempted %ld, major faults %ld",
                            GTA4_PhysicsStep(), gap, t.last_step_ms, t.last_wait_ms,
                            t.last_watch_ms, gap - t.last_step_ms, use.cpu_ms - g_last_use.cpu_ms,
                            use.waits - g_last_use.waits, use.preempted - g_last_use.preempted,
                            use.major_faults - g_last_use.major_faults);
      }
    }
    if (t.window_start == Clock::time_point{}) t.window_start = start;
    if (start - t.window_start >= std::chrono::seconds(5)) {
      __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                          "step-timing: %u steps in %.1f s avg-gap=%.1f ms max-gap=%.1f ms "
                          "gaps>=50ms=%u gaps>=100ms=%u max-step=%.1f ms",
                          t.steps, Ms(start - t.window_start) / 1000.0,
                          t.steps ? t.sum_gap_ms / t.steps : 0.0, t.max_gap_ms, t.gaps_50,
                          t.gaps_100, t.max_step_ms);
      t.window_start = start;
      t.steps = t.gaps_50 = t.gaps_100 = 0;
      t.max_gap_ms = t.max_step_ms = t.sum_gap_ms = 0;
    }
  }
  g_timing.last_start = start;
  g_last_use = use;
  if (SyncOn()) {
    WaitForCollisionTasks("the main physics step started");
  }
  const auto waited = Clock::now();
  __imp__sub_82955F60(ctx, base);
  const auto stepped = Clock::now();
  GTA4_StaleObjectWatchStep();
  const auto end = Clock::now();
  g_timing.last_wait_ms = Ms(waited - start);
  g_timing.last_step_ms = Ms(end - start);
  g_timing.last_watch_ms = Ms(end - stepped);
  if (g_timing.last_step_ms > g_timing.max_step_ms) g_timing.max_step_ms = g_timing.last_step_ms;
}
