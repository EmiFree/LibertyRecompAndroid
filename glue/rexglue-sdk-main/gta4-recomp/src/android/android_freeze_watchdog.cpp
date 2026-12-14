// Freeze watchdog: turns a frozen game into a crash report.
//
// A frozen game leaves nothing behind: the player closes it, and Android
// records no reason and no stack. In December 2026 the game froze for good in
// normal play: the image stopped, and the main game thread kept a core busy
// without finishing another frame. A stack of every thread at that moment
// shows where it loops, but taking one needs a computer with adb.
//
// This thread watches the submitted-frame counter of the title's D3D device.
// The game keeps counting frames while paused or in the background (more
// slowly), so a counter that stands still means the game is stuck. After
// gta4_freeze_watchdog_seconds without a frame while the main XThread keeps at
// least half a core busy (a loop), or after three times as long whatever it
// does (a deadlock), the watchdog sends SIGABRT to the main XThread. debuggerd
// then writes a tombstone with the stack of every thread, the main thread's
// as the crashing one, and the launcher shows it as a crash report.
//
// The counter only arms the watchdog once it has moved (the game renders), so
// installing and starting the game are not watched. A gap of several seconds
// between two checks (Android froze the whole process, or the device slept)
// restarts the count instead of being taken for a frozen game.
#include <dirent.h>
#include <signal.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include <android/log.h>

#include <rex/cvar.h>
#include <rex/runtime.h>

#include "gta4_init.h"

REXCVAR_DEFINE_BOOL(gta4_freeze_watchdog, true, "GTA IV/Stability",
                    "End a frozen game (no frame for gta4_freeze_watchdog_seconds) with SIGABRT, "
                    "so Android records every thread's stack as a crash report");
REXCVAR_DEFINE_UINT32(gta4_freeze_watchdog_seconds, 20, "GTA IV/Stability",
                      "Seconds without a frame, with the main game thread busy, before the freeze "
                      "watchdog ends the game (three times as long with it idle)")
    .range(5, 600);

namespace {

constexpr uint32_t kDeviceGlobal = 0x831C22A4;     // the title's D3D device
constexpr uint32_t kSubmittedFrameOffset = 16544;  // its submitted-frame counter
constexpr double kBusyShare = 0.5;                 // of one core: the main thread loops
constexpr int kIdleFactor = 3;                     // limit with the main thread idle
constexpr auto kCheckInterval = std::chrono::seconds(1);
constexpr auto kMaxCheckGap = std::chrono::seconds(5);

bool SubmittedFrame(uint32_t* frame) {
  rex::Runtime* runtime = rex::Runtime::instance();
  if (!runtime || !runtime->memory()) return false;
  uint8_t* base = runtime->memory()->virtual_membase();
  if (!base) return false;
  const uint32_t device = REX_LOAD_U32(kDeviceGlobal);
  if (!device) return false;
  *frame = REX_LOAD_U32(device + kSubmittedFrameOffset);
  return true;
}

// The thread that runs the title's main loop ("Main XThread (F...").
pid_t FindMainThread() {
  pid_t found = 0;
  if (DIR* directory = opendir("/proc/self/task")) {
    while (dirent* entry = readdir(directory)) {
      const pid_t tid = pid_t(std::atoi(entry->d_name));
      if (tid <= 0) continue;
      char path[64];
      std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
      FILE* file = std::fopen(path, "r");
      if (!file) continue;
      char name[32] = {};
      const bool read = std::fgets(name, sizeof(name), file) != nullptr;
      std::fclose(file);
      if (read && !std::strncmp(name, "Main XThread", 12)) {
        found = tid;
        break;
      }
    }
    closedir(directory);
  }
  return found;
}

// CPU time (user + system, in clock ticks) of one of this process's threads;
// -1 once the thread is gone.
long long ThreadTicks(pid_t tid) {
  char path[64];
  std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
  FILE* file = std::fopen(path, "r");
  if (!file) return -1;
  char buffer[512];
  const size_t length = std::fread(buffer, 1, sizeof(buffer) - 1, file);
  std::fclose(file);
  buffer[length] = 0;
  // Fields after the parenthesized name: utime is field 14, stime 15.
  const char* p = std::strrchr(buffer, ')');
  if (!p) return -1;
  unsigned long long utime = 0, stime = 0;
  int field = 2;
  for (const char* c = p + 1; *c && field < 15; ++c) {
    if (*c == ' ') {
      ++field;
      if (field == 14) utime = std::strtoull(c + 1, nullptr, 10);
      if (field == 15) stime = std::strtoull(c + 1, nullptr, 10);
    }
  }
  return static_cast<long long>(utime + stime);
}

void WatchdogLoop() {
  using Clock = std::chrono::steady_clock;
  const long ticks_per_second = sysconf(_SC_CLK_TCK) > 0 ? sysconf(_SC_CLK_TCK) : 100;
  pid_t main_thread = 0;
  bool have_frame = false;
  bool armed = false;
  uint32_t last_frame = 0;
  Clock::time_point stall_start{};
  long long stall_ticks = 0;
  Clock::time_point last_check = Clock::now();
  for (;;) {
    std::this_thread::sleep_for(kCheckInterval);
    const Clock::time_point now = Clock::now();
    const bool gap = now - last_check > kMaxCheckGap;
    last_check = now;
    uint32_t frame = 0;
    if (!REXCVAR_GET(gta4_freeze_watchdog) || !SubmittedFrame(&frame)) {
      have_frame = armed = false;
      continue;
    }
    if (!main_thread || ThreadTicks(main_thread) < 0) main_thread = FindMainThread();
    if (!main_thread) continue;
    const long long ticks = ThreadTicks(main_thread);
    if (ticks < 0) continue;
    if (!have_frame || frame != last_frame || gap) {
      // The counter moved (or the process was not running): start over.
      armed = armed || (have_frame && frame != last_frame);
      have_frame = true;
      last_frame = frame;
      stall_start = now;
      stall_ticks = ticks;
      continue;
    }
    if (!armed) continue;
    const double stalled = std::chrono::duration<double>(now - stall_start).count();
    const double limit = double(REXCVAR_GET(gta4_freeze_watchdog_seconds));
    if (stalled < limit) continue;
    const double busy = double(ticks - stall_ticks) / double(ticks_per_second) / stalled;
    const bool looping = busy >= kBusyShare;
    if (!looping && stalled < limit * kIdleFactor) continue;
    __android_log_print(ANDROID_LOG_ERROR, "LibertyRecomp",
                        "freeze-watchdog: no frame for %.0f s (frame %u) while the main game "
                        "thread (tid %d) used %.0f%% of a core (%s); ending the game with "
                        "SIGABRT so Android records every thread's stack",
                        stalled, frame, int(main_thread), busy * 100.0,
                        looping ? "a loop" : "waiting");
    syscall(SYS_tgkill, getpid(), main_thread, SIGABRT);
    // The signal should end the process; if it went nowhere, end it here.
    std::this_thread::sleep_for(std::chrono::seconds(10));
    abort();
  }
}

const bool g_watchdog_started = [] {
  std::thread(WatchdogLoop).detach();
  return true;
}();

}  // namespace
