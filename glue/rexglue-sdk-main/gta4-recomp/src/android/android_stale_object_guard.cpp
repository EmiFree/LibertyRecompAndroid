// sub_8296E480(owner r3, out r4) copies the world matrix of the object at
// owner+56 into out, following object->[4]->[12] to a type check and a
// skeleton query; with no object it writes an identity matrix instead. The
// title frees such objects on another thread while this one still holds the
// owner, a race the console's timing hid: the faster renderer exposes it as
// a crash on an unmapped page inside this function. When the object's
// pointer chain no longer leads to mapped memory, take the title's own
// no-object path rather than fault.
#include <android/log.h>
#include <unistd.h>

#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

#include <rex/cvar.h>
#include <rex/runtime.h>

#include "gta4_init.h"

REXCVAR_DEFINE_BOOL(gta4_stale_object_guard, true, "GTA IV/Stability",
                    "Treat an object whose pointers lead to unmapped memory as absent in "
                    "sub_8296E480, sub_8296E310 and sub_82477E30, and a stale child in an "
                    "instance's child table as the instance itself (sub_8297CE78 and six "
                    "other readers), instead of crashing");

REXCVAR_DEFINE_BOOL(gta4_composite_manifold_fix, true, "GTA IV/Stability",
                    "When a contact is added to a composite manifold, give back its children but "
                    "not the manifold itself, which stays in use (sub_8296E288)");

REXCVAR_DEFINE_BOOL(gta4_matrix_guard_keep_object, false, "GTA IV/Stability",
                    "When sub_8296E480 or sub_8296E310 find the object readable but its link "
                    "chain broken, give back the object's own world matrix (the title's result "
                    "for a non-skeleton object) instead of the no-object identity at 0,0,0");

// The number of main physics steps so far (android_collision_task_sync.cpp).
extern "C" uint32_t GTA4_PhysicsStep();

namespace {

std::atomic<uint64_t> g_stale_objects{0};

// Diagnostic build: log far more than the first 32 events.
bool LogThis(uint64_t count) { return count <= 4000 || !(count % 1024); }

// Recently confirmed readable 4 KB pages (and whether they are writable too),
// valid while their heap's access epoch is unchanged (it reads 0 during a
// mutation and moves after it).
struct ReadablePage {
  const void* heap = nullptr;
  uint64_t epoch = 0;
  uint32_t page = UINT32_MAX;
  bool writable = false;
};
thread_local ReadablePage t_readable_pages[16];
thread_local uint32_t t_readable_cursor = 0;

enum class Access { kNone, kRead, kReadWrite };

// The guest's own protection of the page (QueryRangeAccess reads the page
// table, not the host protection used for write watches).
Access PageAccessOf(rex::memory::Memory* memory, uint32_t address) {
  auto* heap = memory->LookupHeap(address);
  if (!heap) return Access::kNone;
  const uint64_t epoch = heap->access_epoch();
  const uint32_t page = address >> 12;
  for (const ReadablePage& cached : t_readable_pages) {
    if (cached.page == page && cached.heap == heap && cached.epoch == epoch && epoch) {
      return cached.writable ? Access::kReadWrite : Access::kRead;
    }
  }
  const uint32_t first = page << 12;
  using rex::memory::PageAccess;
  const auto access = heap->QueryRangeAccess(first, first + 0xFFF);
  const bool writable =
      access == PageAccess::kReadWrite || access == PageAccess::kExecuteReadWrite;
  const bool readable = writable || access == PageAccess::kReadOnly ||
                        access == PageAccess::kExecuteReadOnly;
  if (readable && epoch) {
    t_readable_pages[t_readable_cursor++ % 16] = {heap, epoch, page, writable};
  }
  return writable ? Access::kReadWrite : readable ? Access::kRead : Access::kNone;
}

// Every page of [address, address + bytes) has at least `needed` access.
bool RangeHas(uint32_t address, uint32_t bytes, Access needed) {
  if (!address || !bytes || uint64_t(address) + bytes > uint64_t(UINT32_MAX) + 1) return false;
  auto* runtime = rex::Runtime::instance();
  auto* memory = runtime ? runtime->memory() : nullptr;
  if (!memory) return false;
  const uint32_t last_page = uint32_t(uint64_t(address) + bytes - 1) >> 12;
  for (uint32_t page = address >> 12; page <= last_page; ++page) {
    const Access access = PageAccessOf(memory, page == address >> 12 ? address : page << 12);
    if (access == Access::kNone || (needed == Access::kReadWrite && access != needed)) return false;
  }
  return true;
}

bool Readable(uint32_t address, uint32_t bytes) { return RangeHas(address, bytes, Access::kRead); }

bool Writable(uint32_t address, uint32_t bytes) {
  return RangeHas(address, bytes, Access::kReadWrite);
}

uint32_t LoadU32(uint32_t address) {
  auto* runtime = rex::Runtime::instance();
  uint8_t* base = runtime->memory()->virtual_membase();
  return REX_LOAD_U32(address);
}

void StoreU32(uint32_t address, uint32_t value) {
  auto* runtime = rex::Runtime::instance();
  uint8_t* base = runtime->memory()->virtual_membase();
  REX_STORE_U32(address, value);
}

}  // namespace

// Both copy routines share one layout: owner+object_offset -> object (matrix
// at +16, link at +4), link+12 -> typed object (type byte at +4), owner+
// table_offset read for the skeleton query. Returns false (after writing the
// title's no-object identity) when that chain no longer leads to mapped
// memory; true when the original should run.
namespace {

// Vtables of the vehicle classes (input/context_touch_context.cpp).
const char* VehicleClass(uint32_t vtable) {
  switch (vtable) {
    case 0x82041D8C: return "automobile";
    case 0x8204205C: return "bike";
    case 0x8204356C: return "boat";
    case 0x8200B8D4: return "heli";
    default: return nullptr;
  }
}

float LoadF32(uint32_t address) { return std::bit_cast<float>(LoadU32(address)); }

// The translation row of the matrix at `matrix` (rows of 16 bytes, row 3).
bool MatrixPosition(uint32_t matrix, float xyz[3]) {
  if (!Readable(matrix, 64)) return false;
  for (int i = 0; i < 3; ++i) xyz[i] = LoadF32(matrix + 48 + uint32_t(i) * 4);
  return true;
}

// An entity's position as sub_822343C0 picks it: its matrix (entity+32) row 3,
// or the inline position at +16 when it has no matrix (gta4_sony_feedback.cpp).
bool EntityPosition(uint32_t entity, float xyz[3]) {
  if (!entity || !Readable(entity, 48)) return false;
  const uint32_t matrix = LoadU32(entity + 32);
  uint32_t position = entity + 16;
  if (matrix) {
    if (!Readable(matrix, 64)) return false;
    position = matrix + 48;
  }
  for (int i = 0; i < 3; ++i) {
    xyz[i] = LoadF32(position + uint32_t(i) * 4);
    if (!std::isfinite(xyz[i])) return false;
  }
  return true;
}

// The local player's ped (gta4_input_hooks.cpp), or 0.
constexpr uint32_t kCurrentPlayerIndexAddress = 0x82A98778;
constexpr uint32_t kPlayerInfoTableAddress = 0x82C01C70;
constexpr uint32_t kPlayerInfoPedOffset = 1400;
constexpr uint32_t kPedHealthOffset = 484;  // float (input/context_touch_context.cpp)
constexpr uint32_t kPedVehicleFlagsOffset = 572;
constexpr uint32_t kPedVehicleOffset = 2688;
constexpr uint32_t kPedInVehicleFlag = 0x20000000;

uint32_t PlayerPed() {
  if (!Readable(kCurrentPlayerIndexAddress, 4)) return 0;
  const uint32_t index = LoadU32(kCurrentPlayerIndexAddress);
  if (index >= 4 || !Readable(kPlayerInfoTableAddress + index * 4, 4)) return 0;
  const uint32_t info = LoadU32(kPlayerInfoTableAddress + index * 4);
  if (!info || !Readable(info + kPlayerInfoPedOffset, 4)) return 0;
  const uint32_t ped = LoadU32(info + kPlayerInfoPedOffset);
  return ped && Readable(ped, kPedVehicleOffset + 4) ? ped : 0;
}

float DistanceToPlayer(const float xyz[3]) {
  float player[3];
  if (!EntityPosition(PlayerPed(), player)) return NAN;
  const float dx = xyz[0] - player[0], dy = xyz[1] - player[1], dz = xyz[2] - player[2];
  return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// Looks for the game entity behind a guard hit: the owner itself, or a word of
// the owner or of the object that points to something with a vehicle vtable.
// `where` names the place, for the log, so the layout can be learned from it.
uint32_t FindVehicle(uint32_t owner, uint32_t object, const char** cls, char* where,
                     size_t where_size) {
  auto check = [&](uint32_t candidate) -> const char* {
    if (!candidate || (candidate & 3) || !Readable(candidate, 4)) return nullptr;
    return VehicleClass(LoadU32(candidate));
  };
  if ((*cls = check(owner))) {
    snprintf(where, where_size, "owner");
    return owner;
  }
  const struct { uint32_t base; const char* name; uint32_t bytes; } scans[] = {
      {owner, "owner", 256}, {object, "object", 256}};
  for (const auto& scan : scans) {
    if (!scan.base || !Readable(scan.base, scan.bytes)) continue;
    for (uint32_t offset = 0; offset < scan.bytes; offset += 4) {
      const uint32_t candidate = LoadU32(scan.base + offset);
      if ((*cls = check(candidate))) {
        snprintf(where, where_size, "%s+%u", scan.name, offset);
        return candidate;
      }
    }
  }
  *cls = "unknown";
  snprintf(where, where_size, "-");
  return 0;
}

// Objects that hit the matrix guard, followed for a while afterwards so that
// a jump or an explosion of the same object can be told from the log.
struct WatchedObject {
  uint32_t object = 0;
  uint32_t vehicle = 0;  // the vehicle found behind it, or 0
  uint32_t vtable = 0;
  uint32_t hit = 0;  // the guard event's number
  uint32_t steps_left = 0;
  uint32_t steps = 0;
  float last[3] = {};
};
constexpr uint32_t kWatchSteps = 600;  // about 30 s of physics steps
WatchedObject g_watched[8];
std::mutex g_watch_mutex;

void Watch(uint32_t object, uint32_t vehicle, uint64_t hit) {
  float xyz[3];
  if (!Readable(object, 80) || !MatrixPosition(object + 16, xyz)) return;
  std::lock_guard<std::mutex> lock(g_watch_mutex);
  WatchedObject* slot = nullptr;
  for (auto& watched : g_watched) {
    if (watched.object == object) return;  // already followed
    if (!slot && !watched.steps_left) slot = &watched;
  }
  if (!slot) return;
  *slot = {object, vehicle, LoadU32(object), uint32_t(hit), kWatchSteps, 0,
           {xyz[0], xyz[1], xyz[2]}};
}

}  // namespace

namespace {

// The local player, followed every physics step: health changes, jumps,
// falls, getting in and out of vehicles, and a status line every 100 steps
// (about 5 s), so that something seen in the game can be found in the log.
struct PlayerTrack {
  uint32_t ped = 0;
  uint32_t vehicle = 0;
  float health = NAN;
  float pos[3] = {};
  float fall_start_z = NAN;  // the z where the current descent began
  bool falling = false;
  uint32_t steps = 0;
  float move[3] = {};      // the previous frame's move
  uint32_t unchanged = 0;  // physics steps since the position last changed
  uint32_t snaps = 0, stalls = 0, kicks = 0;  // lines so far
};
PlayerTrack g_player;

void TrackPlayer() {
  const uint32_t ped = PlayerPed();
  float pos[3];
  if (!ped || !EntityPosition(ped, pos)) {
    if (g_player.ped) {
      __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp", "player: step=%u no ped",
                          GTA4_PhysicsStep());
    }
    g_player = {};
    return;
  }
  const float health = LoadF32(ped + kPedHealthOffset);
  const uint32_t vehicle = (LoadU32(ped + kPedVehicleFlagsOffset) & kPedInVehicleFlag)
                               ? LoadU32(ped + kPedVehicleOffset)
                               : 0;
  const uint32_t vehicle_vtable = vehicle && Readable(vehicle, 4) ? LoadU32(vehicle) : 0;
  const char* vehicle_class = vehicle ? VehicleClass(vehicle_vtable) : "none";
  if (!vehicle_class) vehicle_class = "other";
  const uint32_t step = GTA4_PhysicsStep();
  auto log = [&](const char* what, const char* detail) {
    __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                        "player: step=%u %s%s ped=%08X pos=%.2f,%.2f,%.2f health=%.1f "
                        "vehicle=%08X (%s)",
                        step, what, detail, ped, pos[0], pos[1], pos[2], health, vehicle,
                        vehicle_class);
  };
  if (ped != g_player.ped) {
    log("new ped", "");
    g_player = {};
    g_player.ped = ped;
    g_player.vehicle = vehicle;
    g_player.health = health;
    std::memcpy(g_player.pos, pos, sizeof(pos));
    return;
  }
  ++g_player.steps;
  char detail[96];
  const float dx = pos[0] - g_player.pos[0], dy = pos[1] - g_player.pos[1],
              dz = pos[2] - g_player.pos[2];
  const float moved = std::sqrt(dx * dx + dy * dy + dz * dz);
  if (std::isfinite(health) && std::isfinite(g_player.health) &&
      std::fabs(health - g_player.health) >= 1.0f) {
    snprintf(detail, sizeof(detail), " %.1f -> %.1f", g_player.health, health);
    log("health", detail);
  }
  if (vehicle != g_player.vehicle) {
    snprintf(detail, sizeof(detail), " from %08X", g_player.vehicle);
    log(vehicle ? "entered vehicle" : "left vehicle", detail);
  }
  g_player.vehicle = vehicle;
  g_player.health = health;
  if (!(g_player.steps % 100)) log("status", "");
  // The title runs two physics steps a frame and moves its entities once, so
  // every other step finds the position unchanged. Only a position that stays
  // the same for kStillSteps steps (two frames) means standing still; all the
  // comparisons below are between frames that moved.
  constexpr uint32_t kStillSteps = 4;
  const float prev = std::sqrt(g_player.move[0] * g_player.move[0] +
                               g_player.move[1] * g_player.move[1] +
                               g_player.move[2] * g_player.move[2]);
  const auto end_fall = [&] {
    if (g_player.falling) {
      snprintf(detail, sizeof(detail), " %.2f m from z=%.2f", g_player.fall_start_z - pos[2],
               g_player.fall_start_z);
      log("landed", detail);
    }
    g_player.falling = false;
    g_player.fall_start_z = NAN;
  };
  if (moved < 0.0005f) {
    if (++g_player.unchanged != kStillSteps) return;
    if (vehicle && prev >= 0.3f && g_player.stalls < 500) {
      ++g_player.stalls;
      snprintf(detail, sizeof(detail), " vehicle stopped dead after a frame of %.2f m", prev);
      log("STALL", detail);
    }
    end_fall();
    std::memset(g_player.move, 0, sizeof(g_player.move));
    return;
  }
  g_player.unchanged = 0;
  // 5 m or more in one frame on foot, or 15 m in a vehicle, is a jump.
  const bool jump = moved >= (vehicle ? 15.0f : 5.0f);
  if (jump) {
    snprintf(detail, sizeof(detail), " %.2f m from %.2f,%.2f,%.2f", moved, g_player.pos[0],
             g_player.pos[1], g_player.pos[2]);
    log("JUMP", detail);
  }
  // Falls: z going down; reported once it has dropped 3 m, and when it stops.
  if (dz < -0.03f && !jump) {
    if (!std::isfinite(g_player.fall_start_z)) g_player.fall_start_z = g_player.pos[2];
    if (!g_player.falling && g_player.fall_start_z - pos[2] >= 3.0f && !vehicle) {
      g_player.falling = true;
      snprintf(detail, sizeof(detail), " from z=%.2f", g_player.fall_start_z);
      log("falling", detail);
    }
  } else {
    end_fall();
  }
  if (!jump) {
    // Rubber-banding: a move against the previous frame's direction.
    const float dot = dx * g_player.move[0] + dy * g_player.move[1] + dz * g_player.move[2];
    if (prev >= 0.2f && moved >= 0.1f && dot < -0.5f * moved * prev && g_player.snaps < 1000) {
      ++g_player.snaps;
      snprintf(detail, sizeof(detail), " moved %.2f m against the previous frame's %.2f m", moved,
               prev);
      log("SNAPBACK", detail);
    }
    // The car thrown up: 0.15 m a frame more climb than the frame before
    // (about 3 m/s). Kerbs and ramps taken fast can do it too.
    if (vehicle && dz > 0.1f && dz - g_player.move[2] > 0.15f && g_player.kicks < 1000) {
      ++g_player.kicks;
      snprintf(detail, sizeof(detail), " climb %.2f -> %.2f m a frame, moving %.2f m",
               g_player.move[2], dz, moved);
      log("KICK", detail);
    }
  }
  g_player.move[0] = jump ? 0.0f : dx;
  g_player.move[1] = jump ? 0.0f : dy;
  g_player.move[2] = jump ? 0.0f : dz;
  std::memcpy(g_player.pos, pos, sizeof(pos));
}

}  // namespace

REXCVAR_DEFINE_BOOL(gta4_player_track_log, true, "GTA IV/Stability",
                    "Diagnostic: log the player's health changes, jumps, falls, vehicle changes "
                    "and a status line every 100 physics steps");

// The player's position, for the frame timing lines (android_collision_task_sync.cpp).
extern "C" bool GTA4_PlayerPosition(float xyz[3]) { return EntityPosition(PlayerPed(), xyz); }

// Called after each main physics step (android_collision_task_sync.cpp).
extern "C" void GTA4_StaleObjectWatchStep() {
  if (REXCVAR_GET(gta4_player_track_log)) TrackPlayer();
  std::lock_guard<std::mutex> lock(g_watch_mutex);
  for (auto& watched : g_watched) {
    if (!watched.steps_left) continue;
    --watched.steps_left;
    ++watched.steps;
    float xyz[3];
    const bool readable = Readable(watched.object, 80);
    const uint32_t vtable = readable ? LoadU32(watched.object) : 0;
    if (!readable || vtable != watched.vtable || !MatrixPosition(watched.object + 16, xyz)) {
      __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                          "matrix-watch: hit #%u object=%08X +%u steps %s (vtable %08X -> %08X); "
                          "watch ends",
                          watched.hit, watched.object, watched.steps,
                          readable ? "changed class" : "unmapped", watched.vtable, vtable);
      watched.steps_left = 0;
      continue;
    }
    const float dx = xyz[0] - watched.last[0], dy = xyz[1] - watched.last[1],
                dz = xyz[2] - watched.last[2];
    const float moved = std::sqrt(dx * dx + dy * dy + dz * dz);
    // Every 20 steps (about a second), at once on a move of 4 m or more in one
    // step (80 m/s at 20 steps a second), and at the end.
    if (moved >= 4.0f || !(watched.steps % 20) || !watched.steps_left) {
      float vehicle_pos[3] = {NAN, NAN, NAN};
      if (watched.vehicle) EntityPosition(watched.vehicle, vehicle_pos);
      __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                          "matrix-watch: hit #%u object=%08X +%u steps pos=%.2f,%.2f,%.2f "
                          "moved=%.2f player-dist=%.1f vehicle=%08X vehicle-pos=%.2f,%.2f,%.2f%s",
                          watched.hit, watched.object, watched.steps, xyz[0], xyz[1], xyz[2],
                          moved, DistanceToPlayer(xyz), watched.vehicle, vehicle_pos[0],
                          vehicle_pos[1], vehicle_pos[2], moved >= 4.0f ? " JUMP" : "");
    }
    std::memcpy(watched.last, xyz, sizeof(xyz));  // `moved` is per step
  }
}

static bool GuardedMatrixCopy(PPCContext& ctx, uint8_t* base, uint32_t object_offset,
                       uint32_t table_offset, const char* name) {
  if (!REXCVAR_GET(gta4_stale_object_guard)) return true;
  const uint32_t owner = ctx.r3.u32;
  const uint32_t out = ctx.r4.u32;
  // Which link of the chain failed, for the log.
  const char* stage = "owner";
  uint32_t link = 0;
  bool valid = Readable(owner + object_offset, 4) && Readable(owner + table_offset, 4) &&
               Readable(out, 64);
  const uint32_t object = valid ? REX_LOAD_U32(owner + object_offset) : 0;
  if (valid && object) {
    stage = "object";
    valid = Readable(object, 80);
    link = valid ? REX_LOAD_U32(object + 4) : 0;
    if (valid) stage = "link";
    valid = valid && Readable(link + 12, 4);
    const uint32_t typed = valid ? REX_LOAD_U32(link + 12) : 0;
    if (valid) stage = "typed";
    valid = valid && Readable(typed + 4, 1);
  }
  if (valid) return true;
  const uint64_t count = g_stale_objects.fetch_add(1, std::memory_order_relaxed) + 1;
  // The object is still there and only its link chain is broken: the title
  // would have copied its matrix before following the link.
  const bool object_readable = object && Readable(object, 80);
  const bool keep_object =
      object_readable && Readable(out, 64) && REXCVAR_GET(gta4_matrix_guard_keep_object);
  if (LogThis(count)) {
    __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                        "stale-object-guard: #%llu step=%u tid=%d %s owner=%08X object=%08X link=%08X "
                        "failed=%s out=%08X",
                        static_cast<unsigned long long>(count), GTA4_PhysicsStep(), gettid(),
                        name, owner, object, link, stage,
                        out);
    // Who the object belongs to and where it is, for matching a guard hit
    // with something seen in the game.
    const char* cls = nullptr;
    char where[24];
    const uint32_t vehicle = FindVehicle(owner, object, &cls, where, sizeof(where));
    const uint32_t owner_vtable = Readable(owner, 4) ? LoadU32(owner) : 0;
    const uint32_t object_vtable = object_readable ? LoadU32(object) : 0;
    float object_pos[3] = {NAN, NAN, NAN}, out_pos[3] = {NAN, NAN, NAN};
    float vehicle_pos[3] = {NAN, NAN, NAN};
    if (object_readable) MatrixPosition(object + 16, object_pos);
    MatrixPosition(out, out_pos);  // what out held before this call
    if (vehicle) EntityPosition(vehicle, vehicle_pos);
    __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                        "stale-object-guard: #%llu detail caller=%08X owner-vtable=%08X "
                        "object-vtable=%08X entity=%08X class=%s via=%s object-pos=%.2f,%.2f,%.2f "
                        "out-before=%.2f,%.2f,%.2f vehicle-pos=%.2f,%.2f,%.2f player-dist=%.1f "
                        "writes=%s",
                        static_cast<unsigned long long>(count), uint32_t(ctx.lr), owner_vtable,
                        object_vtable, vehicle, cls, where, object_pos[0], object_pos[1],
                        object_pos[2], out_pos[0], out_pos[1], out_pos[2], vehicle_pos[0],
                        vehicle_pos[1], vehicle_pos[2], DistanceToPlayer(object_pos),
                        keep_object ? "object-matrix" : "identity-at-origin");
    if (object_readable) Watch(object, vehicle, count);
  }
  if (keep_object) {
    // Both are guest memory in the same byte order: copy the 64 bytes as they
    // are. REX_RAW_ADDR adds the host offset of the physical range, where
    // these objects live.
    std::memcpy(REX_RAW_ADDR(out), REX_RAW_ADDR(object + 16), 64);
    return false;
  }
  if (Readable(out, 64)) {
    // The title's no-object path: identity rotation, zero translation, with
    // its 1.0/0.0 constants read from the same addresses (lis -32256).
    const uint32_t one = REX_LOAD_U32(0x82000000u + 3400);
    const uint32_t zero = REX_LOAD_U32(0x82000000u + 2612);
    const uint32_t layout[9][2] = {{0, one},  {4, zero},  {8, zero},  {16, zero}, {20, one},
                                   {24, zero}, {32, zero}, {36, zero}, {40, one}};
    for (const auto& [offset, bits] : layout) REX_STORE_U32(out + offset, bits);
    for (uint32_t offset = 48; offset < 64; offset += 4) REX_STORE_U32(out + offset, 0);
  }
  return false;
}

// sub_8297CE78 walks an object's child table (object+48+648+i*4) and reads the
// child's words at +100 and +108 straight away: the same freed-object race, a
// crash with the game standing still (2026-10-09). The edits that
// tools/apply_generated_patches.py makes in the generated code ask here after
// every load from such a table (CHILD_SITES there: both loops of sub_8297CE78,
// sub_8297AF90, sub_8297B1B8, sub_8297B798, sub_82998860, sub_829C06A0 and
// sub_829CB3B8, which hold most of the crash sites seen) and, for a child that
// is no longer a live object, use the instance itself, as the title's getter
// does for an instance without children.
//
// A child has the layout of that instance: it writes +52, +56, +100 and +108,
// and sub_8296E638 (its only caller is this loop) runs entry_count at +1184
// over 176-byte vector entries from +128, so at most (1184 - 128) / 176 = 6.
// A live child is therefore 16-byte aligned and writable through +1187 with
// an entry count of 0..6. "Readable" alone was not enough: crashes on
// 2026-12-07..12 came from children that pointed into the title's read-only
// data (entries at 0x832FFF40 and 0x832FFEC0, recurring exactly: most likely an
// object header read as a pointer once the child's memory was reused) and
// sub_8296B0E8 then stored into them.
namespace {
constexpr uint32_t kChildBytes = 1188;
constexpr uint32_t kChildEntryCountOffset = 1184;
constexpr int32_t kChildMaxEntries = 6;
}  // namespace

// The reason a child is not a live object, or nullptr; *entries gets its entry
// count when it was readable.
static const char* ChildProblem(uint32_t child, int32_t* entries) {
  if (child & 0xF) return "misaligned";
  if (!Writable(child, kChildBytes)) return Readable(child, 4) ? "read-only" : "unmapped";
  const int32_t count = int32_t(LoadU32(child + kChildEntryCountOffset));
  if (entries) *entries = count;
  if (count < 0 || count > kChildMaxEntries) return "entry-count";
  return nullptr;
}

extern "C" bool GTA4_StaleChildGuard(uint32_t child) {
  if (!REXCVAR_GET(gta4_stale_object_guard)) return true;
  int32_t entries = 0;
  const char* reason = ChildProblem(child, &entries);
  if (!reason) return true;
  const uint64_t count = g_stale_objects.fetch_add(1, std::memory_order_relaxed) + 1;
  if (LogThis(count)) {
    const uint32_t word0 = Readable(child, 4) ? LoadU32(child) : 0;
    __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                        "stale-object-guard: #%llu step=%u tid=%d child-table child=%08X reason=%s word0=%08X "
                        "entries=%d",
                        static_cast<unsigned long long>(count), GTA4_PhysicsStep(), gettid(),
                        child, reason, word0, entries);
  }
  return false;
}

extern "C" void sub_8296E480(PPCContext& ctx, uint8_t* base) {
  if (GuardedMatrixCopy(ctx, base, 56, 112, "sub_8296E480")) __imp__sub_8296E480(ctx, base);
}

// Same routine for the object at owner+52 (table at owner+104).
extern "C" void sub_8296E310(PPCContext& ctx, uint8_t* base) {
  if (GuardedMatrixCopy(ctx, base, 52, 104, "sub_8296E310")) __imp__sub_8296E310(ctx, base);
}

// sub_82477EF0 walks the title's global entity list every frame and calls
// sub_82477E30 for each entity's children (entity+652+i*4), the table
// sub_8297CE78 reads. A collision left small integers in it (child=00000B32,
// then 00000002, 2026-10-10): sub_8297CE78's guard took its empty path, and
// sub_82477E30 then faulted reading the child's +52. A child that is not a
// live object is skipped; the next frame walks the table again.
//
// sub_82477E30 then goes over the child's contact points (+128 + i*176, count
// at +1184) and, for each whose flags byte at +165 has 0x40 and 0x80 set,
// calls sub_82476E38 on it, which reads the collider at point+160 and the
// objects at collider+60/+64 and calls their virtual methods (sub_8296BF78 ->
// sub_8296B760, slot 88). Three crashes on 2026-12-12/13 came from there: a
// child that was not a live object, and twice an object whose vtable read 0
// (one that had been released and reset while a contact still referenced it).
// Such a child is skipped too.
namespace {
constexpr uint32_t kContactBase = 128;
constexpr uint32_t kContactSize = 176;
constexpr uint32_t kContactFlags = 165;
constexpr uint32_t kContactCollider = 160;

// The reason an object at `object` (from collider+60/+64) cannot take the
// virtual calls sub_82476E38 makes, or nullptr. 0 is fine (the title checks).
const char* ColliderObjectProblem(uint32_t object) {
  if (!object) return nullptr;
  if (!Readable(object, 200)) return "object-unmapped";
  const uint32_t vtable = LoadU32(object);
  if (!vtable) return "object-vtable-0";
  if (!Readable(vtable, 92)) return "object-vtable-unmapped";
  return nullptr;
}

// The reason sub_82477E30 cannot process `child`, or nullptr.
const char* ContactChildProblem(uint32_t child, uint32_t* where) {
  *where = child;
  int32_t entries = 0;
  if (const char* reason = ChildProblem(child, &entries)) return reason;
  for (int32_t i = 0; i < entries; ++i) {
    const uint32_t contact = child + kContactBase + uint32_t(i) * kContactSize;
    const uint32_t flags = LoadU32(contact + (kContactFlags & ~3u)) >> (8 * (3 - (kContactFlags & 3)));
    if ((flags & 0xC0) != 0xC0) continue;
    *where = contact;
    const uint32_t collider = LoadU32(contact + kContactCollider);
    if (!Readable(collider, 116)) return "collider-unmapped";
    for (uint32_t offset : {60u, 64u}) {
      *where = collider + offset;
      if (const char* reason = ColliderObjectProblem(LoadU32(collider + offset))) return reason;
    }
  }
  return nullptr;
}
}  // namespace

extern "C" void sub_82477E30(PPCContext& ctx, uint8_t* base) {
  const uint32_t child = ctx.r3.u32;
  if (!REXCVAR_GET(gta4_stale_object_guard) || !Readable(child + 52, 8)) {
    if (REXCVAR_GET(gta4_stale_object_guard)) {
      const uint64_t count = g_stale_objects.fetch_add(1, std::memory_order_relaxed) + 1;
      if (LogThis(count)) {
        __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                            "stale-object-guard: #%llu step=%u tid=%d sub_82477E30 child=%08X",
                            static_cast<unsigned long long>(count), GTA4_PhysicsStep(), gettid(),
                        child);
      }
      return;
    }
    __imp__sub_82477E30(ctx, base);
    return;
  }
  uint32_t where = 0;
  if (const char* reason = ContactChildProblem(child, &where)) {
    const uint64_t count = g_stale_objects.fetch_add(1, std::memory_order_relaxed) + 1;
    if (LogThis(count)) {
      __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                          "stale-object-guard: #%llu step=%u tid=%d sub_82477E30 child=%08X reason=%s at=%08X",
                          static_cast<unsigned long long>(count), GTA4_PhysicsStep(), gettid(),
                        child, reason, where);
    }
    return;
  }
  __imp__sub_82477E30(ctx, base);
}

// --- The pool these instances come from --------------------------------------
// sub_82952FD8(pool r3, flag r4) takes an entity from the pool's free stack
// (pool+4: array of entity pointers, pool+8: their count, pool+12: a critical
// section) and initializes its instance at entity+48 (sub_8296DB98).
// sub_8296DA90(pool r3, entity r4) gives entities back under the same lock:
// the entity itself when its instance has no children (instance+124 == 0),
// otherwise the entity of every child (child - 48), and then zeroes the child
// count. Neither checks what it pushes or pops. On 2026-12-12 a child table
// held a small integer; its release pushed 0x420 onto the free stack, the next
// allocation (sub_829C06A0 on a worker thread) initialized 0x450 and crashed
// writing guest 0x4A0. An entity given back twice is worse: the pool then hands
// the same memory to two owners, which is what the stale child tables look
// like from the outside.
//
// Under the pool's own lock (recursive, so the original takes it again inside),
// a release now skips entities that are not live, are already on the free
// stack or appear twice, and an allocation drops a top entry that is not a live
// entity. Every skip is logged with the guest caller (lr) for finding the code
// that gives entities back twice.
namespace {

constexpr uint32_t kEntityInstanceOffset = 48;
constexpr uint32_t kPoolArrayOffset = 4;
constexpr uint32_t kPoolCountOffset = 8;
constexpr uint32_t kPoolLockOffset = 12;
constexpr uint32_t kInstanceChildCountOffset = 124;
constexpr uint32_t kInstanceChildTableOffset = 648;
// The child table ends where the entry count at +1184 begins.
constexpr int32_t kInstanceMaxChildren =
    int32_t(kChildEntryCountOffset - kInstanceChildTableOffset) / 4;
constexpr int32_t kPoolMaxFree = 1 << 16;

// An entity is live when it is aligned and writable through its instance.
bool EntityLive(uint32_t entity) {
  return !(entity & 0xF) && Writable(entity, kEntityInstanceOffset + kChildBytes);
}

// Whether `entity` is on the pool's free stack (called under the pool lock).
bool OnFreeStack(uint32_t pool, uint32_t entity) {
  const int32_t count = int32_t(LoadU32(pool + kPoolCountOffset));
  const uint32_t array = LoadU32(pool + kPoolArrayOffset);
  if (count <= 0 || count > kPoolMaxFree || !Readable(array, uint32_t(count) * 4)) return false;
  for (int32_t i = 0; i < count; ++i) {
    if (LoadU32(array + uint32_t(i) * 4) == entity) return true;
  }
  return false;
}

// The last allocations and releases, so that a bad one can be shown with the
// history of its entity. sub_82998860 also has an inlined release, which does
// not pass through here.
struct PoolEvent {
  uint32_t step = 0;
  int32_t tid = 0;
  uint32_t entity = 0;
  uint32_t caller = 0;
  // 'A' allocated, 'R' released, 'C' released as a child, 'X' the instance took
  // a contact in sub_8296E288 while composite and kept its entity.
  char operation = 0;
};
constexpr uint32_t kPoolEvents = 16384;
PoolEvent g_pool_events[kPoolEvents];
uint32_t g_pool_event_next = 0;
std::mutex g_pool_event_mutex;
std::atomic<uint32_t> g_pool_history_dumps{0};

void RecordPool(char operation, uint32_t entity, uint32_t caller) {
  std::lock_guard<std::mutex> lock(g_pool_event_mutex);
  g_pool_events[g_pool_event_next++ % kPoolEvents] = {GTA4_PhysicsStep(), gettid(), entity, caller,
                                                      operation};
}

// Logs the newest events of `entity`, newest first.
void DumpPoolHistory(uint32_t entity) {
  if (g_pool_history_dumps.fetch_add(1, std::memory_order_relaxed) >= 200) return;
  PoolEvent found[16];
  int count = 0;
  {
    std::lock_guard<std::mutex> lock(g_pool_event_mutex);
    for (uint32_t back = 1; back <= kPoolEvents && back <= g_pool_event_next && count < 16; ++back) {
      const PoolEvent& event = g_pool_events[(g_pool_event_next - back) % kPoolEvents];
      if (event.entity == entity) found[count++] = event;
    }
  }
  for (int i = 0; i < count; ++i) {
    __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                        "pool-history: entity=%08X -%d %c step=%u tid=%d caller=%08X", entity, i,
                        found[i].operation, found[i].step, found[i].tid, found[i].caller);
  }
}

// The two objects a manifold is about (instance+52 and +56, as sub_8296E310
// and sub_8296E480 read them): where they are and which vehicle they belong to.
std::atomic<uint32_t> g_pair_lines{0};
void LogPair(const char* what, uint32_t instance) {
  if (!Readable(instance, 60) || g_pair_lines.fetch_add(1, std::memory_order_relaxed) >= 600) return;
  for (uint32_t offset : {52u, 56u}) {
    const uint32_t object = LoadU32(instance + offset);
    float xyz[3] = {NAN, NAN, NAN};
    const bool readable = object && Readable(object, 80);
    if (readable) MatrixPosition(object + 16, xyz);
    const char* cls = "none";
    char where[24] = "-";
    const uint32_t vehicle = readable ? FindVehicle(0, object, &cls, where, sizeof(where)) : 0;
    float vehicle_pos[3] = {NAN, NAN, NAN};
    if (vehicle) EntityPosition(vehicle, vehicle_pos);
    __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                        "pair: %s instance=%08X +%u object=%08X vtable=%08X link=%08X "
                        "pos=%.2f,%.2f,%.2f player-dist=%.1f vehicle=%08X (%s via %s) "
                        "vehicle-pos=%.2f,%.2f,%.2f",
                        what, instance, offset, object, readable ? LoadU32(object) : 0,
                        readable ? LoadU32(object + 4) : 0, xyz[0], xyz[1], xyz[2],
                        DistanceToPlayer(xyz), vehicle, cls, where, vehicle_pos[0], vehicle_pos[1],
                        vehicle_pos[2]);
  }
}

void LogPool(const char* operation, const char* reason, uint32_t pool, uint32_t entity,
             uint32_t caller) {
  const uint64_t count = g_stale_objects.fetch_add(1, std::memory_order_relaxed) + 1;
  if (LogThis(count)) {
    __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                        "stale-object-guard: #%llu step=%u tid=%d pool-%s pool=%08X entity=%08X reason=%s "
                        "caller=%08X",
                        static_cast<unsigned long long>(count), GTA4_PhysicsStep(), gettid(),
                        operation, pool, entity, reason,
                        caller);
    LogPair(reason, entity + kEntityInstanceOffset);
  }
  DumpPoolHistory(entity);
}

// Holds the pool's critical section, as sub_8285FF50/sub_8285FFA0 do: only
// when the section is initialized (its first word is non-zero). The kernel
// calls see the section in r3; r3, r4 and lr are kept for the caller.
class PoolLock {
 public:
  PoolLock(PPCContext& ctx, uint8_t* base, uint32_t pool)
      : ctx_(ctx), base_(base), section_(pool + kPoolLockOffset) {
    locked_ = Readable(section_, 4) && LoadU32(section_) != 0;
    if (locked_) Call(__imp__RtlEnterCriticalSection);
  }
  ~PoolLock() {
    if (locked_) Call(__imp__RtlLeaveCriticalSection);
  }
  PoolLock(const PoolLock&) = delete;
  PoolLock& operator=(const PoolLock&) = delete;

 private:
  void Call(void (*function)(PPCContext&, uint8_t*)) {
    const uint64_t r3 = ctx_.r3.u64;
    const uint64_t r4 = ctx_.r4.u64;
    const auto lr = ctx_.lr;
    ctx_.r3.u64 = section_;
    function(ctx_, base_);
    ctx_.r3.u64 = r3;
    ctx_.r4.u64 = r4;
    ctx_.lr = lr;
  }

  PPCContext& ctx_;
  uint8_t* base_;
  uint32_t section_;
  bool locked_ = false;
};

}  // namespace

extern "C" void sub_8296DA90(PPCContext& ctx, uint8_t* base) {
  const uint32_t pool = ctx.r3.u32;
  const uint32_t entity = ctx.r4.u32;
  if (!REXCVAR_GET(gta4_stale_object_guard) || !Readable(pool, kPoolLockOffset + 4)) {
    __imp__sub_8296DA90(ctx, base);
    return;
  }
  const uint32_t caller = uint32_t(ctx.lr);
  PoolLock lock(ctx, base, pool);
  if (!EntityLive(entity)) {
    LogPool("release", "dead-entity", pool, entity, caller);
    return;
  }
  const uint32_t instance = entity + kEntityInstanceOffset;
  const int32_t children = int32_t(LoadU32(instance + kInstanceChildCountOffset));
  if (children == 0) {
    if (OnFreeStack(pool, entity)) {
      LogPool("release", "already-free", pool, entity, caller);
      return;
    }
    RecordPool('R', entity, caller);
    __imp__sub_8296DA90(ctx, base);
    return;
  }
  if (children < 0 || children > kInstanceMaxChildren) {
    LogPool("release", "child-count", pool, entity, caller);
    StoreU32(instance + kInstanceChildCountOffset, 0);
    return;
  }
  // Slot 0 is the instance itself (see sub_8296E288 below).
  if (REXCVAR_GET(gta4_composite_manifold_fix) &&
      LoadU32(instance + kInstanceChildTableOffset) != instance) {
    LogPool("release", "slot0-restored", pool, entity, caller);
    StoreU32(instance + kInstanceChildTableOffset, instance);
  }
  // Keep only children whose entities can go back: live, not already free,
  // not listed twice.
  int32_t kept = 0;
  for (int32_t i = 0; i < children; ++i) {
    const uint32_t child = LoadU32(instance + kInstanceChildTableOffset + uint32_t(i) * 4);
    const uint32_t child_entity = child - kEntityInstanceOffset;
    const char* reason = nullptr;
    if (ChildProblem(child, nullptr) || !EntityLive(child_entity)) {
      reason = "dead-child";
    } else if (OnFreeStack(pool, child_entity)) {
      reason = "already-free";
    } else {
      for (int32_t j = 0; j < kept && !reason; ++j) {
        if (LoadU32(instance + kInstanceChildTableOffset + uint32_t(j) * 4) == child) {
          reason = "duplicate-child";
        }
      }
    }
    if (reason) {
      LogPool("release", reason, pool, child_entity, caller);
      continue;
    }
    StoreU32(instance + kInstanceChildTableOffset + uint32_t(kept) * 4, child);
    ++kept;
    RecordPool('C', child_entity, caller);
  }
  if (kept != children) StoreU32(instance + kInstanceChildCountOffset, uint32_t(kept));
  // With nothing left the title would give back nothing and zero the count,
  // as just done; with a count of 0 the original would push the entity itself,
  // which is slot 0 of its own table and was just checked in the loop.
  if (kept) __imp__sub_8296DA90(ctx, base);
}

extern "C" void sub_82952FD8(PPCContext& ctx, uint8_t* base) {
  const uint32_t pool = ctx.r3.u32;
  if (!REXCVAR_GET(gta4_stale_object_guard) || !Readable(pool, kPoolLockOffset + 4)) {
    __imp__sub_82952FD8(ctx, base);
    return;
  }
  const uint32_t caller = uint32_t(ctx.lr);
  PoolLock lock(ctx, base, pool);
  for (;;) {
    const int32_t count = int32_t(LoadU32(pool + kPoolCountOffset));
    const uint32_t array = LoadU32(pool + kPoolArrayOffset);
    if (count <= 0 || count > kPoolMaxFree) break;
    const uint32_t slot = array + uint32_t(count - 1) * 4;
    if (!Readable(slot, 4)) break;
    const uint32_t top = LoadU32(slot);
    if (EntityLive(top)) break;
    LogPool("allocate", "dead-entity", pool, top, caller);
    StoreU32(pool + kPoolCountOffset, uint32_t(count - 1));
  }
  // The original takes the (recursive) lock again and pops the cleaned stack;
  // its result in r3 survives the unlock.
  __imp__sub_82952FD8(ctx, base);
  if (ctx.r3.u32) RecordPool('A', ctx.r3.u32 - kEntityInstanceOffset, caller);
}

// --- Adding a contact to a composite manifold -------------------------------
// The child table of a composite manifold starts with the manifold itself:
// sub_829569E0 stores a new instance in its own slot 0 (count 1) in one case,
// and the two builders (sub_829C06A0, sub_82998860) put it there
// again each time they rebuild the table; the real children start at slot 1.
// Giving back the whole table is therefore right when a pair ends, but
// sub_8296E288(instance r3, contact r4) does the same before it adds a contact
// to an instance with a count above 1, and goes on using the instance. Its
// entity is then on the free stack while the pair still owns it: the next
// allocation hands it out again, possibly to the same pair as its own child
// (a table that lists it twice, seen in every frame on 2026-12-22 at 12:45:38,
// caller 8296E2BC), and two owners overwrite each other's contacts.
//
// Here the instance keeps its entity: slots 1.. are given back and the count
// is zeroed, the state the title leaves behind too.
//
// An instance with a count of 1 takes contacts without a release. The third
// one (+128 + 2*176 = 480..655) overwrites slot 0 at +648 with the two
// halfwords at contact+168, small integers, which the release of the pair would
// then push onto the free stack. The count stays 1 (sub_82477EF0 treats 1 and
// 0 differently) and sub_8296DA90 above restores slot 0 before it reads it.
namespace {
constexpr uint32_t kPoolOwnerAddress = 0x831CD9C0;  // lis -31971, -9792; the pool at +12
std::atomic<uint64_t> g_composite_contacts{0};
}  // namespace

extern "C" void sub_8296E288(PPCContext& ctx, uint8_t* base) {
  const uint32_t instance = ctx.r3.u32;
  const int32_t children = Readable(instance + kInstanceChildCountOffset, 4)
                               ? int32_t(LoadU32(instance + kInstanceChildCountOffset))
                               : 0;
  if (children <= 1 || children > kInstanceMaxChildren) {
    __imp__sub_8296E288(ctx, base);
    return;
  }
  const bool fix = REXCVAR_GET(gta4_composite_manifold_fix);
  const uint64_t count = g_composite_contacts.fetch_add(1, std::memory_order_relaxed) + 1;
  if (LogThis(count)) {
    __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                        "composite-contact: #%llu step=%u tid=%d instance=%08X children=%d "
                        "slot0=%08X slot1=%08X contacts=%d caller=%08X fix=%d",
                        static_cast<unsigned long long>(count), GTA4_PhysicsStep(), gettid(),
                        instance, children, LoadU32(instance + kInstanceChildTableOffset),
                        LoadU32(instance + kInstanceChildTableOffset + 4),
                        int32_t(LoadU32(instance + kChildEntryCountOffset)), uint32_t(ctx.lr),
                        int(fix));
    if (count <= 40 || !(count % 20)) LogPair("composite-contact", instance);
  }
  RecordPool('X', instance - kEntityInstanceOffset, uint32_t(ctx.lr));
  const uint32_t owner = fix && Readable(kPoolOwnerAddress, 4) ? LoadU32(kPoolOwnerAddress) : 0;
  const uint32_t pool = owner && Readable(owner + 12, 4) ? LoadU32(owner + 12) : 0;
  if (pool) {
    const uint64_t r3 = ctx.r3.u64;
    const uint64_t r4 = ctx.r4.u64;
    const auto lr = ctx.lr;
    for (int32_t i = 1; i < children; ++i) {
      const uint32_t child = LoadU32(instance + kInstanceChildTableOffset + uint32_t(i) * 4);
      if (child == instance) continue;
      ctx.r3.u64 = pool;
      ctx.r4.u64 = child - kEntityInstanceOffset;
      ctx.lr = 0x8296E2BC;  // where the title's own release returns to
      sub_8296DA90(ctx, base);
    }
    StoreU32(instance + kInstanceChildCountOffset, 0);
    ctx.r3.u64 = r3;
    ctx.r4.u64 = r4;
    ctx.lr = lr;
  }
  __imp__sub_8296E288(ctx, base);
}
