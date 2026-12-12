// sub_8296E480(owner r3, out r4) copies the world matrix of the object at
// owner+56 into out, following object->[4]->[12] to a type check and a
// skeleton query; with no object it writes an identity matrix instead. The
// title frees such objects on another thread while this one still holds the
// owner, a race the console's timing hid: the faster renderer exposes it as
// a crash on an unmapped page inside this function. When the object's
// pointer chain no longer leads to mapped memory, take the title's own
// no-object path rather than fault.
#include <android/log.h>

#include <atomic>
#include <cstdint>

#include <rex/cvar.h>
#include <rex/runtime.h>

#include "gta4_init.h"

REXCVAR_DEFINE_BOOL(gta4_stale_object_guard, true, "GTA IV/Stability",
                    "Treat an object whose pointers lead to unmapped memory as absent in "
                    "sub_8296E480, sub_8296E310 and sub_82477E30, and a stale child in an "
                    "instance's child table as the instance itself (sub_8297CE78 and six "
                    "other readers), instead of crashing");

namespace {

std::atomic<uint64_t> g_stale_objects{0};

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

}  // namespace

// Both copy routines share one layout: owner+object_offset -> object (matrix
// at +16, link at +4), link+12 -> typed object (type byte at +4), owner+
// table_offset read for the skeleton query. Returns false (after writing the
// title's no-object identity) when that chain no longer leads to mapped
// memory; true when the original should run.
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
  if (count <= 32 || !(count % 1024)) {
    __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                        "stale-object-guard: #%llu %s owner=%08X object=%08X link=%08X "
                        "failed=%s out=%08X",
                        static_cast<unsigned long long>(count), name, owner, object, link, stage,
                        out);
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

extern "C" bool GTA4_StaleChildGuard(uint32_t child) {
  if (!REXCVAR_GET(gta4_stale_object_guard)) return true;
  const char* reason = nullptr;
  int32_t entries = 0;
  if (child & 0xF) {
    reason = "misaligned";
  } else if (!Writable(child, kChildBytes)) {
    reason = Readable(child, 4) ? "read-only" : "unmapped";
  } else {
    entries = int32_t(LoadU32(child + kChildEntryCountOffset));
    if (entries < 0 || entries > kChildMaxEntries) reason = "entry-count";
  }
  if (!reason) return true;
  const uint64_t count = g_stale_objects.fetch_add(1, std::memory_order_relaxed) + 1;
  if (count <= 32 || !(count % 1024)) {
    const uint32_t word0 = Readable(child, 4) ? LoadU32(child) : 0;
    __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                        "stale-object-guard: #%llu child-table child=%08X reason=%s word0=%08X "
                        "entries=%d",
                        static_cast<unsigned long long>(count), child, reason, word0, entries);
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
// sub_82477E30 then faulted reading the child's +52. A child that does not
// lead to mapped memory is skipped; the next frame walks the table again.
extern "C" void sub_82477E30(PPCContext& ctx, uint8_t* base) {
  const uint32_t child = ctx.r3.u32;
  if (!REXCVAR_GET(gta4_stale_object_guard) || Readable(child + 52, 8)) {
    __imp__sub_82477E30(ctx, base);
    return;
  }
  const uint64_t count = g_stale_objects.fetch_add(1, std::memory_order_relaxed) + 1;
  if (count <= 8 || !(count % 1024)) {
    __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                        "stale-object-guard: #%llu sub_82477E30 child=%08X",
                        static_cast<unsigned long long>(count), child);
  }
}
