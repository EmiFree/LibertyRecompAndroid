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
#include <time.h>

#include <atomic>
#include <chrono>
#include <cstdint>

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

// The main thread's physics step, which works on the same manifolds.
extern "C" void sub_82955F60(PPCContext& ctx, uint8_t* base) {
  g_physics_steps.fetch_add(1, std::memory_order_relaxed);
  if (SyncOn()) {
    WaitForCollisionTasks("the main physics step started");
  }
  __imp__sub_82955F60(ctx, base);
  GTA4_StaleObjectWatchStep();
}
