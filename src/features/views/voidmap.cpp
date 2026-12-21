#include "core/binary.hpp"
#include "features/views/voidmap.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <optional>
#include <utility>

#include "app/lang.hpp"
#include "app/remote.hpp"
#include "app/settings.hpp"
#include "app/ui/builder.hpp"
#include "game/env.hpp"
#include "game/gamedata.hpp"
#include "game/link.hpp"
#include "game/offsets.hpp"
#include "game/phive.hpp"
#include "platform/libc_imports.hpp"
#include "platform/log.hpp"
#include "render/overlay3d.hpp"
#include "render/overlay_palette.hpp"

// The void check reads the ground map, not the collision: space cut into chunks of 256^3 one-unit
// cells, each chunk a sparse octree of 8 levels, a cell set where there's walkable space just over
// the ground. Each frame the game casts down from Link into it (probe A) and keeps the nearest cell
// round Link (probe C). Link voids when
//   - nothing is under him and that nearest cell is 8 or more away level (ground flags bit 25), or
//   - the cell under him is deadly: record field 20 set and field 21 over 3 (bit 19), or
//   - he is more than 5 outside the ground map's box (probe flag 0x40000, which also sets bit 19).
// Probe C moves (main+0x38AEF0): from Link's query point Q it shoots 64 Fibonacci-sphere rays through
// the octree; a ray hits where it leaves a mapped leaf cell across a face whose Intersect (field 0)
// or IntersectWater (field 19) bit is set. A hit strictly nearer than |Q - C| moves C there.

namespace gz::features {

namespace {

// Ground map manager: [[[[main + phive_mgr_ptr]] + 0xC0] + 0x170].
constexpr u32 kMgrOwner = 0xC0;
constexpr u32 kMgrInOwner = 0x170;
constexpr u32 kMgrListHead = 0x10;  // linked list of the loaded areas
constexpr u32 kMgrListFirst = 0x18;
constexpr u32 kMgrNodeOffset = 0x24;  // i32: where the list node sits in an area
constexpr u32 kNodeNext = 0x08;
constexpr u32 kAreaHolder = 0x90;
constexpr u32 kHolderCount = 0x28;   // i32
constexpr u32 kHolderChunks = 0x30;  // pointers to the chunks
constexpr int kMaxAreas = 4096;
constexpr int kMaxChunks = 4096;
// A chunk: origin (3 x i32) at +0, then per level a record block and the node words.
constexpr u32 kChunkRecords = 0x28;
constexpr u32 kRecordsSize = 0x28;
constexpr u32 kRecordsData = 0x10;
constexpr u32 kRecordsBits = 0x18;
constexpr u32 kRecordsFormat = 0x1C;
constexpr u32 kChunkNodes = 0x168;
constexpr int kLevels = 8;
constexpr int kChunkCells = 256;
constexpr int kChunkMargin = 3;  // a chunk only answers for its cells 3..253
constexpr u32 kNodeChildMask = 0xFFu;
constexpr u32 kNodeFirstShift = 8;
// Record formats (main + voxel_formats): which fields a record has and their first bits.
constexpr u32 kFormatSize = 0x74;
constexpr u32 kFormatCount = 7;  // a format past these reads as format 0, as the game does
constexpr u32 kFormatPresent = 0x04;
constexpr u32 kFormatBit = 0x1C;
constexpr int kFieldIntersect = 0;  // 6 bits: -X +X -Y +Y -Z +Z faces touching solid ground
constexpr u32 kFieldIntersectBits = 6;
constexpr int kFieldIntersectWater = 19;
constexpr int kFieldDeadly = 20;
constexpr u32 kFieldDeadlyBits = 1;
constexpr int kFieldDepth = 21;  // in steps of 2/3
constexpr u32 kFieldDepthBits = 4;
constexpr u32 kDeadlyOver = 4;  // field 21 over 3.0

// Per-cell flags: bits 0..5 the (Intersect | IntersectWater) face mask.
constexpr u8 kCellMapped = 0x40u;
constexpr u8 kCellDeadly = 0x80u;

// Link's: [[actor + 0x270] + ...].
constexpr u32 kActorPos = 0x31C;  // feet
constexpr u32 kPlayerGroundFlags = 0x13D0;
constexpr u32 kFlagDeadlyCell = 0x80000u;
constexpr u32 kFlagFarFromGround = 0x2000000u;
constexpr u32 kProbeOwner = 0xA0;  // -> +0x150: config, max ray length at +0x44
constexpr u32 kProbeOwnerCfg = 0x150;
constexpr u32 kProbeCfgRayLen = 0x44;
constexpr u32 kProbeCfgReady = 0x65;
constexpr u32 kProbeFlags = 0xA8;
constexpr u32 kProbeOutside = 0x40000u;
constexpr u32 kProbePos = 0xE0;      // live query origin
constexpr u32 kProbeAabbMax = 0xEC;  // ground map box
constexpr u32 kProbeAabbMin = 0xF8;
constexpr f32 kProbeBoxMargin = 5.0f;
constexpr u32 kProbeAPoint = 0x360;
constexpr u32 kProbeAHit = 0x37C;
constexpr u32 kProbeCLevel = 0x115C;  // f32: level distance to probe C's point
constexpr u32 kProbeHeight = 0x1164;  // f32: x0.6 is probe A's cast start height
constexpr f32 kProbeDefaultRay = 5000.0f;
constexpr f32 kProbeDefaultDy = 0.585f;
constexpr int kProbeRays = 64;
constexpr f32 kGoldenAngle = 3.8832221f;
constexpr f32 kVoidDistance = 8.0f;

// The cells kept: a box round Link reaching far under him (probe A's cast is 5000 long).
constexpr int kBoxX = 48;
constexpr int kBoxY = 64;
constexpr int kBoxZ = 48;
constexpr int kBoxBelow = 48;
constexpr std::array<int, 3> kBoxSize = {kBoxX, kBoxY, kBoxZ};
constexpr std::array<int, 3> kBoxMiddle = {kBoxX / 2, kBoxBelow, kBoxZ / 2};
constexpr int kRebuildMoved = 4;
constexpr u32 kRebuildFrames = 120;
constexpr u32 kRetryFrames = 30;
constexpr int kMaxEdges = 6000;
constexpr int kMaxWalls = 2000;
constexpr f32 kLift = 0.12f;
constexpr int kPostSlots = 8192;
constexpr int kPostSlotBits = 13;
constexpr int kMaxPosts = kPostSlots / 2;
constexpr u32 kHashMultiplier = 2654435761u;
constexpr int kEdgeSteps = 32;
constexpr f32 kHeightCounts = 0.25f;
constexpr f32 kWallRange = 24.0f;
constexpr int kWallRings = 4;
constexpr int kRingSegments = 32;
constexpr int kRingPostEvery = 4;
constexpr f32 kRingReach = 2.0f;
constexpr f32 kDeadlyPad = 0.6f;  // probe A's outer 3x3 rays at +/-0.6
constexpr f32 kBoundsShowRange = 28.0f;
constexpr f32 kBoundsPatchHalf = 12.0f;
constexpr f32 kBoundsWallHalf = 4.0f;

constexpr int kShiftRadius = 11;
constexpr int kShiftGrid = 2 * kShiftRadius + 1;
constexpr f32 kShiftRadiusSq = 11.5f * 11.5f;
constexpr f32 kShiftGroundLift = 0.06f;
constexpr f32 kShiftWalkNy = 0.35f;
constexpr f32 kShiftFlatNy = 0.96f;
constexpr f32 kShiftMergeDy = 0.08f;
constexpr f32 kShiftMaxSlope = 2.5f;
constexpr int kShiftRings = 4;

constexpr render::BudgetedOverlay::Style kDrawStyle{.max_lines = 900, .max_faces = 960, .line_width = 2.4f};

enum : u8 { kShiftNone = 0, kShiftFail = 1, kShiftOk = 2 };

struct Edge {
  Vec3 a{};
  Vec3 b{};
  u32 rgb = 0;
};

// A parallelogram: corner, corner + u, corner + u + v, corner + v.
struct Face {
  Vec3 corner{};
  Vec3 u{};
  Vec3 v{};
  u32 rgb = 0;
};

struct ShiftCell {
  f32 y = 0.0f, nx = 0.0f, ny = 0.0f, nz = 0.0f;
  bool sampled = false;
  bool has_ground = false;
  u8 state = kShiftNone;
  bool eval_ok = false;
};

struct Field {
  bool present = false;
  uptr data = 0;
  u32 bits = 0;
  i32 first = 0;
};

struct Chunk {
  std::array<uptr, kLevels> nodes{};
  Field intersect{}, intersect_water{}, deadly{}, depth{};
  int deadly_level = -1, depth_level = -1;
  std::array<int, 3> origin{};
};

struct LinkState {
  Vec3 pos{};
  Vec3 probe_pos{};
  f32 probe_h = 0.0f;
  f32 ray_len = kProbeDefaultRay;
  u32 flags = 0;
  bool on_map = false;
  Vec3 landed{};
  bool outside = false;
  bool has_bounds = false;
  Vec3 aabb_min{}, aabb_max{};
  bool has_point = false;
  Vec3 point{};
  f32 level = 0.0f;
};

struct State {
  platform::IMemory* mem = nullptr;
  uptr formats_base = 0;
  std::array<std::array<u8, kFormatSize>, kFormatCount> formats{};
  std::array<bool, kFormatCount> format_ok{};

  std::array<u8, kBoxX * kBoxY * kBoxZ> cells{};
  std::array<bool, kBoxY> layer_mapped{}, layer_deadly{};
  std::array<std::array<i16, kBoxX>, kBoxZ> below_y{};
  std::array<std::array<u8, kBoxX>, kBoxZ> below_flags{};
  std::array<int, 3> box_min{};
  bool box_valid = false;

  std::array<Edge, kMaxEdges> edges{};
  std::array<u8, kMaxEdges> edge_step{};
  int n_edges = 0;
  FixedVec<Face, kMaxWalls> walls{};
  std::array<u32, kPostSlots> posts{};
  int n_posts = 0;
  bool full_logged = false;

  u32 frames = 0, built_frame = 0;
  bool built_ground = false, built_deadly = false;
  u32 void_flags_were = 0;
  u32 phase_flags_were = 0;  // the far-from-ground flag last frame, for voided_phase
  i32 voided_phase1 = 0;  // that phase + 1; 0 before any (so g stays zero-initialised, in .bss)

  std::array<Vec3, kProbeRays> probe_rays{};
  bool probe_rays_ready = false;

  std::array<std::array<ShiftCell, kShiftGrid>, kShiftGrid> shift_grid{};
  std::array<std::array<ShiftCell, kShiftGrid>, kShiftGrid> shift_tmp{};
  bool shift_grid_valid = false;
  int shift_ox = 0, shift_oz = 0;
  f32 shift_ref_y = 0.0f;
  u32 shift_height_frame = 0;
  bool shift_anchor_had = false;
  Vec3 shift_anchor{};
  f32 shift_eval_dy = 0.0f;
  FixedVec<Face, kShiftGrid * kShiftGrid> shift_quads{};
  bool shift_quads_dirty = false;
};

constinit State g{};

int to_cell(f32 v) noexcept {
  const int i = static_cast<int>(v);
  return v < static_cast<f32>(i) ? i - 1 : i;
}

u8& cell_at(int x, int y, int z) noexcept { return g.cells[(y * kBoxZ + z) * kBoxX + x]; }

// --- reading the ground map --------------------------------------------------------------------

uptr map_manager(const game::GameEnv& env) noexcept {
  if (!env.valid())
    return 0;
  g.mem = env.mem;
  g.formats_base = env.main_base + env.build->voxel_formats;
  const uptr owner = game::read_ptr(g.mem, game::read_ptr(g.mem, env.main_base + env.build->phive_mgr_ptr));
  const uptr inner = owner ? game::read_ptr(g.mem, owner + kMgrOwner) : 0;
  return inner ? game::read_ptr(g.mem, inner + kMgrInOwner) : 0;
}

void load_formats() noexcept {
  for (u32 i = 0; i < kFormatCount; ++i) {
    auto bytes = std::span<u8>(g.formats[i]);
    g.format_ok[i] = g.mem->read_bytes(g.formats_base + i * kFormatSize, bytes).has_value();
  }
}

Field level_field(uptr chunk, int level, int field, u32 width) noexcept {
  Field f{};
  const uptr records = chunk + kChunkRecords + static_cast<uptr>(level) * kRecordsSize;
  const auto bits = game::read_opt<u32>(g.mem, records + kRecordsBits);
  const auto format = game::read_opt<u32>(g.mem, records + kRecordsFormat);
  if (!bits || !format)
    return f;
  f.bits = *bits;
  const u32 fi = *format < kFormatCount ? *format : 0u;
  if (!g.format_ok[fi] || g.formats[fi][kFormatPresent + field] != 1)
    return f;
  f.first = load_le<decltype(f.first)>(&g.formats[fi][kFormatBit + static_cast<u32>(field) * 4u]);
  f.data = game::read_ptr(g.mem, records + kRecordsData);
  f.present = f.data && f.first >= 0 && static_cast<u32>(f.first) + width <= f.bits;
  return f;
}

bool open_chunk(uptr addr, Chunk& c) noexcept {
  std::array<i32, 3> origin{};
  if (!g.mem->read_bytes(addr, bytes_of(origin)) ||
      !g.mem->read_bytes(addr + kChunkNodes,
                         bytes_of(c.nodes)))
    return false;
  std::ranges::copy(origin, c.origin.begin());
  // Probes A and C read Intersect and IntersectWater at leaf level 7 (main+0x3209720).
  c.intersect = level_field(addr, kLevels - 1, kFieldIntersect, kFieldIntersectBits);
  c.intersect_water = level_field(addr, kLevels - 1, kFieldIntersectWater, kFieldIntersectBits);
  c.deadly_level = c.depth_level = -1;
  for (int level = kLevels - 1; level >= 0; --level) {
    if (c.deadly_level < 0 &&
        (c.deadly = level_field(addr, level, kFieldDeadly, kFieldDeadlyBits)).present)
      c.deadly_level = level;
    if (c.depth_level < 0 &&
        (c.depth = level_field(addr, level, kFieldDepth, kFieldDepthBits)).present)
      c.depth_level = level;
  }
  return true;
}

// `width` bits of record `index`, lowest first (a field is short: it's in two bytes, at any byte
// address).
u32 field_bits(const Field& f, u32 index, u32 width) noexcept {
  const u64 bit = static_cast<u64>(index) * f.bits + static_cast<u32>(f.first);
  const auto two = game::read_opt<u16>(g.mem, f.data + static_cast<uptr>(bit >> 3));
  if (!two)
    return 0;
  return (static_cast<u32>(*two) >> (bit & 7u)) & ((1u << width) - 1u);
}

bool cell_has(int x, int y, int z, u8 flag) noexcept {
  if (x < 0 || y < 0 || z < 0 || x >= kBoxX || y >= kBoxY || z >= kBoxZ)
    return false;
  return (cell_at(x, y, z) & flag) != 0;
}

// Whether the cube of `size` cells at `corner` (chunk cells) touches the box or the column under it.
bool reaches_box(const Chunk& c, const std::array<int, 3>& corner, int size) noexcept {
  for (int axis = 0; axis < 3; ++axis) {
    const int low = c.origin[axis] + corner[axis] - g.box_min[axis];
    if (axis == 1) {
      if (low >= kBoxSize[1] || low + size <= -5000)
        return false;
    } else if (low + size <= 0 || low >= kBoxSize[axis]) {
      return false;
    }
  }
  return true;
}

void keep_cell(const Chunk& c, const std::array<int, 3>& corner,
               const std::array<u32, kLevels>& path) noexcept {
  for (int axis = 0; axis < 3; ++axis) {
    if (corner[axis] < kChunkMargin || corner[axis] > kChunkCells - kChunkMargin)
      return;
  }
  const int x = c.origin[0] + corner[0] - g.box_min[0];
  const int y = c.origin[1] + corner[1] - g.box_min[1];
  const int z = c.origin[2] + corner[2] - g.box_min[2];
  if (x < 0 || x >= kBoxX || z < 0 || z >= kBoxZ || y >= kBoxY)
    return;
  u8 mask = kCellMapped;
  if (c.intersect.present)
    mask |= static_cast<u8>(field_bits(c.intersect, path[kLevels - 1], kFieldIntersectBits));
  if (c.intersect_water.present)
    mask |= static_cast<u8>(field_bits(c.intersect_water, path[kLevels - 1], kFieldIntersectBits));
  if (c.deadly_level >= 0 && c.depth_level >= 0 &&
      field_bits(c.deadly, path[c.deadly_level], kFieldDeadlyBits) &&
      field_bits(c.depth, path[c.depth_level], kFieldDepthBits) > kDeadlyOver) {
    mask |= kCellDeadly;
    if (y >= 0)
      g.layer_deadly[y] = true;
  }
  if (y < 0) {
    const int wy = c.origin[1] + corner[1];
    if (wy > -32768 && wy < 32767) {
      if (wy > g.below_y[z][x]) {
        g.below_y[z][x] = static_cast<i16>(wy);
        g.below_flags[z][x] = mask;
      } else if (wy == g.below_y[z][x]) {
        g.below_flags[z][x] |= mask;
      }
    }
    return;
  }
  cell_at(x, y, z) |= mask;
  g.layer_mapped[y] = true;
}

// Node `index` of `level` at `at` (chunk cells): its children that reach the box, down to the
// cells. path: the record index at each level above.
void walk(const Chunk& c, int level, u32 index, const std::array<int, 3>& at,
          std::array<u32, kLevels>& path) noexcept {
  if (!c.nodes[level])
    return;
  const auto word = game::read_opt<u32>(g.mem, c.nodes[level] + static_cast<uptr>(index) * sizeof(u32));
  if (!word)
    return;
  const u32 mask = *word & kNodeChildMask, first = *word >> kNodeFirstShift;
  const int size = kChunkCells >> (level + 1);
  for (int child = 0; child < 8; ++child) {
    if (!((mask >> child) & 1u))
      continue;
    const std::array<int, 3> corner = {at[0] + (child & 1) * size, at[1] + ((child >> 1) & 1) * size,
                                       at[2] + ((child >> 2) & 1) * size};
    if (!reaches_box(c, corner, size))
      continue;
    path[level] = first + static_cast<u32>(__builtin_popcount(mask & ((1u << child) - 1u)));
    if (level < kLevels - 1)
      walk(c, level + 1, path[level], corner, path);
    else
      keep_cell(c, corner, path);
  }
}

void read_chunk(uptr addr) noexcept {
  Chunk c{};
  constexpr std::array<int, 3> kRoot = {0, 0, 0};
  if (!open_chunk(addr, c) || !reaches_box(c, kRoot, kChunkCells))
    return;
  std::array<u32, kLevels> path{};
  walk(c, 0, 0, kRoot, path);
}

void read_cells(uptr mgr, const std::array<int, 3>& middle) noexcept {
  for (int axis = 0; axis < 3; ++axis)
    g.box_min[axis] = middle[axis] - kBoxMiddle[axis];
  g.cells.fill(0);
  g.layer_mapped.fill(false);
  g.layer_deadly.fill(false);
  for (auto& row : g.below_y)
    row.fill(-32768);
  for (auto& row : g.below_flags)
    row.fill(0);
  g.box_valid = false;
  const auto node_offset = game::read_opt<i32>(g.mem, mgr + kMgrNodeOffset);
  if (!node_offset)
    return;
  load_formats();
  int seen = 0;
  uptr node = game::read_ptr(g.mem, mgr + kMgrListFirst);
  for (int area = 0; node && node != mgr + kMgrListHead && area < kMaxAreas; ++area) {
    const uptr holder = game::read_ptr(g.mem, node - static_cast<uptr>(static_cast<isize>(*node_offset)) + kAreaHolder);
    const uptr list = holder ? game::read_ptr(g.mem, holder + kHolderChunks) : 0;
    const auto count = list ? game::read_opt<i32>(g.mem, holder + kHolderCount) : std::nullopt;
    for (int k = 0; count && k < *count && seen < kMaxChunks; ++k, ++seen) {
      if (const uptr chunk = game::read_ptr(g.mem, list + static_cast<uptr>(k) * sizeof(uptr))) {
        read_chunk(chunk);
        g.box_valid = true;
      }
    }
    node = game::read_ptr(g.mem, node + kNodeNext);
  }
  // A deep deadly cell (below the box, with no safe ground over it) goes into layer 1 (unmapped)
  // so its column still rises to Link's height.
  if (!g.box_valid)
    return;
  for (int z = 1; z < kBoxZ - 1; ++z) {
    for (int x = 1; x < kBoxX - 1; ++x) {
      if ((g.below_flags[z][x] & kCellDeadly) && !cell_has(x, 0, z, kCellMapped) &&
          !cell_has(x, 1, z, kCellMapped)) {
        cell_at(x, 1, z) |= kCellDeadly;
        g.layer_deadly[1] = true;
      }
    }
  }
}

// --- outlines ----------------------------------------------------------------------------------

using KindFn = bool (*)(int x, int y, int z) noexcept;

struct Outline {
  KindFn kind;
  const std::array<bool, kBoxY>* layers;
  u32 rgb;
  bool columns;  // each cell stands for the space over it up to column_top: walls too
};

// One side of a row of cells: along x (along 0, z = row) or z (along 1, x = row) in layer y.
struct RowSide {
  int y, along, row, side;
};

bool is_ground(int x, int y, int z) noexcept {
  return cell_has(x, y, z, kCellMapped) && !cell_has(x, y - 1, z, kCellMapped);
}

bool is_deadly(int x, int y, int z) noexcept { return cell_has(x, y, z, kCellDeadly); }

bool goes_on(KindFn kind, int x, int y, int z) noexcept {
  return kind(x, y - 1, z) || kind(x, y, z) || kind(x, y + 1, z);
}

// Whether probe A's centre cast at (x, z) from under `top` finds no safe mapped ground (it then
// falls through to its +/-0.6 rays, which reach into a deadly cell beside it).
bool col_unmapped(int x, int z, int top) noexcept {
  if (x < 0 || x >= kBoxX || z < 0 || z >= kBoxZ)
    return false;
  for (int iy = std::min(top, kBoxY) - 1; iy >= 0; --iy) {
    const u8 c = cell_at(x, iy, z);
    if (c & kCellMapped)
      return (c & kCellDeadly) != 0;
  }
  if (g.below_flags[z][x] & kCellMapped)
    return (g.below_flags[z][x] & kCellDeadly) != 0;
  return true;
}

Vec3 box_point(f32 x, int y, f32 z) noexcept {
  return {static_cast<f32>(g.box_min[0]) + x, static_cast<f32>(g.box_min[1] + y) + kLift,
          static_cast<f32>(g.box_min[2]) + z};
}

void add_edge(f32 x0, int y0, f32 z0, f32 x1, int y1, f32 z1, u32 rgb) noexcept {
  if (g.n_edges >= kMaxEdges)
    return;
  g.edges[g.n_edges++] = Edge{box_point(x0, y0, z0), box_point(x1, y1, z1), rgb};
}

void add_wall(f32 x0, f32 z0, f32 x1, f32 z1, int y0, int y1, u32 rgb) noexcept {
  if (g.walls.full())
    return;
  (void)g.walls.push_back(Face{box_point(x0, y0, z0), {x1 - x0, 0.0f, z1 - z0},
                               {0.0f, static_cast<f32>(y1 - y0), 0.0f}, rgb});
}

// An upright, once (quantized to 0.1 cell so padded corners dedupe).
void add_post(f32 x, f32 z, int y0, int y1, u32 rgb) noexcept {
  const u32 qx = static_cast<u32>(static_cast<int>(x * 10.0f + 100.5f)) & 0x3FFu;
  const u32 qz = static_cast<u32>(static_cast<int>(z * 10.0f + 100.5f)) & 0x3FFu;
  u32 key = (qx << 22) | (qz << 12) | (static_cast<u32>(y0 & 0x3F) << 6) | static_cast<u32>(y1 & 0x3F);
  if (!key)
    key = 1;
  u32 slot = (key * kHashMultiplier) >> (32 - kPostSlotBits);
  while (g.posts[slot] && g.posts[slot] != key)
    slot = (slot + 1) & (kPostSlots - 1);
  if (g.posts[slot] || g.n_posts >= kMaxPosts)
    return;
  g.posts[slot] = key;
  ++g.n_posts;
  add_edge(x, y0, z, x, y1, z, rgb);
}

int column_top(int x, int y, int z) noexcept {
  int top = y + 1;
  while (top < kBoxY && !cell_has(x, top, z, kCellMapped))
    ++top;
  return top;
}

// Cells `from`..`to` of a row are open on its side: the line there and, for columns, the wall up to
// `top`. With `pad` (a deadly column facing unmapped space) the wall moves out by 0.6, mitred at
// outer corners and trimmed at inner ones.
void add_run(const Outline& o, const RowSide& r, int from, int to, int top, bool pad) noexcept {
  f32 edge = static_cast<f32>(r.row + r.side);
  f32 s0 = static_cast<f32>(from), s1 = static_cast<f32>(to);
  if (pad) {
    const int beside = r.row + (r.side ? 1 : -1);
    edge += r.side ? kDeadlyPad : -kDeadlyPad;
    const int px = r.along ? r.row : from - 1, pz = r.along ? from - 1 : r.row;
    const int bpx = r.along ? beside : from - 1, bpz = r.along ? from - 1 : beside;
    if (!goes_on(o.kind, px, r.y, pz)) {
      if (col_unmapped(px, pz, top))
        s0 -= kDeadlyPad;
    } else if (goes_on(o.kind, bpx, r.y, bpz)) {
      s0 += kDeadlyPad;
    }
    const int nx = r.along ? r.row : to, nz = r.along ? to : r.row;
    const int bnx = r.along ? beside : to, bnz = r.along ? to : beside;
    if (!goes_on(o.kind, nx, r.y, nz)) {
      if (col_unmapped(nx, nz, top))
        s1 += kDeadlyPad;
    } else if (goes_on(o.kind, bnx, r.y, bnz)) {
      s1 -= kDeadlyPad;
    }
    if (s1 <= s0 + 0.05f)
      return;
  }
  const f32 x0 = r.along ? edge : s0, z0 = r.along ? s0 : edge;
  const f32 x1 = r.along ? edge : s1, z1 = r.along ? s1 : edge;
  add_edge(x0, r.y, z0, x1, r.y, z1, o.rgb);
  if (!o.columns)
    return;
  add_edge(x0, top, z0, x1, top, z1, o.rgb);
  add_post(x0, z0, r.y, top, o.rgb);
  add_post(x1, z1, r.y, top, o.rgb);
  add_wall(x0, z0, x1, z1, r.y, top, o.rgb);
}

// One side of a row: where a cell of the kind has none beside it, joined into runs (for columns,
// cut where the top or the pad changes). The box's own border isn't an edge.
void outline_row_side(const Outline& o, const RowSide& r) noexcept {
  const int length = kBoxSize[r.along ? 2 : 0], beside = r.row + (r.side ? 1 : -1);
  int run = -1, run_top = 0;
  bool run_pad = false;
  for (int i = 1; i < length; ++i) {
    const int x = r.along ? r.row : i, z = r.along ? i : r.row;
    const int bx = r.along ? beside : i, bz = r.along ? i : beside;
    const bool open = i < length - 1 && o.kind(x, r.y, z) && !goes_on(o.kind, bx, r.y, bz);
    const int top = open && o.columns ? column_top(x, r.y, z) : r.y;
    const bool pad = open && o.columns && col_unmapped(bx, bz, top);
    if (run >= 0 && (!open || top != run_top || pad != run_pad)) {
      add_run(o, r, run, i, run_top, run_pad);
      run = -1;
    }
    if (open && run < 0) {
      run = i;
      run_top = top;
      run_pad = pad;
    }
  }
}

// Link's layer first, then the ones over and under it by turns.
void outline(const Outline& o) noexcept {
  for (int step = 0; step < 2 * kBoxY; ++step) {
    const int y = kBoxMiddle[1] + ((step & 1) ? -(step + 1) / 2 : step / 2);
    if (y < 1 || y >= kBoxY - 1 || !(*o.layers)[y])
      continue;
    for (int along = 0; along < 2; ++along) {
      const int rows = kBoxSize[along ? 0 : 2];
      for (int row = 1; row < rows - 1; ++row) {
        for (int side = 0; side < 2; ++side)
          outline_row_side(o, RowSide{y, along, row, side});
      }
    }
  }
}

void invalidate_shift_eval() noexcept {
  for (auto& row : g.shift_grid) {
    for (auto& c : row)
      c.eval_ok = false;
  }
  g.shift_quads_dirty = true;
}

void rebuild(uptr mgr, const std::array<int, 3>& middle, bool ground, bool deadly) noexcept {
  read_cells(mgr, middle);
  g.n_edges = 0;
  g.n_posts = 0;
  g.walls.clear();
  g.posts.fill(0);
  // Deadly columns first: if room runs out, the ground's edges go.
  if (g.box_valid && deadly)
    outline(Outline{is_deadly, &g.layer_deadly, render::palette::kVoidDeadly, true});
  if (g.box_valid && ground)
    outline(Outline{is_ground, &g.layer_mapped, render::palette::kVoidGround, false});
  const bool full = g.n_edges >= kMaxEdges || g.walls.full();
  if (full && !g.full_logged)
    platform::log_printf("void out: more than fits round here (%d lines, %d faces); the farthest left out",
                         g.n_edges, static_cast<int>(g.walls.size()));
  g.full_logged = full;
  g.built_frame = g.frames;
  g.built_ground = ground;
  g.built_deadly = deadly;
  invalidate_shift_eval();
}

// --- Link ----------------------------------------------------------------------------------------

std::optional<LinkState> link_state() noexcept {
  const uptr actor = game::link_actor();
  const uptr parts = actor ? game::read_ptr(g.mem, actor + game::off::kActorComponents) : 0;
  const uptr player = parts ? game::read_ptr(g.mem, parts + game::off::kCompPlayer) : 0;
  const uptr probe = parts ? game::read_ptr(g.mem, parts + game::off::kCompProbe) : 0;
  // The probe's fields read are all within flags .. height: none unless all can be read.
  if (!player || !probe ||
      !g.mem->is_mapped(probe + kProbeFlags, kProbeHeight + sizeof(f32) - kProbeFlags,
                        platform::MemPerm::Read))
    return std::nullopt;
  const auto pos = game::read_opt<Vec3>(g.mem, actor + kActorPos);
  const auto flags = game::read_opt<u32>(g.mem, player + kPlayerGroundFlags);
  const auto pflags = game::read_opt<u32>(g.mem, probe + kProbeFlags);
  const auto h = game::read_opt<f32>(g.mem, probe + kProbeHeight);
  if (!pos || !flags || !pflags || !h)
    return std::nullopt;
  LinkState s{};
  s.pos = *pos;
  s.flags = *flags;
  s.probe_h = *h;
  s.probe_pos = game::read_or<Vec3>(g.mem, probe + kProbePos, s.pos);
  s.aabb_max = game::read_or<Vec3>(g.mem, probe + kProbeAabbMax);
  s.aabb_min = game::read_or<Vec3>(g.mem, probe + kProbeAabbMin);
  const Vec3& mn = s.aabb_min;
  const Vec3& mx = s.aabb_max;
  // The box's top isn't looked at: the game doesn't use it.
  s.has_bounds = mn.x < mx.x && mn.z < mx.z && mn.x > -1e6f && mx.x < 1e6f && mn.y > -1e6f &&
                 mn.y < 1e6f && mn.z > -1e6f && mx.z < 1e6f;
  const uptr owner = game::read_ptr(g.mem, probe + kProbeOwner);
  const uptr cfg = owner ? game::read_ptr(g.mem, owner + kProbeOwnerCfg) : 0;
  if (cfg && (game::read_or<u8>(g.mem, cfg + kProbeCfgReady) & 1u)) {
    const f32 rl = game::read_or<f32>(g.mem, cfg + kProbeCfgRayLen, -1.0f);
    if (rl > 0.0f && rl <= kProbeDefaultRay)
      s.ray_len = rl;
  }
  s.outside = (*pflags & kProbeOutside) != 0;
  s.on_map = (game::read_or<u8>(g.mem, probe + kProbeAHit) & 1u) != 0;
  s.landed = game::read_or<Vec3>(g.mem, probe + kProbeAPoint);
  s.has_point = (game::read_or<u8>(g.mem, probe + game::off::kProbeCHit) & 1u) != 0;
  s.point = game::read_or<Vec3>(g.mem, probe + game::off::kProbeCPoint);
  s.level = game::read_or<f32>(g.mem, probe + kProbeCLevel);
  return s;
}

// --- probe C's rays and where the fence moves ----------------------------------------------------

void init_probe_rays() noexcept {
  if (g.probe_rays_ready)
    return;
  for (int i = 0; i < kProbeRays; ++i) {
    const f32 y = 1.0f - static_cast<f32>(2 * i + 1) / static_cast<f32>(kProbeRays);
    const f32 r2 = 1.0f - y * y;
    const f32 r = r2 > 0.0f ? fast_sqrtf(r2) : 0.0f;
    const f32 theta = static_cast<f32>(i) * kGoldenAngle;
    const Vec3 d{r * cosf(theta), y, r * sinf(theta)};
    const f32 len = d.length();
    if (len > 1e-6f)
      g.probe_rays[i] = d * (1.0f / len);
  }
  g.probe_rays_ready = true;
}

// 3D DDA through the box's cells (main+0x543240, filter main+0x3209720): a hit where the ray leaves
// a mapped cell across a face whose bit is set, within max_dist.
bool voxel_raycast(Vec3 origin, Vec3 dir, f32 max_dist, f32* hit_t, std::array<int, 3>* hit_cell) noexcept {
  if (!g.box_valid || max_dist <= 0.0f)
    return false;
  const std::array<f32, 3> o = {origin.x - static_cast<f32>(g.box_min[0]) + 1e-4f,
                                origin.y - static_cast<f32>(g.box_min[1]) + 1e-4f,
                                origin.z - static_cast<f32>(g.box_min[2]) + 1e-4f};
  const std::array<f32, 3> d = {dir.x, dir.y, dir.z};
  f32 t_min = 0.0f, t_max = max_dist;
  for (int a = 0; a < 3; ++a) {
    if (std::abs(d[a]) < 1e-7f) {
      if (o[a] < 0.0f || o[a] >= static_cast<f32>(kBoxSize[a]))
        return false;
    } else {
      const f32 inv = 1.0f / d[a];
      f32 t0 = -o[a] * inv, t1 = (static_cast<f32>(kBoxSize[a]) - o[a]) * inv;
      if (t0 > t1)
        std::swap(t0, t1);
      t_min = std::max(t_min, t0);
      t_max = std::min(t_max, t1);
      if (t_min > t_max)
        return false;
    }
  }
  std::array<int, 3> i{};
  std::array<int, 3> step{};
  std::array<int, 3> face{};
  std::array<f32, 3> t{};
  std::array<f32, 3> dt{};
  for (int a = 0; a < 3; ++a) {
    i[a] = std::clamp(to_cell(o[a] + d[a] * t_min), 0, kBoxSize[a] - 1);
    step[a] = d[a] > 0.0f ? 1 : -1;
    face[a] = 2 * a + (d[a] > 0.0f ? 1 : 0);
    if (std::abs(d[a]) < 1e-7f) {
      t[a] = dt[a] = 1e30f;
    } else {
      dt[a] = std::abs(1.0f / d[a]);
      t[a] = std::max(((d[a] > 0.0f ? static_cast<f32>(i[a] + 1) : static_cast<f32>(i[a])) - o[a]) / d[a], t_min);
    }
  }
  for (int n = 0; n < kBoxX + kBoxY + kBoxZ; ++n) {
    const int axis = (t[0] <= t[1] && t[0] <= t[2]) ? 0 : (t[1] <= t[2] ? 1 : 2);
    const f32 t_next = t[axis];
    if (t_next > max_dist)
      return false;
    const u8 c = cell_at(i[0], i[1], i[2]);
    if ((c & kCellMapped) && (c & (1u << face[axis]))) {
      if (hit_t)
        *hit_t = t_next;
      if (hit_cell)
        *hit_cell = {g.box_min[0] + i[0], g.box_min[1] + i[1], g.box_min[2] + i[2]};
      return true;
    }
    i[axis] += step[axis];
    if (i[axis] < 0 || i[axis] >= kBoxSize[axis])
      return false;
    t[axis] += dt[axis];
  }
  return false;
}

// Probe A's downward cast in one column (filter main+0x32099A0): hits a -Y face, stops at a +Y face
// after the first cell.
bool probe_a_column(f32 wx, f32 wy_start, f32 wz, std::array<int, 3>& out) noexcept {
  const int ix = to_cell(wx + 1e-4f) - g.box_min[0];
  int iy = std::min(to_cell(wy_start + 1e-4f) - g.box_min[1], kBoxY - 1);
  const int iz = to_cell(wz + 1e-4f) - g.box_min[2];
  if (ix < 0 || ix >= kBoxX || iz < 0 || iz >= kBoxZ)
    return false;
  bool first = true;
  for (; iy >= 0; --iy) {
    const u8 c = cell_at(ix, iy, iz);
    if (c & kCellMapped) {
      if (c & (1u << 2)) {
        out = {g.box_min[0] + ix, g.box_min[1] + iy, g.box_min[2] + iz};
        return true;
      }
      if (!first && (c & (1u << 3)))
        return false;
    }
    first = false;
  }
  return false;
}

// Probe A's 9 casts: centre, then 8 at +/-0.6 (main+0x38AF50..0x38AFFC).
bool probe_a_sim(Vec3 q, f32 probe_h, std::array<int, 3>& out) noexcept {
  static constexpr std::array<std::array<f32, 2>, 9> kOff = {{
      {0.0f, 0.0f}, {-0.6f, 0.0f}, {0.6f, 0.0f}, {0.0f, -0.6f}, {0.0f, 0.6f},
      {-0.6f, -0.6f}, {-0.6f, 0.6f}, {0.6f, -0.6f}, {0.6f, 0.6f},
  }};
  const f32 y_start = q.y + 0.6f * probe_h;
  for (const auto& off : kOff) {
    if (probe_a_column(q.x + off[0], y_start, q.z + off[1], out))
      return true;
  }
  return false;
}

// Whether standing on (wx, wy, wz) moves probe C: a ray hit strictly nearer than its point (and
// within ray_len); off the map, the nearest hit must also be under 8 away level.
bool will_ring_shift(const LinkState& s, f32 dy_probe, f32 wx, f32 wy, f32 wz) noexcept {
  Vec3 q{wx, wy + dy_probe, wz};
  // When probe A hits, a cast from A's cell centre toward Q snaps Q to any cell face between
  // (main+0x38B374..0x38B554).
  std::array<int, 3> acell{};
  const bool on_map = probe_a_sim(q, s.probe_h, acell);
  if (on_map) {
    const Vec3 ac{static_cast<f32>(acell[0]) + 0.5f, static_cast<f32>(acell[1]) + 0.5f,
                  static_cast<f32>(acell[2]) + 0.5f};
    const Vec3 v = q - ac;
    const f32 len = v.length();
    if (len > 1e-4f) {
      f32 ht = 0.0f;
      std::array<int, 3> hc{};
      if (voxel_raycast(ac, v * (1.0f / len), len, &ht, &hc) && ht <= len)
        q = {static_cast<f32>(hc[0]) + 0.5f, static_cast<f32>(hc[1]) + 0.5f,
             static_cast<f32>(hc[2]) + 0.5f};
    }
  }
  f32 limit = s.ray_len;
  if (s.has_point) {
    const f32 cur = dist(q, s.point) - 1e-3f;
    if (cur <= 0.0f)
      return false;
    limit = std::min(limit, cur);
  }
  // Rays 63 down first: the steepest, which hit the floor underfoot at once on mapped ground.
  bool found = false;
  f32 best_d2_sq = 0.0f;
  for (int i = kProbeRays - 1; i >= 0; --i) {
    f32 ht = 0.0f;
    if (!voxel_raycast(q, g.probe_rays[i], limit, &ht, nullptr))
      continue;
    if (on_map)
      return true;
    found = true;
    limit = ht;
    const f32 rx = g.probe_rays[i].x, rz = g.probe_rays[i].z;
    best_d2_sq = ht * ht * (rx * rx + rz * rz);
  }
  return found && best_d2_sq < kVoidDistance * kVoidDistance;
}

// Walkable collision ground at (wx, wz) near ref_y: first from just over Link's head, then from
// higher up for steep slopes.
void sample_ground_cell(const LinkState& s, bool use_phive, f32 ref_y, f32 wx, f32 wz,
                        ShiftCell& c) noexcept {
  c = ShiftCell{};
  c.sampled = true;
  if (use_phive) {
    const auto cast = [](Vec3 from, Vec3 to) noexcept { return game::phive_ground_cast(from, to); };
    const Vec3 to1{wx, ref_y - 12.0f, wz};
    auto hit = cast({wx, ref_y + 2.8f, wz}, to1);
    bool ok = hit && hit->normal.y > kShiftWalkNy && hit->pos.y < ref_y + 2.75f;
    // Skip Link's own capsule right at his feet.
    if (ok && std::abs(wx - s.pos.x) < 0.65f && std::abs(wz - s.pos.z) < 0.65f && hit->pos.y > s.pos.y + 0.25f) {
      hit = cast({wx, s.pos.y + 0.15f, wz}, to1);
      ok = hit && hit->normal.y > kShiftWalkNy;
      if (!ok) {
        hit = game::RaycastHit{.pos = {wx, s.pos.y, wz}, .normal = {0.0f, 1.0f, 0.0f}};
        ok = true;
      }
    }
    if (!ok) {
      hit = cast({wx, ref_y + 9.0f, wz}, {wx, ref_y + 2.2f, wz});
      ok = hit && hit->normal.y > kShiftWalkNy && hit->pos.y < ref_y + 8.95f;
    }
    if (ok) {
      c.y = hit->pos.y;
      c.nx = hit->normal.x;
      c.ny = hit->normal.y;
      c.nz = hit->normal.z;
      c.has_ground = true;
    }
    return;
  }
  // Without the raycast: the mapped ground cell nearest ref_y.
  const int ix = to_cell(wx) - g.box_min[0], iz = to_cell(wz) - g.box_min[2];
  if (ix < 0 || ix >= kBoxX || iz < 0 || iz >= kBoxZ)
    return;
  int best = -1, best_d = kBoxY;
  const int mid_y = to_cell(ref_y) - g.box_min[1];
  for (int iy = 1; iy < kBoxY; ++iy) {
    if (!is_ground(ix, iy, iz))
      continue;
    const int d = iy > mid_y ? iy - mid_y : mid_y - iy;
    if (d < best_d) {
      best_d = d;
      best = iy;
    }
  }
  if (best >= 0) {
    c.y = static_cast<f32>(g.box_min[1] + best);
    c.ny = 1.0f;
    c.has_ground = true;
  }
}

// Ground tiles from shift_grid, nearest ring first; flat runs of one shade merge along +X.
void build_shift_quads() noexcept {
  g.shift_quads.clear();
  const f32 ring_w = static_cast<f32>(kShiftRadius + 1) / static_cast<f32>(kShiftRings);
  const auto ring_of = [ring_w](f32 d) noexcept { return std::min(static_cast<int>(d / ring_w), kShiftRings - 1); };
  const auto colour = [](u8 state) noexcept {
    return state == kShiftOk ? render::palette::kVoidShiftOk : render::palette::kVoidShiftFail;
  };
  for (int ring_no = 0; ring_no < kShiftRings; ++ring_no) {
    for (int gz = 0; gz < kShiftGrid; ++gz) {
      const int dz = gz - kShiftRadius;
      const f32 wz0 = static_cast<f32>(g.shift_oz + dz);
      for (int gx = 0; gx < kShiftGrid;) {
        const ShiftCell& c = g.shift_grid[gz][gx];
        const int dx = gx - kShiftRadius;
        if (c.state == kShiftNone || static_cast<f32>(dx * dx + dz * dz) > kShiftRadiusSq) {
          ++gx;
          continue;
        }
        if (c.ny > kShiftFlatNy) {
          int run_end = gx + 1;
          f32 sum_y = c.y;
          while (run_end < kShiftGrid) {
            const ShiftCell& n = g.shift_grid[gz][run_end];
            const int ndx = run_end - kShiftRadius;
            if (n.state != c.state || n.ny <= kShiftFlatNy ||
                static_cast<f32>(ndx * ndx + dz * dz) > kShiftRadiusSq || std::abs(n.y - c.y) > kShiftMergeDy)
              break;
            sum_y += n.y;
            ++run_end;
          }
          const int len = run_end - gx;
          const f32 mid_dx = static_cast<f32>(dx) + static_cast<f32>(len) * 0.5f - 0.5f;
          if (ring_of(fast_sqrtf(mid_dx * mid_dx + static_cast<f32>(dz * dz))) == ring_no &&
              !g.shift_quads.full()) {
            const f32 y = sum_y / static_cast<f32>(len) + kShiftGroundLift;
            (void)g.shift_quads.push_back(
                Face{{static_cast<f32>(g.shift_ox + dx), y, wz0}, {static_cast<f32>(len), 0.0f, 0.0f},
                     {0.0f, 0.0f, 1.0f}, colour(c.state)});
          }
          gx = run_end;
        } else {
          if (ring_of(fast_sqrtf(static_cast<f32>(dx * dx + dz * dz))) == ring_no &&
              !g.shift_quads.full()) {
            const f32 sx = std::clamp(-c.nx / c.ny, -kShiftMaxSlope, kShiftMaxSlope);
            const f32 sz = std::clamp(-c.nz / c.ny, -kShiftMaxSlope, kShiftMaxSlope);
            const f32 base_y = c.y - 0.5f * (sx + sz) + kShiftGroundLift;
            (void)g.shift_quads.push_back(Face{{static_cast<f32>(g.shift_ox + dx), base_y, wz0},
                                               {1.0f, sx, 0.0f}, {0.0f, sz, 1.0f}, colour(c.state)});
          }
          ++gx;
        }
      }
    }
  }
  g.shift_quads_dirty = false;
}

void update_shift_grid(const LinkState& s, const std::array<int, 3>& here) noexcept {
  init_probe_rays();
  if (!g.box_valid) {
    g.shift_grid_valid = false;
    g.shift_quads.clear();
    return;
  }
  f32 dy_probe = s.probe_pos.y - s.pos.y;
  if (!(dy_probe >= -0.5f && dy_probe <= 3.0f))
    dy_probe = kProbeDefaultDy;

  bool need_full = !g.shift_grid_valid || (g.frames - g.shift_height_frame >= kRebuildFrames) ||
                   std::abs(s.pos.y - g.shift_ref_y) > 2.5f;
  const int dgx = here[0] - g.shift_ox, dgz = here[2] - g.shift_oz;
  if (!need_full && (dgx != 0 || dgz != 0)) {
    if (dgx < -4 || dgx > 4 || dgz < -4 || dgz > 4) {
      need_full = true;
    } else {
      // Keep the samples still in the grid; only the newly exposed border cells are cast.
      for (auto& row : g.shift_tmp)
        row.fill(ShiftCell{});
      for (int gz = 0; gz < kShiftGrid; ++gz) {
        const int oz = gz + dgz;
        if (oz < 0 || oz >= kShiftGrid)
          continue;
        for (int gx = 0; gx < kShiftGrid; ++gx) {
          const int ox = gx + dgx;
          if (ox >= 0 && ox < kShiftGrid)
            g.shift_tmp[gz][gx] = g.shift_grid[oz][ox];
        }
      }
      g.shift_grid = g.shift_tmp;
      g.shift_ox = here[0];
      g.shift_oz = here[2];
      g.shift_quads_dirty = true;
    }
  }
  if (need_full) {
    for (auto& row : g.shift_grid)
      row.fill(ShiftCell{});
    g.shift_ox = here[0];
    g.shift_oz = here[2];
    g.shift_ref_y = s.pos.y;
    g.shift_height_frame = g.frames;
    g.shift_grid_valid = true;
    g.shift_quads_dirty = true;
  }

  bool anchor_changed = s.has_point != g.shift_anchor_had || std::abs(dy_probe - g.shift_eval_dy) > 0.15f;
  if (!anchor_changed && s.has_point) {
    const Vec3 d = s.point - g.shift_anchor;
    anchor_changed = d.x * d.x + d.y * d.y + d.z * d.z > 0.05f * 0.05f;
  }
  if (anchor_changed) {
    invalidate_shift_eval();
    g.shift_anchor_had = s.has_point;
    g.shift_anchor = s.point;
    g.shift_eval_dy = dy_probe;
  }

  const bool use_phive = game::phive_raycast_ready();
  for (int gz = 0; gz < kShiftGrid; ++gz) {
    const int dz = gz - kShiftRadius;
    const f32 wz = static_cast<f32>(g.shift_oz + dz) + 0.5f;
    for (int gx = 0; gx < kShiftGrid; ++gx) {
      const int dx = gx - kShiftRadius;
      if (static_cast<f32>(dx * dx + dz * dz) > kShiftRadiusSq)
        continue;
      ShiftCell& c = g.shift_grid[gz][gx];
      const f32 wx = static_cast<f32>(g.shift_ox + dx) + 0.5f;
      if (!c.sampled) {
        sample_ground_cell(s, use_phive, g.shift_ref_y, wx, wz, c);
        g.shift_quads_dirty = true;
      }
      if (c.has_ground && !c.eval_ok) {
        const u8 next = will_ring_shift(s, dy_probe, wx, c.y, wz) ? kShiftOk : kShiftFail;
        if (next != c.state)
          g.shift_quads_dirty = true;
        c.state = next;
        c.eval_ok = true;
      }
    }
  }
  if (g.shift_quads_dirty)
    build_shift_quads();
}

bool rebuild_due(const std::array<int, 3>& here, bool ground, bool deadly) noexcept {
  if (!g.box_valid)
    return g.frames - g.built_frame >= kRetryFrames;
  if (g.frames - g.built_frame >= kRebuildFrames || g.built_ground != ground || g.built_deadly != deadly)
    return true;
  for (int axis = 0; axis < 3; ++axis) {
    const int off = here[axis] - (g.box_min[axis] + kBoxMiddle[axis]);
    if (off > kRebuildMoved || off < -kRebuildMoved)
      return true;
  }
  return false;
}

// --- drawing -----------------------------------------------------------------------------------

void face(render::BudgetedOverlay& e, const Face& f, f32 alpha) noexcept {
  const Vec3 p1 = f.corner + f.u;
  e.quad(f.corner, p1, p1 + f.v, f.corner + f.v, f.rgb, alpha);
}

Vec3 fence_corner(Vec3 centre, int j) noexcept {
  const f32 angle = kTwoPi * static_cast<f32>(j) / kRingSegments;
  return {centre.x + kVoidDistance * sinf(angle), 0.0f, centre.z + kVoidDistance * cosf(angle)};
}

// The fence Link has to stay in while off the map: rings at his feet and kRingReach over and under,
// joined by eight uprights, its sides filled; and a line back to the point while nothing's under him.
void draw_fence(render::BudgetedOverlay& e, const LinkState& s) noexcept {
  const u32 rgb = (s.flags & kFlagFarFromGround) ? render::palette::kVoidDeadly : render::palette::kVoidRing;
  const f32 y = s.pos.y + kLift;
  for (int j = 0; j < kRingSegments; ++j) {
    Vec3 a = fence_corner(s.point, j), b = fence_corner(s.point, j + 1);
    for (int level = -1; level <= 1; ++level) {
      a.y = b.y = y + static_cast<f32>(level) * kRingReach;
      e.line(a, b, rgb);
    }
    if (j % kRingPostEvery == 0)
      e.line({a.x, y - kRingReach, a.z}, {a.x, y + kRingReach, a.z}, rgb);
  }
  if (!s.on_map)
    e.line({s.pos.x, y, s.pos.z}, s.point, rgb);
}

void fence_faces(render::BudgetedOverlay& e, const LinkState& s) noexcept {
  const u32 rgb = (s.flags & kFlagFarFromGround) ? render::palette::kVoidDeadly : render::palette::kVoidRing;
  const f32 y = s.pos.y + kLift;
  for (int j = 0; j < kRingSegments; ++j) {
    Vec3 a = fence_corner(s.point, j);
    const Vec3 b = fence_corner(s.point, j + 1);
    a.y = y - kRingReach;
    face(e, Face{a, {b.x - a.x, 0.0f, b.z - a.z}, {0.0f, 2.0f * kRingReach, 0.0f}, rgb},
           render::palette::kFaceAlpha);
  }
}

// One plane of the outer box: outline, a cross through it, and its fill.
void bounds_patch(render::BudgetedOverlay& e, Vec3 c, Vec3 u, Vec3 v, u32 rgb) noexcept {
  const Vec3 p1 = c + u, p2 = p1 + v, p3 = c + v;
  e.line(c, p1, rgb);
  e.line(p1, p2, rgb);
  e.line(p2, p3, rgb);
  e.line(p3, c, rgb);
  e.line(c + u * 0.5f, p3 + u * 0.5f, rgb);
  e.line(c + v * 0.5f, p1 + v * 0.5f, rgb);
  face(e, Face{c, u, v, rgb}, render::palette::kFaceAlpha);
}

// The sides and floor of the ground map's box (+5) within kBoundsShowRange of Link.
void draw_outer_bounds(render::BudgetedOverlay& e, const LinkState& s) noexcept {
  const u32 rgb = s.outside ? render::palette::kVoidDeadly : render::palette::kVoidBounds;
  const f32 x0 = s.aabb_min.x - kProbeBoxMargin, x1 = s.aabb_max.x + kProbeBoxMargin;
  const f32 y0 = s.aabb_min.y - kProbeBoxMargin;
  const f32 z0 = s.aabb_min.z - kProbeBoxMargin, z1 = s.aabb_max.z + kProbeBoxMargin;
  const f32 y_lo = std::max(s.pos.y - kBoundsWallHalf, y0);
  const f32 y_hi = std::max(s.pos.y + kBoundsWallHalf, y_lo + 1.0f);
  const Vec3 up{0.0f, y_hi - y_lo, 0.0f};

  const f32 z_lo = std::max(s.pos.z - kBoundsPatchHalf, z0);
  const f32 z_hi = std::min(s.pos.z + kBoundsPatchHalf, z1);
  if (z_hi > z_lo) {
    for (const f32 x : {x0, x1}) {
      if (std::abs(s.pos.x - x) <= kBoundsShowRange)
        bounds_patch(e, {x, y_lo, z_lo}, {0.0f, 0.0f, z_hi - z_lo}, up, rgb);
    }
  }
  const f32 x_lo = std::max(s.pos.x - kBoundsPatchHalf, x0);
  const f32 x_hi = std::min(s.pos.x + kBoundsPatchHalf, x1);
  if (x_hi > x_lo) {
    for (const f32 z : {z0, z1}) {
      if (std::abs(s.pos.z - z) <= kBoundsShowRange)
        bounds_patch(e, {x_lo, y_lo, z}, {x_hi - x_lo, 0.0f, 0.0f}, up, rgb);
    }
  }
  if (x_hi > x_lo && z_hi > z_lo && std::abs(s.pos.y - y0) <= kBoundsShowRange)
    bounds_patch(e, {x_lo, y0, z_lo}, {x_hi - x_lo, 0.0f, 0.0f}, {0.0f, 0.0f, z_hi - z_lo}, rgb);
}

// The edges nearest Link that fit in `room`: counted by distance step, then taken up to the step
// that fits.
void nearest_edges(render::BudgetedOverlay& e, const LinkState& s, int room) noexcept {
  const f32 reach = static_cast<f32>(kBoxX);
  std::array<int, kEdgeSteps> counts{};
  for (int i = 0; i < g.n_edges; ++i) {
    const Edge& ed = g.edges[i];
    const f32 dx = (ed.a.x + ed.b.x) / 2 - s.pos.x, dy = (ed.a.y - s.pos.y) * kHeightCounts;
    const f32 dz = (ed.a.z + ed.b.z) / 2 - s.pos.z;
    const int step = static_cast<int>(fast_sqrtf(dx * dx + dy * dy + dz * dz) / reach * kEdgeSteps);
    g.edge_step[i] = static_cast<u8>(std::min(step, kEdgeSteps - 1));
    ++counts[g.edge_step[i]];
  }
  int last = 0, total = 0;
  while (last < kEdgeSteps && total + counts[last] <= room)
    total += counts[last++];
  for (int i = 0; i < g.n_edges; ++i) {
    if (g.edge_step[i] < last)
      e.line(g.edges[i].a, g.edges[i].b, g.edges[i].rgb);
  }
}

// Deadly columns' sides within kWallRange of Link (level), the nearest ring first.
void column_faces(render::BudgetedOverlay& e, const LinkState& s) noexcept {
  const f32 ring_width = kWallRange / kWallRings;
  for (int ring = 0; ring < kWallRings; ++ring) {
    for (const Face& w : g.walls) {
      const f32 dx = w.corner.x + w.u.x / 2 - s.pos.x, dz = w.corner.z + w.u.z / 2 - s.pos.z;
      if (static_cast<int>(fast_sqrtf(dx * dx + dz * dz) / ring_width) == ring)
        face(e, w, render::palette::kFaceAlpha);
    }
  }
}

}  // namespace

constinit VoidMapFeature g_voidmap{};

void VoidMapFeature::on_overlay(render::Overlay3D& ov) noexcept {
  ov.set_source(render::OverlaySource::VoidMap);
  ++g.frames;
  if (!shown)
    return;
  const auto env = game::active_env();
  if (!env.valid())
    return;
  const uptr mgr = map_manager(env);
  const auto s = mgr ? link_state() : std::nullopt;

  if (s) {
    render::BudgetedOverlay e(ov, xray, kDrawStyle);
    // Faces first (drawn under the lines), then lines, in priority order.
    if (show_ring && s->has_point)
      fence_faces(e, *s);
    if (show_ring && s->has_point)
      draw_fence(e, *s);
    if (show_bounds && s->has_bounds)
      draw_outer_bounds(e, *s);
    if (show_ground || show_deadly || show_shift) {
      const std::array<int, 3> here = {to_cell(s->pos.x), to_cell(s->pos.y), to_cell(s->pos.z)};
      if (rebuild_due(here, show_ground, show_deadly))
        rebuild(mgr, here, show_ground, show_deadly);
      if (show_shift) {
        update_shift_grid(*s, here);
        if (g.shift_grid_valid && g.box_valid) {
          for (usize i = 0; i < g.shift_quads.size(); ++i)
            face(e, g.shift_quads[i], render::palette::kGroundFaceAlpha);
        }
      }
      if (show_deadly && g.box_valid)
        column_faces(e, *s);
      if (show_ground || show_deadly)
        nearest_edges(e, *s, static_cast<int>(e.lines_left()));
    }
  }
}

// The void phase when Link voids far from the ground, whether the map is shown or not.
void track_voided_phase(const game::GameEnv& env) noexcept {
  const uptr actor = game::link_actor();
  const uptr parts = actor ? env.read_ptr(actor + game::off::kActorComponents) : 0;
  const uptr player = game::aligned_ptr(parts) ? env.read_ptr(parts + game::off::kCompPlayer) : 0;
  const uptr probe = game::aligned_ptr(parts) ? env.read_ptr(parts + game::off::kCompProbe) : 0;
  const auto flags = game::aligned_ptr(player) ? env.read_opt<u32>(player + kPlayerGroundFlags) : std::nullopt;
  const auto phase =
      game::aligned_ptr(probe) ? env.read_opt<i32>(probe + game::off::kProbeCPhase) : std::nullopt;
  if (!flags || !phase)
    return;  // (the flag kept: a frame without the probe doesn't make a void still on a new one)
  const u32 now = *flags & kFlagFarFromGround;
  if (now & ~g.phase_flags_were)
    g.voided_phase1 = (*phase % 10 + 10) % 10 + 1;
  g.phase_flags_were = now;
}

void VoidMapFeature::on_frame(bool) noexcept {
  const auto env = game::active_env();
  if (env.valid())
    track_voided_phase(env);
  const auto s = shown && env.valid() && map_manager(env) ? link_state() : std::nullopt;
  if (!s) {
    g.void_flags_were = 0;
    return;
  }
  const u32 now = s->flags & (kFlagDeadlyCell | kFlagFarFromGround);
  const u32 set = now & ~g.void_flags_were;
  g.void_flags_were = now;
  if (set & kFlagFarFromGround)
    platform::log_printf("void out: far from ground, link %.2f %.2f %.2f, point %.2f %.2f %.2f, %.2f, "
                         "ray phase %d",
                         s->pos.x, s->pos.y, s->pos.z, s->point.x, s->point.y, s->point.z, s->level,
                         static_cast<int>(g.voided_phase1 - 1));
  if ((set & kFlagDeadlyCell) && s->outside)
    platform::log_printf("void out: outside the map's box, link %.2f %.2f %.2f", s->pos.x, s->pos.y,
                         s->pos.z);
  else if (set & kFlagDeadlyCell)
    platform::log_printf("void out: deadly cell, link %.2f %.2f %.2f, cell at %.2f %.2f %.2f", s->pos.x,
                         s->pos.y, s->pos.z, s->landed.x, s->landed.y, s->landed.z);
}

i32 VoidMapFeature::voided_phase() const noexcept { return g.voided_phase1 - 1; }

void VoidMapFeature::status_text(StringSink& out) const noexcept {
  const auto env = game::active_env();
  if (!env.valid()) {
    out.cat(app::tr("not known for this game version"));
    return;
  }
  const auto s = map_manager(env) ? link_state() : std::nullopt;
  if (!s) {
    out.cat(app::tr("no ground map here"));
  } else if (s->flags & kFlagDeadlyCell) {
    out.cat(app::tr(s->outside ? "VOID  outside the map's box" : "VOID  deadly cell"));
  } else if (s->flags & kFlagFarFromGround) {
    out.cat(app::tr("VOID  far from the ground"));
  } else if (s->on_map) {
    out.cat(app::tr("on the map"));
  } else if (s->has_point) {
    app::trf(out, "off the map  %.1f of %.1f", static_cast<double>(s->level),
             static_cast<double>(kVoidDistance));
  } else {
    out.cat(app::tr("off the map  no ground found"));
  }
}

void VoidMapFeature::on_menu(app::MenuBuilder& root) noexcept {
  root.submenu("scene").submenu("void out", [this](app::MenuBuilder& m) {
    m.setting_toggle("show", shown)
        .hint("where the game's ground map voids link, round link")
        .log_label("void out:")
        .setting_toggle("edge of the ground map", show_ground)
        .hint("white: past it the game finds nothing under link")
        .log_label("void out, ground edge:")
        .indent(2)
        .setting_toggle("deadly cells", show_deadly)
        .hint("red: anywhere in one of these columns link voids at once")
        .log_label("void out, deadly cells:")
        .indent(2)
        .setting_toggle("8 unit fence", show_ring)
        .hint("orange: off the map link voids on leaving it")
        .log_label("void out, fence:")
        .indent(2)
        .setting_toggle("where the fence moves", show_shift)
        .hint("green: the fence moves here   red: it stays where it is")
        .log_label("void out, fence ground:")
        .indent(2)
        .setting_toggle("void areas", show_areas)
        .hint("purple: placed in the map, link voids inside one   red: link is in it")
        .log_label("void out, areas:")
        .indent(2)
        .setting_toggle("map's outer box", show_bounds)
        .hint("cyan: 5 units past the ground map's box (sides and floor) link voids")
        .log_label("void out, outer box:")
        .indent(2)
        .setting_toggle("through the scenery", xray)
        .hint("also where the scenery is in front of them (the game's style)")
        .log_label("void out through the scenery:")
        .indent(2)
        .back("return")
        .dynamic_value("", [this](StringSink& out) noexcept {
          FixedString<64> text;
          auto ts = text.sink();
          status_text(ts);
          app::trf(out, "link   %s", text.c_str());
        })
        .footer_rows(1);
  });
}

void VoidMapFeature::on_settings(app::SettingsVisitor& s) noexcept {
  s.visit("voids_shown", shown);
  s.visit("voids_ground", show_ground);
  s.visit("voids_deadly", show_deadly);
  s.visit("voids_ring", show_ring);
  s.visit("voids_shift", show_shift);
  s.visit("voids_areas", show_areas);
  s.visit("voids_bounds", show_bounds);
  s.visit("voids_xray", xray);
}

bool VoidMapFeature::remote_voidmap(std::string_view args, StringSink& out) noexcept {
  (void)app::remote_toggle_flag("voidmap", args, shown, out);
  return true;
}

std::span<const app::FeatureVerb> VoidMapFeature::remote_verbs() const noexcept {
  static constexpr std::array kVerbs{app::feature_verb("voidmap", &VoidMapFeature::remote_voidmap)};
  return kVerbs;
}

}  // namespace gz::features
