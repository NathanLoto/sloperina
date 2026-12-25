#include "render/nvn_hook.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <string_view>
#include <type_traits>

#include "core/alloc.hpp"
#include "platform/fs.hpp"
#include "platform/got.hpp"
#include "platform/libc_imports.hpp"
#include "platform/log.hpp"
#include "platform/memory.hpp"
#include "platform/svc.hpp"
#include "platform/time.hpp"
#include "render/ui_frame.hpp"
#include "render/gpu/ui_text.hpp"
#include "render/gpu_ui.hpp"
#include "render/nvn_types.hpp"
#include "render/overlay3d.hpp"
#include "render/scene_depth.hpp"

extern "C" void* nvnBootstrapLoader(const char* name);

namespace gz::render {

namespace {

using BootstrapFn = void* (*)(const char*);
using PresentFn = void (*)(NvnQueue*, NvnWindow*, int);
using SetTexturesFn = void (*)(void*, int, NvnTexture* const*);
using DeviceInitFn = bool (*)(NvnDevice*, const void*);
using SetPoolFn = void (*)(NvnCommandBuffer*, const void*);

constexpr usize kMaxTextures = 8;
constexpr usize kSlots = 2;
constexpr usize kPage = 0x1000;
constexpr usize kCmdMemSize = 0x40000;
constexpr usize kCtrlMemSize = 0x8000;
constexpr u64 kSlotWaitNs = 100'000'000ull;
constexpr u64 kStuckSeconds = 5;  // slots still busy this long: the GPU is stuck

constexpr int kSyncTimeoutExpired = 2;
struct NvnFns {
  NvnPoolProcs pool{};
  bool (*cmd_init)(NvnCommandBuffer*, NvnDevice*) = nullptr;
  void (*cmd_add_command)(NvnCommandBuffer*, const NvnMemoryPool*, isize, usize) = nullptr;
  void (*cmd_add_control)(NvnCommandBuffer*, void*, usize) = nullptr;
  void (*cmd_begin)(NvnCommandBuffer*) = nullptr;
  NvnHandle (*cmd_end)(NvnCommandBuffer*) = nullptr;
  void (*cmd_copy_to_texture)(NvnCommandBuffer*, NvnAddr, const NvnTexture*, const void*,
                              const NvnRegion*, int) = nullptr;
  void (*queue_submit)(NvnQueue*, int, const NvnHandle*) = nullptr;
  void (*queue_fence)(NvnQueue*, NvnSync*, int, int) = nullptr;
  bool (*sync_init)(NvnSync*, NvnDevice*) = nullptr;
  int (*sync_wait)(const NvnSync*, u64) = nullptr;
  int (*tex_width)(const NvnTexture*) = nullptr;
  int (*tex_height)(const NvnTexture*) = nullptr;
  int (*tex_format)(const NvnTexture*) = nullptr;
  void (*cmd_clear_color)(NvnCommandBuffer*, int, const f32*, int) = nullptr;
  void (*cmd_scissor)(NvnCommandBuffer*, int, int, int, int) = nullptr;
  void (*window_crop)(const NvnWindow*, NvnRect*) = nullptr;
  void (*cmd_copy_to_buffer)(NvnCommandBuffer*, const NvnTexture*, const void*, const NvnRegion*,
                             NvnAddr, int) = nullptr;
  void (*pool_invalidate)(const NvnMemoryPool*, isize, usize) = nullptr;
};

struct RenderSlot {
  GameBuf pool_mem{};
  GameBuf ctrl_mem{};
  NvnMemoryPool pool{};
  NvnCommandBuffer cmd{};
  NvnSync sync{};
  bool fenced = false;
};

constinit void* g_next_bootstrap = nullptr;
constinit NvnGetProcFn g_real_getproc = nullptr;
constinit PresentFn g_real_present = nullptr;
constinit SetTexturesFn g_real_set_textures = nullptr;
constinit DeviceInitFn g_real_device_init = nullptr;
constinit SetPoolFn g_real_set_texture_pool = nullptr;
constinit SetPoolFn g_real_set_sampler_pool = nullptr;
// The game's texture and sampler pools, as it last set them: put back after our GPU drawing.
constinit std::atomic<const void*> g_game_texture_pool{nullptr};
constinit std::atomic<const void*> g_game_sampler_pool{nullptr};
constinit NvnDevice* g_device = nullptr;
constinit std::array<NvnTexture*, kMaxTextures> g_swapchain{};
constinit int g_swapchain_count = 0;
constinit NvnFns g_fn{};
constinit std::array<RenderSlot, kSlots> g_slots{};
constinit usize g_cur_slot = 0;
constinit bool g_ready = false;
constinit bool g_failed = false;
constinit u32 g_fail_code = 0;
constinit int g_swapchain_format = 0;
constinit bool g_warned_format = false;
constinit bool g_on_screen = false;
constinit u64 g_slot_waiting_since = 0;
constinit NvnRect g_logged_area{};
constinit std::atomic<u32> g_presents{0};
constinit std::atomic<const NvnTraceHooks*> g_trace_hooks{nullptr};

using SetRtFn = void (*)(NvnCommandBuffer*, int, NvnTexture* const*, const void* const*,
                         const NvnTexture*, const void*);
using EndRecFn = NvnHandle (*)(NvnCommandBuffer*);
using QueueSubmitFn = void (*)(NvnQueue*, int, const NvnHandle*);

constinit SetRtFn g_real_set_rt = nullptr;
constinit EndRecFn g_real_end_rec = nullptr;
constinit QueueSubmitFn g_real_submit = nullptr;

// The HUD's picture: the game draws its scene and HUD into a texture of its own, and its last pass
// binds that texture, then the swapchain texture. Per command buffer: the target it bound last,
// how many binds of the picture it has made in a row, and (for the HUD test) how many binds of the
// test's target it has made in the current presented frame.
struct BindRun {
  uptr cmd = 0;
  const NvnTexture* last = nullptr;
  int run = 0;
  int k = 0;
};
constexpr usize kRunCmds = 32;
constexpr usize kRunHist = 16;
constinit FixedVec<BindRun, kRunCmds> g_runs{};
constinit u32 g_runs_frame = 0;
constinit std::array<u32, kRunHist> g_run_hist{};
constinit std::atomic<const NvnTexture*> g_hud_picture{nullptr};
constinit std::atomic<bool> g_runs_lock{false};

// rtbinds' history of the last 64 presents: those whose overlay was drawn at present time (every one
// but the held presents', which aren't counted; the world's overlays are never called into the game's
// own frames, so its calls and ready rows stay 0).
constexpr usize kPresentHist = 64;
constinit std::array<bool, kPresentHist> g_present_hist{};
constinit bool g_presenting_held = false;

constinit std::atomic<uptr> g_hud_test_target{0};
constinit std::atomic<uptr> g_hud_test_cmd{0};
constinit std::atomic<int> g_hud_test_bind{0};

void runs_lock() noexcept {
  while (g_runs_lock.exchange(true, std::memory_order_acquire)) {
  }
}
void runs_unlock() noexcept { g_runs_lock.store(false, std::memory_order_release); }

bool is_swapchain(const NvnTexture* t) noexcept {
  for (int i = 0; i < g_swapchain_count; ++i)
    if (g_swapchain[static_cast<usize>(i)] == t)
      return true;
  return false;
}

// After the game's own SetRenderTargets, on whichever thread records `cmd`: the HUD's picture and
// its bind runs, and the HUD test's magenta clear of the target's top left quarter at its nth bind.
void after_set_rt(NvnCommandBuffer* cmd, const NvnTexture* target) noexcept {
  const uptr target_addr = reinterpret_cast<uptr>(target);
  const uptr cmd_addr = reinterpret_cast<uptr>(cmd);
  const u32 presents = g_presents.load(std::memory_order_relaxed);
  runs_lock();
  if (g_runs_frame != presents) {
    for (BindRun& run : g_runs)
      run.k = 0;
    g_runs_frame = presents;
  }
  BindRun* found = g_runs.find([&](const BindRun& run) noexcept { return run.cmd == cmd_addr; });
  if (!found)
    found = g_runs.emplace_back(BindRun{cmd_addr, nullptr, 0, 0});
  if (!found) {
    runs_unlock();
    return;
  }
  BindRun& r = *found;
  const NvnTexture* before = r.last;
  r.last = target;
  if (is_swapchain(target) && before && !is_swapchain(before))
    g_hud_picture.store(before, std::memory_order_relaxed);
  const bool hud = target && target == g_hud_picture.load(std::memory_order_relaxed);
  if (r.run && !(hud && before == target))
    ++g_run_hist[std::min(static_cast<usize>(r.run), kRunHist - 1)];
  r.run = hud ? (before == target ? r.run + 1 : 1) : 0;
  const uptr test_target = g_hud_test_target.load(std::memory_order_relaxed);
  const int k = test_target && target_addr == test_target ? ++r.k : 0;
  runs_unlock();

  const int bind = g_hud_test_bind.load(std::memory_order_relaxed);
  const uptr test_cmd = g_hud_test_cmd.load(std::memory_order_relaxed);
  if (k && k == bind && (!test_cmd || test_cmd == cmd_addr) && g_fn.cmd_clear_color &&
      g_fn.cmd_scissor && g_fn.tex_width && g_fn.tex_height) {
    static constexpr std::array<f32, 4> kMagenta = {1.0f, 0.0f, 1.0f, 1.0f};
    const int w = g_fn.tex_width(target), h = g_fn.tex_height(target);
    g_fn.cmd_scissor(cmd, 0, 0, w / 2, h / 2);
    g_fn.cmd_clear_color(cmd, 0, kMagenta.data(), 0xF);
    g_fn.cmd_scissor(cmd, 0, 0, w, h);
  }
}

void hook_set_rt(NvnCommandBuffer* cmd, int num_colors, NvnTexture* const* colors,
                 const void* const* color_views, const NvnTexture* depth, const void* depth_view) {
  if (const auto* th = g_trace_hooks.load(std::memory_order_acquire); th && th->on_set_render_targets)
    th->on_set_render_targets(cmd, num_colors, colors, depth);
  g_real_set_rt(cmd, num_colors, colors, color_views, depth, depth_view);
  if (num_colors > 0 && colors && colors[0])
    after_set_rt(cmd, colors[0]);
}

NvnHandle hook_end_rec(NvnCommandBuffer* cmd) {
  const NvnHandle handle = g_real_end_rec(cmd);
  if (const auto* th = g_trace_hooks.load(std::memory_order_acquire); th && th->on_end_recording)
    th->on_end_recording(cmd, handle);
  return handle;
}

void hook_submit(NvnQueue* queue, int num_cmds, const NvnHandle* handles) {
  if (const auto* th = g_trace_hooks.load(std::memory_order_acquire); th && th->on_queue_submit)
    th->on_queue_submit(queue, num_cmds, handles);
  g_real_submit(queue, num_cmds, handles);
}

void overlay_fail(const char* why, u32 code) noexcept {
  platform::log_printf("on-screen drawing off: %s", why);
  g_failed = true;
  g_fail_code = code;
}

bool load_nvn_procs() noexcept {
  if (!g_real_getproc || !g_device)
    return false;
  bool ok = true;
  auto load = [&]<typename Fn>(Fn& dst, const char* name) {
    dst = reinterpret_cast<Fn>(g_real_getproc(g_device, name));
    if (!dst && ok) {
      platform::log_printf("NVN has no %s", name);
      ok = false;
    }
  };
  auto load_opt = [&]<typename Fn>(Fn& dst, const char* name) {
    dst = reinterpret_cast<Fn>(g_real_getproc(g_device, name));
  };
  const char* missing = "nvnMemoryPool";
  if (!g_fn.pool.load(g_device, g_real_getproc, &missing)) {
    platform::log_printf("NVN has no %s", missing);
    return false;
  }
  load(g_fn.cmd_init, "nvnCommandBufferInitialize");
  load(g_fn.cmd_add_command, "nvnCommandBufferAddCommandMemory");
  load(g_fn.cmd_add_control, "nvnCommandBufferAddControlMemory");
  load(g_fn.cmd_begin, "nvnCommandBufferBeginRecording");
  load(g_fn.cmd_end, "nvnCommandBufferEndRecording");
  load(g_fn.cmd_copy_to_texture, "nvnCommandBufferCopyBufferToTexture");
  load(g_fn.queue_submit, "nvnQueueSubmitCommands");
  load(g_fn.queue_fence, "nvnQueueFenceSync");
  load(g_fn.sync_init, "nvnSyncInitialize");
  load(g_fn.sync_wait, "nvnSyncWait");
  load(g_fn.tex_width, "nvnTextureGetWidth");
  load(g_fn.tex_height, "nvnTextureGetHeight");
  load(g_fn.tex_format, "nvnTextureGetFormat");
  load(g_fn.window_crop, "nvnWindowGetCrop");
  load_opt(g_fn.cmd_clear_color, "nvnCommandBufferClearColor");
  load_opt(g_fn.cmd_scissor, "nvnCommandBufferSetScissor");
  load_opt(g_fn.cmd_copy_to_buffer, "nvnCommandBufferCopyTextureToBuffer");
  load_opt(g_fn.pool_invalidate, "nvnMemoryPoolInvalidateMappedRange");
  return ok;
}

bool init_render_slots() noexcept {
  if (g_ready)
    return true;
  if (g_failed)
    return false;
  if (!g_real_getproc || !g_device || g_swapchain_count <= 0)
    return false;  // not yet: tried again next frame
  if (!load_nvn_procs()) {
    overlay_fail("missing NVN function", 1u);
    return false;
  }
  NvnTexture* first = g_swapchain[0];
  g_swapchain_format = g_fn.tex_format(first);
  platform::log_printf("swapchain: %d textures, %dx%d, format %d", g_swapchain_count,
                       g_fn.tex_width(first), g_fn.tex_height(first), g_swapchain_format);
  if (nvn_format_bpp(g_swapchain_format) == 0) {
    overlay_fail("unsupported swapchain format (see the log line above)", 5u);
    return false;
  }

  for (auto& s : g_slots) {
    s.pool_mem = GameBuf::alloc(kCmdMemSize, kPage);
    s.ctrl_mem = GameBuf::alloc(kCtrlMemSize, kPage);
    if (!s.pool_mem || !s.ctrl_mem) {
      overlay_fail("out of memory", 2u);
      return false;
    }
    const int pool_flags = (NvnPoolFlag::CpuUncached | NvnPoolFlag::GpuCached).raw();
    if (!g_fn.pool.make_pool(g_device, &s.pool, s.pool_mem.data(), kCmdMemSize, pool_flags)) {
      overlay_fail("memory pool", 3u);
      return false;
    }
    if (!g_fn.cmd_init(&s.cmd, g_device)) {
      overlay_fail("command buffer", 3u);
      return false;
    }
    if (!g_fn.sync_init(&s.sync, g_device)) {
      overlay_fail("sync", 3u);
      return false;
    }
    s.fenced = false;
  }
  g_ready = true;
  platform::log_printf("on-screen drawing ready");
  return true;
}

// The part of the texture that's shown. The game can render into a larger texture than it
// displays (Lichii: 2560x1440 textures, crop 1920x1080), so positions come from the crop.
NvnRect visible_area(const NvnWindow* window, i32 tw, i32 th) noexcept {
  NvnRect crop{0, 0, 0, 0};
  if (window && g_fn.window_crop)
    g_fn.window_crop(window, &crop);
  if (crop.w <= 0 || crop.h <= 0 || crop.x < 0 || crop.y < 0 || crop.x + crop.w > tw ||
      crop.y + crop.h > th)
    crop = NvnRect{0, 0, tw, th};
  if (crop.x != g_logged_area.x || crop.y != g_logged_area.y || crop.w != g_logged_area.w ||
      crop.h != g_logged_area.h) {
    g_logged_area = crop;
    platform::log_printf("visible area %dx%d at %d,%d of %dx%d", crop.w, crop.h, crop.x, crop.y,
                         tw, th);
  }
  return crop;
}

// Equal-size formats share the buffers; another size isn't drawn on.
void drop_kept_picture() noexcept;

bool accept_format(int format) noexcept {
  if (format == g_swapchain_format)
    return true;
  const int previous = g_swapchain_format;
  if (!nvn_format_change_ok(previous, format)) {
    if (!g_warned_format)
      platform::log_printf("unsupported swapchain format change from %d to %d; skipping overlay",
                           previous, format);
    g_warned_format = true;
    return false;
  }
  g_warned_format = false;
  g_swapchain_format = format;
  drop_kept_picture();  // kept in the other format: not copied back raw
  platform::log_printf("swapchain format changed from %d to %d; drawing continues", previous,
                       format);
  return true;
}

void draw_overlay(NvnQueue* queue, const NvnWindow* window, int tex_index) noexcept {
  auto& ch = ui_frame_channel();
  ch.acquire();
  const auto& frame = ch.read_buf();
  gpu::use_ui_words(&frame.menu);

  auto& ov_ch = overlay3d_channel();
  ov_ch.acquire();
  const auto& ov = ov_ch.read_buf();
  const bool has_3d = ov.has_camera && (!ov.lines.empty() || !ov.tris.empty() || !ov.bars.empty() ||
                                        !ov.labels.empty());
  const bool has_ui = frame.has_panels() || frame.pause_icon.visible || gpu_ui_fading();

  if ((!has_ui && !has_3d) || g_failed)
    return;
  if (tex_index < 0 || tex_index >= g_swapchain_count) {
    static constinit bool warned = false;
    if (!warned)
      platform::log_printf("present of texture %d, but %d swapchain textures seen", tex_index,
                           g_swapchain_count);
    warned = true;
    return;
  }
  NvnTexture* tex = g_swapchain[static_cast<usize>(tex_index)];
  if (!tex || !init_render_slots())
    return;

  const int fmt = g_fn.tex_format(tex);
  const int tw = g_fn.tex_width(tex);
  const int th = g_fn.tex_height(tex);
  if (tw <= 0 || th <= 0 || !accept_format(fmt))
    return;
  const NvnRect area = visible_area(window, tw, th);

  // The slot, once the GPU is done with what it last held (nearly always long done). If it isn't,
  // nothing is drawn over this frame and the next tries the same slot again; only a GPU that stays
  // stuck ends drawing.
  RenderSlot& slot = g_slots[g_cur_slot];
  if (slot.fenced) {
    if (g_fn.sync_wait(&slot.sync, kSlotWaitNs) >= kSyncTimeoutExpired) {
      const u64 now = platform::monotonic_ticks();
      if (!g_slot_waiting_since)
        g_slot_waiting_since = now ? now : 1;
      else if (now - g_slot_waiting_since > kStuckSeconds * platform::tick_frequency())
        overlay_fail("GPU didn't finish the previous copy", 6u);
      return;
    }
    slot.fenced = false;
  }
  g_slot_waiting_since = 0;

  // the glyph atlas starts afresh when it's full: its staging rows are rewritten, so every slot's
  // copy must be done first (rare: a new text size or language)
  if (gpu_ui_atlas_resetting()) {
    for (RenderSlot& other : g_slots) {
      if (!other.fenced)
        continue;
      if (g_fn.sync_wait(&other.sync, kSlotWaitNs) >= kSyncTimeoutExpired)
        return;
      other.fenced = false;
    }
  }

  if (!g_presenting_held)
    g_present_hist[g_presents.load(std::memory_order_relaxed) % kPresentHist] = true;

  if (!gpu_ui_ready()) {
    if (!gpu_ui_can_init() || !gpu_ui_init(g_device, g_real_getproc))
      return;
  }

  g_fn.cmd_add_command(&slot.cmd, &slot.pool, 0, kCmdMemSize);
  g_fn.cmd_add_control(&slot.cmd, slot.ctrl_mem.data(), kCtrlMemSize);
  g_fn.cmd_begin(&slot.cmd);

  const GpuTarget target{tex, area, th, g_game_texture_pool.load(std::memory_order_relaxed),
                         g_game_sampler_pool.load(std::memory_order_relaxed)};
  const bool drew_any = gpu_ui_render(&slot.cmd, target, g_cur_slot, frame, ov);

  const NvnHandle handle = g_fn.cmd_end(&slot.cmd);
  if (drew_any) {
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#endif
    g_fn.queue_submit(queue, 1, &handle);
    g_fn.queue_fence(queue, &slot.sync, kNvnSyncAllGpuComplete, 0);
    slot.fenced = true;
    g_cur_slot = (g_cur_slot + 1u) % kSlots;
    if (!g_on_screen) {
      g_on_screen = true;
      set_drawn_on_screen();
      platform::log_printf("drawing on screen on %dx%d", tw, th);
    }
  }
}

// --- presenting while held ---------------------------------------------------------------------
// While frame advance holds the game in the frame hook, the game presents nothing (its render
// thread is idle), so nothing drawn reaches the screen. So the game's thread presents frames of
// its own from the hold loop, the way the game does it: nvnWindowAcquireTexture (with a sync) ->
// nvnQueueWaitSync on the present queue -> our work -> present. Our work: the game's last picture,
// kept before our panels went on it, copied in, then the overlay drawn over it. The picture is
// kept only from the frame frame advance pauses on until it runs again. It lives in this module's
// own .bss (kCleanMaxBytes), outside the game's heap; a larger picture (or a format of more than 4
// bytes a pixel) isn't drawn on while paused.
constexpr usize kCleanMaxBytes = 2560u * 1440u * 4u;
alignas(kPage) constinit std::array<u8, kCleanMaxBytes + kPage> g_clean_storage{};  // + a page of commands
alignas(16) constinit std::array<u8, kCtrlMemSize> g_clean_control{};

using WindowAcquireFn = int (*)(NvnWindow*, NvnSync*, int*);
using QueueWaitSyncFn = void (*)(NvnQueue*, const NvnSync*);

enum class HeldState : u8 { None, Ready, Failed };
constinit HeldState g_held_state = HeldState::None;
constinit WindowAcquireFn g_window_acquire = nullptr;
constinit QueueWaitSyncFn g_queue_wait_sync = nullptr;
constinit NvnSync g_acquire_sync{};
constinit NvnSync g_clean_sync{};
constinit NvnCommandBuffer g_clean_cmd{};
constinit NvnMemoryPool g_clean_pool{};
constinit bool g_clean_pool_made = false;
constinit bool g_clean_sync_used = false;
constinit i32 g_clean_w = 0;
constinit i32 g_clean_h = 0;
constinit bool g_clean_wanted = false;  // frame advance is paused: keep the game's picture
constinit bool g_clean_valid = false;   // g_clean_storage holds one
constinit bool g_frozen = false;
constinit NvnQueue* g_present_queue = nullptr;
constinit NvnWindow* g_present_window = nullptr;
constinit u32 g_held_presents = 0;
constinit std::atomic<bool> g_present_lock{false};

// The game's presents (its render thread) and ours while frame advance holds it (the game's
// thread) draw with the same objects: one at a time.
void lock_present() noexcept {
  while (g_present_lock.exchange(true, std::memory_order_acquire))
    platform::svc::sleep_ns(0);
}
void unlock_present() noexcept { g_present_lock.store(false, std::memory_order_release); }

void drop_kept_picture() noexcept {
  g_clean_valid = false;
  g_clean_wanted = false;
}

bool clean_target_matches(int width, int height, int format) noexcept {
  return nvn_same_target(width, height, format, g_clean_w, g_clean_h, g_swapchain_format);
}

void held_fail(const char* why) noexcept {
  platform::log_printf("frame advance: no drawing while paused: %s", why);
  g_held_state = HeldState::Failed;
}

bool held_init() noexcept {
  if (g_held_state != HeldState::None)
    return g_held_state == HeldState::Ready;
  g_window_acquire =
      reinterpret_cast<WindowAcquireFn>(g_real_getproc(g_device, "nvnWindowAcquireTexture"));
  g_queue_wait_sync =
      reinterpret_cast<QueueWaitSyncFn>(g_real_getproc(g_device, "nvnQueueWaitSync"));
  if (!g_window_acquire || !g_queue_wait_sync || !g_fn.cmd_copy_to_buffer) {
    held_fail("NVN has no nvnWindowAcquireTexture / nvnQueueWaitSync");
    return false;
  }
  if (!g_fn.sync_init(&g_acquire_sync, g_device) || !g_fn.sync_init(&g_clean_sync, g_device) ||
      !g_fn.cmd_init(&g_clean_cmd, g_device)) {
    held_fail("sync or command buffer");
    return false;
  }
  g_held_state = HeldState::Ready;
  return true;
}

// Waits for the GPU to be done with the kept picture (its last copy in or out).
bool clean_idle(u64 timeout_ns) noexcept {
  return !g_clean_sync_used || g_fn.sync_wait(&g_clean_sync, timeout_ns) < kSyncTimeoutExpired;
}

// The pool over g_clean_storage, the first time it's needed; kept from then on. The swapchain's
// size is read again at each pause: a later, smaller one still fits.
bool clean_ready() noexcept {
  if (!g_ready || g_failed || g_swapchain_count <= 0 || !held_init())
    return false;
  NvnTexture* first = g_swapchain[0];
  const i32 w = g_fn.tex_width(first);
  const i32 h = g_fn.tex_height(first);
  const usize bpp = nvn_format_bpp(g_swapchain_format);
  const usize size = (static_cast<usize>(w) * static_cast<usize>(h) * bpp + kPage - 1) & ~(kPage - 1);
  if (bpp == 0 || size > kCleanMaxBytes) {  // (the bytes are what's tested, whatever the format)
    static constinit bool warned = false;
    if (!warned)
      platform::log_printf(
          "frame advance: a %dx%d picture (%u KiB) is more than the %u KiB kept for it: not drawn "
          "while paused",
          w, h, static_cast<unsigned>(size / 1024), static_cast<unsigned>(kCleanMaxBytes / 1024));
    warned = true;
    return false;
  }
  if (!g_clean_pool_made) {
    const int pool_flags = (NvnPoolFlag::CpuUncached | NvnPoolFlag::GpuCached).raw();
    if (!g_fn.pool.make_pool(g_device, &g_clean_pool, g_clean_storage.data(), g_clean_storage.size(),
                             pool_flags)) {
      held_fail("memory pool");
      return false;
    }
    g_clean_pool_made = true;
    g_clean_sync_used = false;
  }
  g_clean_w = w;
  g_clean_h = h;
  return true;
}

// Records one copy between the kept picture and `tex` (out: texture -> buffer), submitted on
// `queue`.
void clean_copy(NvnQueue* queue, NvnTexture* tex, bool out) noexcept {
  const NvnAddr addr = g_fn.pool.address(&g_clean_pool);
  const NvnRegion whole{0, 0, 0, g_clean_w, g_clean_h, 1};
  g_fn.cmd_add_command(&g_clean_cmd, &g_clean_pool, static_cast<isize>(kCleanMaxBytes), kPage);
  g_fn.cmd_add_control(&g_clean_cmd, g_clean_control.data(), g_clean_control.size());
  g_fn.cmd_begin(&g_clean_cmd);
  if (out)
    g_fn.cmd_copy_to_buffer(&g_clean_cmd, tex, nullptr, &whole, addr, 0);
  else
    g_fn.cmd_copy_to_texture(&g_clean_cmd, addr, tex, nullptr, &whole, 0);
  const NvnHandle handle = g_fn.cmd_end(&g_clean_cmd);
  g_fn.queue_submit(queue, 1, &handle);
  g_fn.queue_fence(queue, &g_clean_sync, kNvnSyncAllGpuComplete, 0);
  g_clean_sync_used = true;
}

// --- texdump: a texture's rows, through the kept picture's memory --------------------------------
constinit std::atomic<uptr> g_texdump_want{0};
constinit std::atomic<int> g_texdump_bpp{8};
constinit std::atomic<bool> g_texdump_ready{false};
constinit int g_texdump_pending = 0;  // 0, or the presents since its copy was submitted
constinit std::array<i32, 4> g_texdump_head{};  // width, height, format, rows
constinit i32 g_texdump_rows_bytes = 0;
constinit i32 g_texdump_px = 0;           // the bytes a pixel the rows were written with
constinit bool g_texdump_px_known = false;  // the format's own (else as asked)
constexpr usize kTexdumpLargestPixel = 16;

bool readable(uptr addr) noexcept {
  platform::SafeMem mem;
  return addr && mem.is_mapped(addr, 0x100, platform::MemPerm::Read);
}

// hook_present (locked): asks the GPU for the wanted texture's rows, then (presents later, once
// it's done) hands them to the game's thread.
void texdump_present(NvnQueue* queue) noexcept {
  if (g_texdump_pending) {  // sent with the game's present: picked up once the GPU is done
    if (!clean_idle(0)) {
      if (++g_texdump_pending > 120) {
        platform::log_printf("texdump: the copy didn't finish");
        g_texdump_pending = 0;
      }
      return;
    }
    g_texdump_pending = 0;
    if (g_fn.pool_invalidate)  // the CPU reads what the GPU wrote
      g_fn.pool_invalidate(&g_clean_pool, 0, static_cast<usize>(g_texdump_rows_bytes));
    g_texdump_ready.store(true, std::memory_order_release);  // written on the game's thread
    return;
  }
  const uptr want = g_texdump_want.load(std::memory_order_acquire);
  if (!want || g_texdump_ready.load(std::memory_order_acquire))
    return;
  g_texdump_want.store(0, std::memory_order_relaxed);
  if (!readable(want) || !clean_ready() || !clean_idle(0)) {
    platform::log_printf("texdump: %#lx: not now", static_cast<unsigned long>(want));
    return;
  }
  const auto* tex = reinterpret_cast<const NvnTexture*>(want);
  const int w = g_fn.tex_width(tex), h = g_fn.tex_height(tex), format = g_fn.tex_format(tex);
  if (w <= 0 || h <= 0 || w > 8192 || h > 8192) {
    platform::log_printf("texdump: %#lx: %dx%d isn't a texture's size", static_cast<unsigned long>(want), w, h);
    return;
  }
  // The format's pixel size when the format table has it; else the rows are as many as fit at the
  // largest pixel, so a format larger than asked can't copy past the pool's end.
  const usize known = nvn_format_bpp(format);
  const int bpp = known ? static_cast<int>(known) : g_texdump_bpp.load(std::memory_order_relaxed);
  const usize bound = known ? known : kTexdumpLargestPixel;
  int rows = static_cast<int>(kCleanMaxBytes / (static_cast<usize>(w) * bound));
  rows = std::min(rows, h);
  const NvnAddr addr = g_fn.pool.address(&g_clean_pool);
  const NvnRegion part{0, 0, 0, w, rows, 1};
  g_clean_valid = false;  // the kept picture's memory holds the rows now
  g_fn.cmd_add_command(&g_clean_cmd, &g_clean_pool, static_cast<isize>(kCleanMaxBytes), kPage);
  g_fn.cmd_add_control(&g_clean_cmd, g_clean_control.data(), g_clean_control.size());
  g_fn.cmd_begin(&g_clean_cmd);
  g_fn.cmd_copy_to_buffer(&g_clean_cmd, const_cast<NvnTexture*>(tex), nullptr, &part, addr, 0);
  const NvnHandle handle = g_fn.cmd_end(&g_clean_cmd);
  g_fn.queue_submit(queue, 1, &handle);
  g_fn.queue_fence(queue, &g_clean_sync, kNvnSyncAllGpuComplete, 0);
  g_clean_sync_used = true;
  g_texdump_head = {w, h, format, rows};
  g_texdump_rows_bytes = w * rows * bpp;
  g_texdump_px = bpp;
  g_texdump_px_known = known != 0;
  g_texdump_pending = 1;
}

// hook_present (locked): keeps the game's picture before the overlay goes on it.
void keep_clean_copy(NvnQueue* queue, int index) noexcept {
  if (!g_clean_wanted || !g_clean_pool_made || index < 0 || index >= g_swapchain_count)
    return;
  NvnTexture* tex = g_swapchain[static_cast<usize>(index)];
  g_clean_valid = false;
  if (g_texdump_pending || g_texdump_ready.load(std::memory_order_acquire))
    return;  // its memory holds a texture's rows until they're written out
  if (!clean_target_matches(g_fn.tex_width(tex), g_fn.tex_height(tex), g_fn.tex_format(tex)))
    return;
  if (!clean_idle(kSlotWaitNs))
    return;
  clean_copy(queue, tex, true);
  g_clean_valid = true;
}

void hook_present(NvnQueue* queue, NvnWindow* window, int index) {
  lock_present();
  g_presents.fetch_add(1u, std::memory_order_relaxed);
  g_present_queue = queue;
  g_present_window = window;
  scene_depth_present(g_real_getproc, g_device, queue);
  if (const auto* th = g_trace_hooks.load(std::memory_order_acquire); th && th->on_present)
    th->on_present(index >= 0 && index < g_swapchain_count ? g_swapchain[static_cast<usize>(index)] : nullptr);
  keep_clean_copy(queue, index);  // the game's picture before ours goes on it
  texdump_present(queue);         // after it: a texture's rows replace the kept picture in its memory
  draw_overlay(queue, window, index);
  unlock_present();
  g_real_present(queue, window, index);
}

void hook_set_textures(void* builder, int count, NvnTexture* const* textures) {
  g_swapchain_count = 0;  // none usable while the list is being rewritten
  const int n = std::min(count, static_cast<int>(kMaxTextures));
  for (int i = 0; i < n; ++i)
    g_swapchain[static_cast<usize>(i)] = textures[i];
  g_swapchain_count = n;
  g_real_set_textures(builder, count, textures);
}

bool hook_device_init(NvnDevice* dev, const void* builder) {
  const bool ok = g_real_device_init(dev, builder);
  if (ok)
    g_device = dev;
  return ok;
}

void hook_set_texture_pool(NvnCommandBuffer* cmd, const void* pool) {
  g_game_texture_pool.store(pool, std::memory_order_relaxed);
  g_real_set_texture_pool(cmd, pool);
}

void hook_set_sampler_pool(NvnCommandBuffer* cmd, const void* pool) {
  g_game_sampler_pool.store(pool, std::memory_order_relaxed);
  g_real_set_sampler_pool(cmd, pool);
}

void* hook_getproc(NvnDevice* dev, const char* name);

// Stores the real proc in `Real` and returns `Hook` to hand the game in its place.
template <auto& Real, auto Hook>
void* install_proc(void* proc) noexcept {
  Real = reinterpret_cast<std::remove_reference_t<decltype(Real)>>(proc);
  return reinterpret_cast<void*>(Hook);
}

struct ProcHook {
  std::string_view name;
  void* (*install)(void*) noexcept;
};

constexpr std::array<ProcHook, 6> kProcHooks = {{
    {"nvnDeviceGetProcAddress", &install_proc<g_real_getproc, &hook_getproc>},
    {"nvnQueuePresentTexture", &install_proc<g_real_present, &hook_present>},
    {"nvnWindowBuilderSetTextures", &install_proc<g_real_set_textures, &hook_set_textures>},
    {"nvnDeviceInitialize", &install_proc<g_real_device_init, &hook_device_init>},
    {"nvnCommandBufferSetTexturePool", &install_proc<g_real_set_texture_pool, &hook_set_texture_pool>},
    {"nvnCommandBufferSetSamplerPool", &install_proc<g_real_set_sampler_pool, &hook_set_sampler_pool>},
}};

constexpr std::array<ProcHook, 3> kTraceProcHooks = {{
    {"nvnCommandBufferSetRenderTargets", &install_proc<g_real_set_rt, &hook_set_rt>},
    {"nvnCommandBufferEndRecording", &install_proc<g_real_end_rec, &hook_end_rec>},
    {"nvnQueueSubmitCommands", &install_proc<g_real_submit, &hook_submit>},
}};

// Swaps in our version of a function the game looks up.
void* wrap_proc(const char* name, void* proc) noexcept {
  if (!proc || !name)
    return proc;
  const std::string_view sv(name);
  if (void* depth_proc = scene_depth_wrap(sv, proc))
    return depth_proc;
  for (const auto& [proc_name, install] : kProcHooks) {
    if (sv == proc_name)
      return install(proc);
  }
  if constexpr (kWrapGameCalls) {
    for (const auto& [proc_name, install] : kTraceProcHooks) {
      if (sv == proc_name)
        return install(proc);
    }
  }
  return proc;
}

void* hook_getproc(NvnDevice* dev, const char* name) {
  if (dev && !g_device)
    g_device = dev;
  return wrap_proc(name, g_real_getproc(dev, name));
}

void* hook_bootstrap(const char* name) {
  return wrap_proc(name, reinterpret_cast<BootstrapFn>(g_next_bootstrap)(name));
}

}  // namespace

const char* nvn_hook_game(uptr main_base) noexcept {
  return platform::got_hook(main_base, "nvnBootstrapLoader",
                            reinterpret_cast<void*>(&hook_bootstrap),
                            reinterpret_cast<void*>(&nvnBootstrapLoader), &g_next_bootstrap);
}

void nvn_set_trace_hooks(const NvnTraceHooks* hooks) noexcept {
  g_trace_hooks.store(hooks, std::memory_order_release);
}

void nvn_request_texdump(uptr texture, int bpp) noexcept {
  g_texdump_bpp.store(bpp > 0 && bpp <= 16 ? bpp : 8, std::memory_order_relaxed);
  g_texdump_want.store(texture, std::memory_order_release);
}

void nvn_texdump_write() noexcept {
  if (!g_texdump_ready.load(std::memory_order_acquire))
    return;
  const auto head = g_texdump_head;
  auto& fs = platform::sd_fs();
  constexpr auto kPath = platform::sd_path<"dump/texture.bin">();
  (void)platform::ensure_dir_path(fs, platform::sd_path<"dump">());
  (void)fs.delete_file(kPath);
  auto file = fs.create_file(kPath, 0).has_value()
                  ? fs.open_scoped_file(kPath, platform::OpenMode::Write | platform::OpenMode::AllowAppend)
                  : Err(platform::FsError::IoError);
  if (file.has_value()) {
    (void)file->write_at(0, {reinterpret_cast<const u8*>(head.data()), sizeof(head)});
    (void)file->write_at(static_cast<i64>(sizeof(head)),
                         {g_clean_storage.data(), static_cast<usize>(g_texdump_rows_bytes)});
    platform::log_printf("texdump: %dx%d format %#x, %d rows of %d bytes a pixel%s", head[0], head[1],
                         head[2], head[3], g_texdump_px,
                         g_texdump_px_known ? " (the format's)"
                                            : " (as asked: format not known, rows as for 16)");
  }
  g_texdump_ready.store(false, std::memory_order_release);
}

bool nvn_texture_info(uptr texture, int& width, int& height, int& format) noexcept {
  if (!texture || !g_fn.tex_width || !g_fn.tex_height || !g_fn.tex_format || !readable(texture))
    return false;
  const auto* t = reinterpret_cast<const NvnTexture*>(texture);
  width = g_fn.tex_width(t);
  height = g_fn.tex_height(t);
  format = g_fn.tex_format(t);
  return true;
}

void nvn_freeze(bool paused) noexcept {
  if (paused == g_frozen)
    return;
  g_frozen = paused;  // a pause whose memory couldn't be had isn't asked again
  if (g_held_state == HeldState::Failed)
    return;
  lock_present();
  g_clean_valid = false;
  g_clean_wanted = paused && clean_ready();
  unlock_present();
}

bool nvn_present_held() noexcept {
  if (!g_clean_valid)
    return false;
  lock_present();
  NvnQueue* queue = g_present_queue;
  NvnWindow* window = g_present_window;
  if (!g_clean_valid || !queue || !window || !clean_idle(kSlotWaitNs)) {
    unlock_present();
    return false;
  }
  int index = -1;
  if (g_window_acquire(window, &g_acquire_sync, &index) != 0) {
    unlock_present();
    return false;
  }
  // Taken: from here it's always presented, or the game would find one texture fewer.
  g_queue_wait_sync(queue, &g_acquire_sync);
  if (index >= 0 && index < g_swapchain_count) {
    NvnTexture* tex = g_swapchain[static_cast<usize>(index)];
    if (clean_target_matches(g_fn.tex_width(tex), g_fn.tex_height(tex), g_fn.tex_format(tex)))
      clean_copy(queue, tex, false);
    g_presenting_held = true;
    draw_overlay(queue, window, index);
    g_presenting_held = false;
  }
  unlock_present();
  g_real_present(queue, window, index);
  ++g_held_presents;
  return true;
}

u32 nvn_presents() noexcept { return g_presents.load(std::memory_order_relaxed); }

u32 nvn_held_presents() noexcept { return g_held_presents; }

void nvn_set_hud_test(uptr target, uptr cmd, int bind) noexcept {
  g_hud_test_bind.store(target ? bind : 0, std::memory_order_relaxed);
  g_hud_test_cmd.store(cmd, std::memory_order_relaxed);
  g_hud_test_target.store(bind > 0 ? target : 0, std::memory_order_relaxed);
}

usize nvn_hud_binds(std::span<uptr> cmds, std::span<int> runs) noexcept {
  runs_lock();
  usize n = 0;
  for (; n < g_runs.size() && n < cmds.size() && n < runs.size(); ++n) {
    cmds[n] = g_runs[n].cmd;
    runs[n] = g_runs[n].run;
  }
  runs_unlock();
  return n;
}

void nvn_hud_bind_log(StringSink& out) noexcept {
  const uptr picture = reinterpret_cast<uptr>(g_hud_picture.load(std::memory_order_relaxed));
  const u32 presents = g_presents.load(std::memory_order_relaxed);
  out.cat("the HUD's picture ");
  if (picture)
    out.cat("0x", Hex{picture, 0, false});
  else
    out.push_back('0');
  out.cat("; world called 0 times, last at 0 (now ", presents, ")\ncalls   ");
  for (usize i = 0; i < kPresentHist; ++i)
    out.push_back('0');
  out.cat("\npresent ");
  for (usize i = 0; i < kPresentHist; ++i)
    out.push_back(g_present_hist[(presents + 1 + i) % kPresentHist] ? 'P' : '.');
  out.cat("\nready   ");
  for (usize i = 0; i < kPresentHist; ++i)
    out.push_back('0');
  out.cat("\nruns");
  runs_lock();
  for (usize i = 1; i < kRunHist; ++i) {
    out.cat(' ', i, ':', g_run_hist[i]);
  }
  runs_unlock();
  out.push_back('\n');
}

}  // namespace gz::render
