// Engine commands for the macOS build only; the iOS app does not contain them.
//
// "cmd <text>" in the input script (input_script.cpp) queues a command here, which the game's main
// thread runs at the start of its next frame:
//
//   peek <hex> [words]     print guest memory; a leading * follows a pointer first
//   poke <hex> <hex>       store a word
//   find <text>            list the strings in memory that contain the text
//   levels                 list the engine's levels and the current one
//   state                  print the current level and the loading screen's state
//   level <name or index>  go to a level, as the scripts' GoToNewLevel does
//   hold <hex> <hex>       store a word every frame ("hold off" ends it)
//
// Addresses belong to default.xex 0.0.0.5 (title 57520812, media 61D8E1DE).

#include "lhp57_pch.h"

#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <strings.h>
#include <unistd.h>

#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

REX_EXTERN(sub_8268C318);
REX_EXTERN(sub_8268BC28);
REX_EXTERN(sub_8268B6C0);

namespace {
std::mutex g_lock;
std::vector<std::string> g_commands;
std::vector<std::pair<std::string, uint32_t>> g_held;

bool Readable(uint32_t address) {
  return address % 4 == 0 && ((address >= 0x40000000 && address < 0x80000000) ||
                              (address >= 0x82000000 && address < 0x82D10000) ||
                              (address >= 0xA0000000 && address < 0xFFFF0000));
}

// "82770000", "*82770000+e0" or "**82770000+18+40": each * follows one pointer, after which the
// next offset is added. Returns 0 when a pointer on the way is not one.
uint32_t Resolve(uint8_t* base, const std::string& text) {
  size_t stars = text.find_first_not_of('*');
  if (stars == std::string::npos) return 0;
  std::istringstream parts(text.substr(stars));
  std::string part;
  uint32_t at = 0;
  for (size_t i = 0; std::getline(parts, part, '+'); ++i) {
    if (i > 0 && i <= stars) {
      if (!Readable(at)) return 0;
      at = REX_LOAD_U32(at);
    }
    at += static_cast<uint32_t>(std::strtoul(part.c_str(), nullptr, 16));
  }
  return Readable(at) ? at : 0;
}

// The level table: address, number of levels. An entry has 160 bytes: name at +72, index at
// +100. sub_8268C318 changes the level (r3: the level manager, r4: index, r5: 0).
constexpr uint32_t kLevels = 0x82C5BC28, kLevelCount = 0x82C5BC34;
constexpr uint32_t kLevelManager = 0x82AD2720;

const char* LevelName(uint8_t* base, uint32_t level) {
  const uint32_t name = level ? REX_LOAD_U32(level + 72) : 0;
  return name ? reinterpret_cast<const char*>(rex::memory::GuestPtr(base, name)) : "-";
}

// sub_8268BC28 returns the running scene, whose level is at +12; sub_8268B6C0 the level being loaded, or 0.
uint32_t CurrentLevel(PPCContext& ctx, uint8_t* base, bool next) {
  if (!REX_LOAD_U32(0x82C4F638)) return 0;  // the scene manager is made during startup
  const PPCContext saved = ctx;
  if (next) {
    sub_8268B6C0(ctx, base);
  } else {
    sub_8268BC28(ctx, base);
  }
  uint32_t level = ctx.r3.u32;
  ctx = saved;
  if (level && !next) level = REX_LOAD_U32(level + 12);
  return level;
}

void Run(PPCContext& ctx, uint8_t* base, const std::string& text) {
  std::istringstream words(text);
  std::string name;
  words >> name;
  if (name == "peek") {
    std::string where;
    uint32_t count = 16;
    words >> where >> count;
    const uint32_t at = Resolve(base, where);
    if (!at) {
      std::fprintf(stderr, "peek %s: not readable\n", where.c_str());
      return;
    }
    for (uint32_t i = 0; i < count; ++i) {
      if (i % 8 == 0) std::fprintf(stderr, "%speek %08X:", i ? "\n" : "", at + 4 * i);
      std::fprintf(stderr, " %08X", REX_LOAD_U32(at + 4 * i));
    }
    std::fprintf(stderr, "\n");
  } else if (name == "poke" || name == "hold") {
    std::string where, value;
    words >> where >> value;
    if (where == "off") {
      g_held.clear();
      return;
    }
    const uint32_t word = static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 16));
    if (name == "hold") {
      g_held.emplace_back(where, word);
    } else if (const uint32_t at = Resolve(base, where)) {
      REX_STORE_U32(at, word);
    }
  } else if (name == "floats") {
    // "floats <below> <gap>": heap addresses of a number above 0 and below <below> whose neighbour <gap> bytes on is <below>.
    float most = 100;
    uint32_t gap = 8, found = 0;
    words >> most >> gap;
    const uint32_t wanted = std::bit_cast<uint32_t>(most);
    for (uint32_t page = 0x40000000; page < 0x50000000; page += 0x1000) {
      if (!Readable(page) || !Readable(page + 0xFFC)) continue;
      for (uint32_t at = page; at < page + 0x1000 - gap; at += 4) {
        if (REX_LOAD_U32(at + gap) != wanted) continue;
        const float now = std::bit_cast<float>(uint32_t(REX_LOAD_U32(at)));
        if (now > 0.5f && now < most && ++found <= 200) std::fprintf(stderr, "float %08X %g\n", at, now);
      }
    }
    std::fprintf(stderr, "floats: %u\n", found);
  } else if (name == "levels") {
    const uint32_t table = REX_LOAD_U32(kLevels), count = REX_LOAD_U32(kLevelCount);
    std::fprintf(stderr, "levels: %u, now %s\n", count, LevelName(base, CurrentLevel(ctx, base, false)));
    for (uint32_t i = 0; i < count && i < 2000; ++i) {
      std::fprintf(stderr, "level %u %s\n", i, LevelName(base, table + 160 * i));
    }
  } else if (name == "state") {
    std::fprintf(stderr, "state: %s next %s\n", LevelName(base, CurrentLevel(ctx, base, false)),
                 LevelName(base, CurrentLevel(ctx, base, true)));
  } else if (name == "level") {
    std::string which;
    words >> which;
    const uint32_t table = REX_LOAD_U32(kLevels), count = REX_LOAD_U32(kLevelCount);
    for (uint32_t i = 0; i < count; ++i) {
      if (which != std::to_string(i) && strcasecmp(which.c_str(), LevelName(base, table + 160 * i))) continue;
      std::fprintf(stderr, "level: from %s to %u %s\n", LevelName(base, CurrentLevel(ctx, base, false)), i,
                   LevelName(base, table + 160 * i));
      const PPCContext saved = ctx;
      ctx.r3.u64 = kLevelManager;
      ctx.r4.s64 = i;
      ctx.r5.u64 = 0;
      sub_8268C318(ctx, base);
      ctx = saved;
      return;
    }
    std::fprintf(stderr, "level: no %s\n", which.c_str());
  } else if (name == "find") {
    // "find <text>": every string in the heaps and the image's data that contains the text.
    std::string wanted;
    std::getline(words >> std::ws, wanted);
    uint32_t found = 0;
    for (uint64_t page = 0x40000000; page < 0xC0000000; page += 0x1000) {
      if (page == 0x50000000) page = 0x82A00000;
      if (page == 0x82D10000) page = 0xA0000000;
      static char bytes[0x1000];
      mach_vm_size_t copied = 0;
      if (mach_vm_read_overwrite(mach_task_self(), mach_vm_address_t(base + page), sizeof(bytes),
                                 mach_vm_address_t(bytes), &copied) != KERN_SUCCESS) continue;
      for (size_t i = 0; i + wanted.size() < 0x1000; ++i) {
        if (strncasecmp(bytes + i, wanted.c_str(), wanted.size()) != 0) continue;
        size_t from = i, to = i;
        while (from > 0 && i - from < 60 && bytes[from - 1] >= 0x20 && bytes[from - 1] < 0x7F) --from;
        while (to < 0xFFF && to - i < 60 && bytes[to] >= 0x20 && bytes[to] < 0x7F) ++to;
        if (++found <= 400) std::fprintf(stderr, "find %08X %.*s\n", uint32_t(page + from), int(to - from), bytes + from);
        i = to;
      }
    }
    std::fprintf(stderr, "find: %u\n", found);
  } else {
    std::fprintf(stderr, "cmd: unknown %s\n", name.c_str());
  }
}
}  // namespace

void RunEngineCommand(const std::string& text) {
  std::lock_guard lock(g_lock);
  g_commands.push_back(text);
}

// sub_82318808 ends a frame, in play and on loading screens: queued commands run there, on the main thread.
REX_EXTERN(__imp__sub_82318808);
REX_HOOK_RAW(sub_82318808) {
  std::vector<std::string> commands;
  {
    std::lock_guard lock(g_lock);
    commands.swap(g_commands);
  }
  for (const std::string& text : commands) Run(ctx, base, text);
  for (const auto& [where, value] : g_held) {
    if (const uint32_t at = Resolve(base, where)) REX_STORE_U32(at, value);
  }
  __imp__sub_82318808(ctx, base);
}
