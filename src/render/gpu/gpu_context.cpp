#include "render/gpu/gpu_context.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <optional>
#include <utility>

#include "core/alloc.hpp"
#include "platform/libc_imports.hpp"
#include "platform/log.hpp"
#include "render/gpu/gpu_state.hpp"
#include "render/scene_depth.hpp"
#include "render/ui_shader.hpp"

namespace gz::render {

using namespace gz::render::gpu;
using namespace gz::render::gpu::detail;
using namespace gz::render::theme;  // the UI palette

namespace {

bool load_procs(NvnDevice* dev, NvnGetProcFn get_proc) noexcept {
  bool ok = g.pool.load(dev, get_proc);
#define X(n, str, ret, args) ok = ok && (g.n = reinterpret_cast<decltype(g.n)>(get_proc(dev, str)));
  GPU_NVN_REQUIRED(X)
#undef X
  if (ok) {
#define X(n, str, ret, args) g.n = reinterpret_cast<decltype(g.n)>(get_proc(dev, str));
    GPU_NVN_OPTIONAL(X)
#undef X
    g_depth_usable = true;
#define X(n, str, ret, args) \
  g_depth_usable = (g.n = reinterpret_cast<decltype(g.n)>(get_proc(dev, str))) && g_depth_usable;
    GPU_NVN_DEPTH(X)
#undef X
  }
  return ok;
}

int dev_info(int key, int fallback) noexcept {
  int val = fallback;
  if (g.device_get_int)
    g.device_get_int(g_dev, key, &val);
  return val > 0 ? val : fallback;
}

void init_tex_builder(NvnObj& tb, int fmt, int w, int h, int s0, int s1, int s2,
                      int s3) noexcept {
  g.tb_device(&tb, g_dev);
  g.tb_defaults(&tb);
  g.tb_target(&tb, kTarget2D);
  g.tb_format(&tb, fmt);
  g.tb_size(&tb, w, h);
  g.tb_levels(&tb, 1);
  g.tb_flags(&tb, 0);
  g.tb_swizzle(&tb, s0, s1, s2, s3);
}

bool make_pool(NvnMemoryPool* pool, void* mem, usize size, int flags) noexcept {
  return g.pool.make_pool(g_dev, pool, mem, size, flags);
}


void write_element(u8* dst, const Quad& q) noexcept {
  std::array<f32, kElementWords> e{};
  e[0] = q.custom_xform ? q.m00 : 1.0f;
  e[1] = q.custom_xform ? q.m01 : 0.0f;
  e[2] = q.m02;
  e[3] = q.x;
  e[4] = q.custom_xform ? q.m10 : 0.0f;
  e[5] = q.custom_xform ? q.m11 : 1.0f;
  e[6] = q.m12;
  e[7] = q.y;
  e[8] = q.m20;
  e[9] = q.m21;
  e[10] = q.m22;
  e[11] = q.z;
  for (int i = 0; i < 4; ++i) {
    e[12 + 4 * i] = q.c[i].r;
    e[13 + 4 * i] = q.c[i].g;
    e[14 + 4 * i] = q.c[i].b;
    e[15 + 4 * i] = q.c[i].a;
  }
  e[28] = q.w;
  e[29] = q.h;
  if (q.textured) {
    e[32] = q.u0; e[33] = q.v0;
    e[34] = q.u1; e[35] = q.v0;
    e[36] = q.u0; e[37] = q.v1;
    e[38] = q.u1; e[39] = q.v1;
  }
  e[40] = 1.0f;
  e[43] = 1.0f;
  std::memcpy(dst, e.data(), sizeof(e));
}

void ensure_ctrl_textures() noexcept {
  if (g_ctrl_init_tried || !g_ready || !g_dev)
    return;
  const SharedPicBatch* batch = game_image_shared_batch();
  if (!batch || !batch->ready || !batch->mem || batch->size == 0)
    return;
  g_ctrl_init_tried = true;
  if (!g.tb_packaged_layout || !g.pool_flush) {
    platform::log_raw("gpu_ui: NVN missing packaged layout/flush procs; controller pictures disabled");
    return;
  }
  if (!make_pool(&g_ctrl_pool, batch->mem, batch->size, kPoolCpuCached | kPoolGpuCached)) {
    platform::log_raw("gpu_ui: failed to create memory pool for controller pictures");
    return;
  }
  g.pool_flush(&g_ctrl_pool, 0, batch->size);
  int made = 0;
  for (usize i = 0; i < kSharedPics; ++i) {
    const auto& im = batch->pics[i];
    if (im.size == 0)
      continue;
    NvnObj tb{};
    init_tex_builder(tb, im.format, im.width, im.height, im.swizzle[0], im.swizzle[1],
                     im.swizzle[2], im.swizzle[3]);
    g.tb_packaged_layout(&tb, im.layout.data());
    g.tb_storage(&tb, &g_ctrl_pool, static_cast<isize>(im.offset));
    if (g.tb_storage_size(&tb) > im.size || !g.texture_init(&g_ctrl_tex[i], &tb)) {
      platform::log_raw("gpu_ui: failed to init a game picture's texture");
      continue;
    }
    const int id = g_our_tex_id + pic_tex_slot(i);
    g.texture_pool_register(&g_texture_pool, id, &g_ctrl_tex[i], nullptr);
    g_ctrl_handle[i] = g.texture_handle(g_dev, id, g_our_smp_id);
    g_ctrl_ok[i] = true;
    g_descriptors_dirty = true;
    ++made;
  }
  if (made > 0)
    platform::log_printf("gpu_ui: %d of the game's pictures registered in NVN", made);
}

}  // namespace

namespace {

// Shader code pool + NVN programs.
bool init_shader_programs(NvnDevice* device, const UiShaderProgram* p_solid,
                          const UiShaderProgram* p_tex) noexcept {
  const std::array<const UiShaderProgram*, 2> progs = {p_solid, p_tex};
  std::array<std::array<usize, 2>, 2> code_off{};
  usize code_total = 0;
  for (int i = 0; i < 2; ++i) {
    code_total = round_up(code_total, kCodeAlign);
    code_off[i][0] = code_total;
    code_total += progs[i]->vertex.code_size;
    code_total = round_up(code_total, kCodeAlign);
    code_off[i][1] = code_total;
    code_total += progs[i]->fragment.code_size;
  }
  code_total = round_up(code_total + kCodePadding, kPage);
  g_code_mem = GameBuf::alloc(code_total, kPage);
  if (!g_code_mem || !make_pool(&g_code_pool, g_code_mem.data(), code_total,
                                (NvnPoolFlag::CpuUncached | NvnPoolFlag::GpuCached |
                                 NvnPoolFlag::ShaderCode)
                                    .raw())) {
    g_failed = true;
    platform::log_raw("gpu_ui: failed to create shader code pool");
    return false;
  }
  const NvnAddr code_gpu = g.pool.address(&g_code_pool);
  for (int i = 0; i < 2; ++i) {
    std::memcpy(g_code_mem.data() + code_off[i][0], progs[i]->vertex.code,
                progs[i]->vertex.code_size);
    std::memcpy(g_code_mem.data() + code_off[i][1], progs[i]->fragment.code,
                progs[i]->fragment.code_size);
    const std::array<ShaderData, 2> sd = {{
        {code_gpu + code_off[i][0], progs[i]->vertex.control},
        {code_gpu + code_off[i][1], progs[i]->fragment.control},
    }};
    if (!g.program_init(&g_programs[i], device) || !g.program_set_shaders(&g_programs[i], 2, sd.data())) {
      g_failed = true;
      platform::log_raw("gpu_ui: nvnProgramSetShaders failed");
      return false;
    }
  }
  return true;
}

struct AtlasInit {
  NvnObj tb{};
  NvnObj icon_tb{};
  int tex_id = 0;
  int smp_id = 0;
};

// Atlas texture builders, unified GPU data pool layout and initial contents.
bool init_data_pool(AtlasInit& ai) noexcept {
  // 2. Atlas texture builders to measure size/alignment (RG8 glyph atlas + RGBA8 icon atlas).
  init_tex_builder(ai.tb, kFmtRg8, kAtlasW, kAtlasH, kSwizzleR, kSwizzleR, kSwizzleR, kSwizzleG);
  const usize atlas_size = g.tb_storage_size(&ai.tb);
  const usize atlas_align = g.tb_storage_align(&ai.tb);

  init_tex_builder(ai.icon_tb, kFmtRgba8, kIconAtlasW, kIconAtlasH, kSwizzleR, kSwizzleG, kSwizzleB,
                   kSwizzleA);
  const usize icon_atlas_size = g.tb_storage_size(&ai.icon_tb);
  const usize icon_atlas_align = g.tb_storage_align(&ai.icon_tb);

  // 3. Layout unified GPU data pool.
  usize at = 0;
  g_off_vertices = at; at += kUniformSize;
  g_off_shadow = at; at += kUniformSize;
  g_off_material = at; at += kUniformSize;
  g_off_view = at; at += kSlots * kUniformSize;
  g_off_world = at; at += kSlots * kUniformSize;
  g_off_mask = at; at += kUniformSize;
  g_off_materials = at; at += kSlots * kMaxMaterials * kUniformSize;
  at = round_up(at, kPage);
  const usize tex_desc = static_cast<usize>(dev_info(kInfoTexDescSize, 32));
  const usize smp_desc = static_cast<usize>(dev_info(kInfoSmpDescSize, 32));
  ai.tex_id = dev_info(kInfoReservedTex, 256);
  ai.smp_id = dev_info(kInfoReservedSmp, 256);
  g_off_textures = at; at += static_cast<usize>(kPoolEntries) * tex_desc;
  at = round_up(at, kPage);
  g_off_samplers = at; at += static_cast<usize>(kPoolEntries) * smp_desc;
  at = round_up(at, kPage);
  g_off_elements = at; at += kSlots * kMaxQuads * kElementSize;
  g_off_staging = at; at += kAtlasStride * static_cast<usize>(kAtlasH);
  g_off_icon_staging = at; at += kSlots * static_cast<usize>(kIconSizePx * kIconSizePx * 4);
  at = round_up(at, std::max(kPage, atlas_align));
  g_off_atlas = at; at += atlas_size;
  at = round_up(at, std::max(kPage, icon_atlas_align));
  g_off_icon_atlas = at; at += icon_atlas_size;
  const usize data_size = round_up(at, kPage);

  g_data_mem = GameBuf::alloc(data_size, kPage);
  if (!g_data_mem ||
      !make_pool(&g_data_pool, g_data_mem.data(), data_size,
                 (NvnPoolFlag::CpuUncached | NvnPoolFlag::GpuCached).raw())) {
    g_failed = true;
    platform::log_raw("gpu_ui: failed to allocate GPU data pool");
    return false;
  }
  std::memset(g_data_mem.data(), 0, g_off_elements);
  std::memset(g_data_mem.data() + g_off_staging, 0, kAtlasStride * static_cast<usize>(kAtlasH));
  std::memset(g_data_mem.data() + g_off_icon_staging, 0,
              kSlots * static_cast<usize>(kIconSizePx * kIconSizePx * 4));
  g_data_gpu = g.pool.address(&g_data_pool);

  static constexpr std::array<f32, 8> kCorners = {0, 0, 1, 0, 0, 1, 1, 1};
  std::memcpy(g_data_mem.data() + g_off_vertices, kCorners.data(), sizeof(kCorners));
  std::array<f32, 16> mat = {1, 1, 1, 1, 0, 0, 0, 0, 1, 1};
  const u32 discard_clear = 0x2u;
  mat[10] = std::bit_cast<f32>(discard_clear);
  std::memcpy(g_data_mem.data() + g_off_material, mat.data(), sizeof(mat));
  // The Link mask (the layer, sampled as 1, 1, 1, R) to its opposite's alpha: discarded on him.
  std::array<f32, 16> mask = {0, 0, 0, -1, 1, 1, 1, 1, 1, 1};
  mask[10] = std::bit_cast<f32>(discard_clear);
  std::memcpy(g_data_mem.data() + g_off_mask, mask.data(), sizeof(mask));

  g.tb_storage(&ai.tb, &g_data_pool, static_cast<isize>(g_off_atlas));
  g.tb_storage(&ai.icon_tb, &g_data_pool, static_cast<isize>(g_off_icon_atlas));
  return true;
}

// Sampler, atlas textures, descriptor pools and texture handles.
bool init_textures(NvnDevice* device, AtlasInit& ai) noexcept {
  NvnObj sb{};
  g.sb_device(&sb, device);
  g.sb_defaults(&sb);
  g.sb_filter(&sb, kFilterLinear, kFilterLinear);
  g.sb_wrap(&sb, kWrapClampToEdge, kWrapClampToEdge, kWrapClampToEdge);

  if (!g.texture_init(&g_atlas, &ai.tb) || !g.texture_init(&g_icon_atlas, &ai.icon_tb) ||
      !g.sampler_init(&g_sampler, &sb) ||
      !g.texture_pool_init(&g_texture_pool, &g_data_pool, static_cast<isize>(g_off_textures),
                           kPoolEntries) ||
      !g.sampler_pool_init(&g_sampler_pool, &g_data_pool, static_cast<isize>(g_off_samplers),
                           kPoolEntries)) {
    g_failed = true;
    platform::log_raw("gpu_ui: failed to init atlas/sampler/descriptor pools");
    return false;
  }
  g_our_tex_id = ai.tex_id;
  g_our_smp_id = ai.smp_id;
  g.texture_pool_register(&g_texture_pool, ai.tex_id, &g_atlas, nullptr);
  g.texture_pool_register(&g_texture_pool, ai.tex_id + 1, &g_icon_atlas, nullptr);
  g.sampler_pool_register(&g_sampler_pool, ai.smp_id, &g_sampler);
  g_atlas_handle = g.texture_handle(device, ai.tex_id, ai.smp_id);
  g_icon_handle = g.texture_handle(device, ai.tex_id + 1, ai.smp_id);
  return true;
}

// 4. Static pipeline states.
void init_pipeline_states() noexcept {
  g.blend_defaults(&g_blend);
  g.blend_target(&g_blend, 0);
  g.blend_func(&g_blend, kBlendSrcAlpha, kBlendOneMinusSrcAlpha, kBlendSrcAlpha,
               kBlendOneMinusSrcAlpha);
  g.blend_equation(&g_blend, kBlendAdd, kBlendAdd);

  g.colour_defaults(&g_colour);
  g.colour_blend_enable(&g_colour, 0, true);
  g.channel_defaults(&g_channels);
  g.multisample_defaults(&g_multisample);
  g.polygon_defaults(&g_polygon);
  g.polygon_cull(&g_polygon, kFaceNone);
  g.depth_defaults(&g_depth);
  g.depth_test(&g_depth, false);
  g.depth_write(&g_depth, false);
  if (g_depth_usable) {
    const std::array<NvnObj*, 3> states = {&g_depth_tested, &g_depth_beyond, &g_depth_far};
    static constexpr std::array<int, 3> kFuncs = {kDepthFuncLequal, kDepthFuncLess, kDepthFuncAlways};
    for (int i = 0; i < 3; ++i) {
      g.depth_defaults(states[i]);
      g.depth_test(states[i], true);
      g.depth_write(states[i], i == 2);
      g.depth_func(states[i], kFuncs[i]);
    }
  }

  for (NvnVertexAttribState& attrib : g_attribs) {
    g.attrib_defaults(&attrib);
    g.attrib_format(&attrib, kFmtRg32f, 0);
    g.attrib_stream(&attrib, 0);
  }
  g.stream_defaults(&g_streams[0]);
  g.stream_stride(&g_streams[0], 8);
}

}  // namespace

bool gpu_ui_init(NvnDevice* device, NvnGetProcFn get_proc) noexcept {
  if (g_ready)
    return true;
  if (g_failed || !device || !get_proc)
    return false;

  const auto* p_solid = ui_shader_program(UiProgram::Solid);
  const auto* p_tex = ui_shader_program(UiProgram::Texture);
  if (!p_solid || !p_tex || !game_font_ready())
    return false;

  g_dev = device;
  if (!load_procs(device, get_proc)) {
    g_failed = true;
    platform::log_raw("gpu_ui: missing NVN procs");
    return false;
  }

  AtlasInit ai;
  if (!init_shader_programs(device, p_solid, p_tex) || !init_data_pool(ai) ||
      !init_textures(device, ai))
    return false;
  init_pipeline_states();

  g_ready = true;
  platform::log_raw("gpu_ui: NVN MergeShader + ClarimoUDPE Native UI ready");
  return true;
}

bool gpu_ui_ready() noexcept { return g_ready; }

bool gpu_ui_can_init() noexcept {
  return !g_ready && !g_failed && ui_shader_program(UiProgram::Solid) && ui_shader_program(UiProgram::Texture) &&
         game_font_ready();
}

bool gpu_ui_fading() noexcept { return g_ready && gpu::guide_fading(); }

bool gpu_ui_atlas_resetting() noexcept { return g_ready && g_atlas_full; }

namespace {

// The depth layer at w x h: an R8 render target, sampled as 1, 1, 1, R.
bool make_layer(i32 w, i32 h) noexcept {
  NvnObj tb{};
  g.tb_device(&tb, g_dev);
  g.tb_defaults(&tb);
  g.tb_target(&tb, kTarget2D);
  g.tb_format(&tb, kFmtR8);
  g.tb_size(&tb, w, h);
  g.tb_levels(&tb, 1);
  g.tb_flags(&tb, kTextureCompressible);
  const usize align = std::max(g.tb_storage_align(&tb), kPage);
  const usize size = round_up(g.tb_storage_size(&tb), align);
  g_layer_mem = GameBuf::alloc(size, align);
  if (!g_layer_mem ||
      !make_pool(&g_layer_pool, g_layer_mem.data(), size,
                 (NvnPoolFlag::CpuNoAccess | NvnPoolFlag::GpuCached | NvnPoolFlag::Compressible)
                     .raw())) {
    platform::log_printf("gpu_ui: no memory for the depth layer (%u KiB)",
                         static_cast<unsigned>(size / 1024));
    return false;
  }
  g.tb_storage(&tb, &g_layer_pool, 0);
  if (!g.texture_init(&g_layer, &tb)) {
    platform::log_raw("gpu_ui: depth layer texture failed to initialise");
    return false;
  }
  const int id = g_our_tex_id + kTexSlotLayer;
  g.view_defaults(&g_layer_view);
  g.view_swizzle(&g_layer_view, kSwizzleOne, kSwizzleOne, kSwizzleOne, kSwizzleR);
  g.texture_pool_register(&g_texture_pool, id, &g_layer, &g_layer_view);
  g_layer_handle = g.texture_handle(g_dev, id, g_our_smp_id);
  g_descriptors_dirty = true;
  g_layer_w = w;
  g_layer_h = h;
  platform::log_printf("gpu_ui: depth layer %dx%d (%u KiB)", w, h,
                       static_cast<unsigned>(size / 1024));
  return true;
}

// Whether the overlay has lines or faces to hide behind the scenery or behind Link.
bool overlay_needs_depth(const Overlay3DList& ov) noexcept {
  if (!ov.has_camera)
    return false;
  const bool link = ov.link_box.has_value();
  for (const auto& ln : ov.lines)
    if (ln.depth_test || link)
      return true;
  for (const auto& tr : ov.tris)
    if (tr.depth_test || link)
      return true;
  return false;
}

// Sets this frame's scene depth from scene_depth_lines, making the layer on first use.
void begin_frame_depth(const Overlay3DList& ov, i32 tex_w, i32 tex_h) noexcept {
  g_frame_depth = nullptr;
  g_frame_depth_clear = false;
  g_frame_link.reset();
  g_n_layer_colours = 0;
  if (!g_depth_usable || g_layer_failed || !overlay_needs_depth(ov))
    return;
  const auto lines = scene_depth_lines(tex_w, tex_h);
  if (!lines.has_value() || !lines->texture)
    return;
  if (!g_layer_mem && !make_layer(lines->w, lines->h)) {
    g_layer_failed = true;
    scene_depth_lines_give_up();
    return;
  }
  if (lines->w != g_layer_w || lines->h != g_layer_h)
    return;
  g_frame_depth = lines->texture;
  g_frame_depth_clear = lines->prime;
  g_frame_link = ov.link_box;
}

// Emits all HUD/menu/overlay quads into g_quads; false if there is nothing to draw.
bool emit_ui_quads(const UiFrame& frame, const Overlay3DList& ov, i32 tex_w,
                   i32 tex_h) noexcept {
  const bool has_3d = ov.has_camera && (!ov.lines.empty() || !ov.tris.empty() ||
                                        !ov.bars.empty() || !ov.labels.empty());
  const bool has_ui = frame.menu.visible || frame.watches.visible ||
                      frame.input_display.visible || frame.guide.visible ||
                      frame.log_notices.count > 0 || frame.splash.visible ||
                      frame.pause_icon.visible || frame.quick_pick.visible ||
                      gpu::guide_fading();
  const f32 fp_px = gpu::compute_fp_px(frame.scale_units, tex_h);
  set_menu_rows_fit(gpu::menu_rows_for(tex_h, fp_px, frame.menu.menu_position));  // the menu's rows, for the game thread
  if (!has_3d)
    scene_depth_ask_bars({});  // no bars: scene depth stops looking for the last ones
  if (!has_ui && !has_3d)
    return false;

  g_n_quads = 0;
  g_mappings.clear();
  begin_frame_depth(ov, tex_w, tex_h);
  const f32 band_op = std::clamp(frame.opacity, 0.0f, 1.0f);

  const bool panels = frame.menu.visible || frame.watches.visible ||
                      frame.input_display.visible || frame.log_notices.count > 0 ||
                      frame.splash.visible || frame.guide.visible;
  gpu::emit_overlay3d_gpu(ov, tex_w, tex_h, panels, frame.pause_icon.visible);
  gpu::emit_pause_icon_gpu(frame.pause_icon, tex_w, tex_h);
  const f32 watches_top = gpu::emit_hud_widgets_gpu(frame, tex_w, tex_h, fp_px, band_op);
  gpu::emit_hud_overlays_gpu(frame, watches_top, tex_w, tex_h, fp_px);
  gpu::emit_menu_panel_gpu(frame.menu, tex_w, tex_h);
  gpu::emit_quick_pick_gpu(frame.quick_pick, tex_w, tex_h, fp_px);  // last: over everything else
  static constinit bool warned = false;
  if (g_n_quads >= kFrameQuads && !warned) {
    platform::log_printf("gpu drawing: more than %d quads in a frame; the rest left out", static_cast<int>(kFrameQuads));
    warned = true;
  }
  return g_n_quads != 0 || g_frame_depth_clear;
}

// Upload any newly rasterized glyph rows to the GPU atlas.
void upload_dirty_glyphs(NvnCommandBuffer* cmd) noexcept {
  if (g_dirty_y0 < g_dirty_y1) {
    const i32 dh = g_dirty_y1 - g_dirty_y0;
    if (g.cmd_copy_stride)
      g.cmd_copy_stride(cmd, 0);
    const NvnRegion reg{0, g_dirty_y0, 0, kAtlasW, dh, 1};
    const NvnAddr src = g_data_gpu + g_off_staging +
                        static_cast<usize>(g_dirty_y0) * kAtlasStride;
    g.cmd_copy_to_texture(cmd, src, &g_atlas, nullptr, &reg, 0);
    g.cmd_barrier(cmd, (NvnBarrierBit::OrderPrimitives | NvnBarrierBit::OrderFragments |
                        NvnBarrierBit::InvalidateTexture)
                           .raw());
    g_dirty_y0 = kAtlasH;
    g_dirty_y1 = 0;
  }

}

// Upload at most 1 newly decoded kIconSizePx-square RGBA8 game icon per present frame, from the render slot's own
// staging place: the slot's fence is waited before it is used again, so the GPU has copied it by then.
void upload_one_icon(NvnCommandBuffer* cmd, usize slot) noexcept {
  const u32 cur_icon_ver = game_image_atlas_version();
  if (cur_icon_ver != g_last_icon_ver) {
    bool uploaded_one = false;
    for (usize i = 0; i < kGamePicCount; ++i) {
      const auto pic = static_cast<GamePic>(i);
      const i32 islot = game_image_icon_slot(pic);
      if (islot < 0 || islot >= kIconAtlasSlots || g_icon_uploaded[static_cast<usize>(islot)])
        continue;
      const u8* px = game_image_icon_rgba(pic);
      if (!px)
        continue;
      constexpr usize kIconBytes = static_cast<usize>(kIconSizePx * kIconSizePx * 4);
      const usize staging = g_off_icon_staging + slot * kIconBytes;
      std::memcpy(g_data_mem.data() + staging, px, kIconBytes);
      if (g.cmd_copy_stride)
        g.cmd_copy_stride(cmd, 0);
      const NvnRegion reg{(islot % kIconAtlasCols) * kIconSizePx,
                          (islot / kIconAtlasCols) * kIconSizePx, 0, kIconSizePx, kIconSizePx, 1};
      g.cmd_copy_to_texture(cmd, g_data_gpu + staging, &g_icon_atlas, nullptr, &reg, 0);
      g.cmd_barrier(cmd, (NvnBarrierBit::OrderPrimitives | NvnBarrierBit::OrderFragments |
                          NvnBarrierBit::InvalidateTexture)
                             .raw());
      g_icon_uploaded[static_cast<usize>(islot)] = true;
      uploaded_one = true;
      break;
    }
    if (!uploaded_one)
      g_last_icon_ver = cur_icon_ver;
  }

}

struct DrawState {
  int prog = -1;
  int tex = 0;
  int material = 0;     // -1 the Link mask, 0 the plain material, else 1 + a mapping
  usize materials = 0;  // where this frame's mappings are in the data pool
};

// Binds the pipeline state, the pixel view and the glyph atlas shared by every pass.
void bind_frame(NvnCommandBuffer* cmd, usize view_at) noexcept {
  g.cmd_blend(cmd, &g_blend);
  g.cmd_colour(cmd, &g_colour);
  g.cmd_channels(cmd, &g_channels);
  g.cmd_multisample(cmd, &g_multisample);
  g.cmd_polygon(cmd, &g_polygon);
  g.cmd_depth(cmd, &g_depth);
  g.cmd_attribs(cmd, 2, g_attribs.data());
  g.cmd_streams(cmd, 1, g_streams.data());
  g.cmd_vertex_buffer(cmd, 0, g_data_gpu + g_off_vertices, 32);
  g.cmd_uniform(cmd, kStageVertex, 1, g_data_gpu + view_at, kUniformSize);
  g.cmd_uniform(cmd, kStageVertex, 2, g_data_gpu + g_off_shadow, 64);
  g.cmd_uniform(cmd, kStageFragment, 4, g_data_gpu + g_off_material, 64);
  g.cmd_texture_pool(cmd, &g_texture_pool);
  g.cmd_sampler_pool(cmd, &g_sampler_pool);
  g.cmd_texture(cmd, kStageFragment, 8, g_atlas_handle);
}

// Draws `q` from its element at `elem_at`; false when command memory runs short.
bool draw_quad(NvnCommandBuffer* cmd, const Quad& q, usize elem_at, DrawState& st) noexcept {
  if (g.cmd_free && g.cmd_free(cmd) < kCmdReserve) {
    static constinit bool warned = false;
    if (!warned)
      platform::log_printf("gpu drawing: out of command memory in a frame of %u quads; the rest left out",
                           static_cast<unsigned>(g_n_quads));
    warned = true;
    return false;
  }
  const int want_prog = q.textured ? 1 : 0;
  if (want_prog != st.prog) {
    g.cmd_program(cmd, &g_programs[want_prog], kStagesGraphics);
    st.prog = want_prog;
  }
  const int material = q.mask ? -1 : static_cast<int>(q.material);
  if (material != st.material) {
    st.material = material;
    const usize at = material < 0   ? g_off_mask
                     : material > 0 ? st.materials + static_cast<usize>(material - 1) * kUniformSize
                                    : g_off_material;
    g.cmd_uniform(cmd, kStageFragment, 4, g_data_gpu + at, 64);
  }
  if (q.textured && static_cast<int>(q.tex_slot) != st.tex) {
    st.tex = static_cast<int>(q.tex_slot);
    NvnHandle h = g_atlas_handle;
    if (st.tex == 1)
      h = g_icon_handle;
    else if (is_pic_tex_slot(st.tex))
      h = g_ctrl_handle[pic_of_tex_slot(st.tex)];
    else if (st.tex == kTexSlotLayer)
      h = g_layer_handle;
    g.cmd_texture(cmd, kStageFragment, 8, h);
  }
  g.cmd_storage(cmd, kStageVertex, 6, g_data_gpu + elem_at, kElementSize);
  g.cmd_draw(cmd, kPrimTriangleStrip, 0, q.triangle ? 3 : 4);
  return true;
}

struct LayerPass {
  NvnCommandBuffer* cmd;
  NvnTexture* target;
  i32 tex_w, tex_h;  // the visible area's size
  i32 vx, vy;        // its origin in the target, as the viewport counts it
  usize elems_base, view_at, world_at;
  bool clear_depth;
  bool after_composite;
};

// A quad over the whole picture sampling the layer.
Quad layer_quad(const LayerPass& pass, GpuColor c) noexcept {
  Quad q = make_quad(0.0f, 0.0f, static_cast<f32>(pass.tex_w), static_cast<f32>(pass.tex_h), c);
  const bool lower_left = g.device_origin && g.device_origin(g_dev) == kOriginLowerLeft;
  q.u0 = 0.0f;
  q.u1 = 1.0f;
  q.v0 = lower_left ? 1.0f : 0.0f;
  q.v1 = 1.0f - q.v0;
  q.textured = true;
  q.tex_slot = kTexSlotLayer;
  return q;
}

// Writes `q` to reserved element `index` and draws it.
void draw_reserved(const LayerPass& pass, const Quad& q, usize index, DrawState& st) noexcept {
  const usize at = pass.elems_base + index * kElementSize;
  write_element(g_data_mem.data() + at, q);
  draw_quad(pass.cmd, q, at, st);
}

// Puts translated quad `q` at a depth plane on the picture: depth = p[0] x + p[1] y + p[2], x and
// y 0..1.
void plane_z(Quad& q, const std::array<f32, 3>& p, f32 sw, f32 sh) noexcept {
  const f32 k = clip_z(1.0f) - clip_z(0.0f);
  q.m20 = k * p[0] / sw;
  q.m21 = k * p[1] / sh;
  q.z = k * (p[0] * q.x / sw + p[1] * q.y / sh + p[2]) + clip_z(0.0f);
}

// Binds the layer and the scene depth as targets, cleared to transparent.
void target_layer(LayerPass& pass) noexcept {
  static constexpr std::array<f32, 4> kClear = {0, 0, 0, 0};
  auto* layer_target = reinterpret_cast<NvnTexture*>(&g_layer);
  g.cmd_targets(pass.cmd, 1, &layer_target, nullptr, g_frame_depth, nullptr);
  g.cmd_viewport(pass.cmd, 0, 0, g_layer_w, g_layer_h);
  g.cmd_scissor(pass.cmd, 0, 0, g_layer_w, g_layer_h);
  g.cmd_depth_range(pass.cmd, 0.0f, 1.0f);
  g.cmd_clear_colour(pass.cmd, 0, kClear.data(), kClearAllChannels);
  if (pass.clear_depth) {
    g.cmd_clear_depth(pass.cmd, 1.0f, true, 0, 0);
    pass.clear_depth = false;
  }
}

// Makes the scene depth Link's alone. Into the layer, his mask: what of the depth is in his box
// (in its rectangle, between his front and back, above the ground); then the depth goes to the
// far plane wherever the mask isn't.
void draw_link_mask(LayerPass& pass) noexcept {
  NvnCommandBuffer* cmd = pass.cmd;
  const auto barrier_zcull = (NvnBarrierBit::OrderPrimitives | NvnBarrierBit::OrderFragments |
                              NvnBarrierBit::InvalidateZcull)
                                 .raw();
  g.cmd_barrier(cmd, barrier_zcull);
  target_layer(pass);
  bind_frame(cmd, pass.view_at);
  const f32 sw = static_cast<f32>(pass.tex_w);
  const f32 sh = static_cast<f32>(pass.tex_h);
  const OverlayLinkBox& box = *g_frame_link;
  const Quad rect = make_quad(box.x0 * sw, box.y0 * sh, (box.x1 - box.x0) * sw,
                              (box.y1 - box.y0) * sh, GpuColor{1.0f, 1.0f, 1.0f, 1.0f});
  Quad in_front = rect;
  Quad behind = rect;
  for (auto& c : behind.c)
    c = GpuColor{0.0f, 0.0f, 0.0f, 1.0f};
  Quad ground = behind;
  plane_z(in_front, box.front, sw, sh);
  plane_z(behind, box.back, sw, sh);
  plane_z(ground, box.ground, sw, sh);
  const usize base = kMaxQuads - kLayerColours - kMaskQuads;
  DrawState st{};
  g.cmd_depth(cmd, &g_depth_tested);
  draw_reserved(pass, in_front, base, st);
  g.cmd_depth(cmd, &g_depth_beyond);
  draw_reserved(pass, behind, base + 1, st);
  g.cmd_depth(cmd, &g_depth_tested);
  draw_reserved(pass, ground, base + 2, st);
  g.cmd_barrier(cmd, (NvnBarrierBit::OrderPrimitives | NvnBarrierBit::OrderFragments |
                      NvnBarrierBit::InvalidateTexture)
                         .raw());

  g.cmd_targets(cmd, 0, nullptr, nullptr, g_frame_depth, nullptr);
  g.cmd_viewport(cmd, 0, 0, g_layer_w, g_layer_h);
  g.cmd_scissor(cmd, 0, 0, g_layer_w, g_layer_h);
  Quad far = layer_quad(pass, GpuColor{1.0f, 1.0f, 1.0f, 1.0f});
  far.mask = true;
  far.z = clip_z(1.0f);
  g.cmd_depth(cmd, &g_depth_far);
  draw_reserved(pass, far, base + 3, st);
  g.cmd_depth(cmd, &g_depth);
  g.cmd_uniform(cmd, kStageFragment, 4, g_data_gpu + g_off_material, 64);
  g.cmd_barrier(cmd, barrier_zcull);
  pass.after_composite = false;
}

// Colour k's layer: cleared, its depth-tested quads drawn into it against the depth as it is
// now, then laid over the picture in that colour.
void draw_layer_colour(LayerPass& pass, usize k) noexcept {
  NvnCommandBuffer* cmd = pass.cmd;
  if (pass.after_composite)
    g.cmd_barrier(cmd, (NvnBarrierBit::OrderPrimitives | NvnBarrierBit::OrderFragments).raw());
  target_layer(pass);
  bind_frame(cmd, pass.view_at);
  g.cmd_depth(cmd, &g_depth_tested);
  DrawState st{};
  for (int world = 1; world >= 0; --world) {
    g.cmd_uniform(cmd, kStageVertex, 1, g_data_gpu + (world ? pass.world_at : pass.view_at),
                  kUniformSize);
    for (usize i = 0; i < g_n_quads; ++i) {
      const Quad& q = g_quads[i];
      if (q.depth_tested && q.layer == k && q.world == (world != 0) &&
          !draw_quad(cmd, q, pass.elems_base + i * kElementSize, st))
        break;
    }
  }
  g.cmd_depth(cmd, &g_depth);
  g.cmd_barrier(cmd, (NvnBarrierBit::OrderPrimitives | NvnBarrierBit::OrderFragments |
                      NvnBarrierBit::InvalidateTexture)
                         .raw());

  g.cmd_targets(cmd, 1, &pass.target, nullptr, nullptr, nullptr);
  g.cmd_viewport(cmd, pass.vx, pass.vy, pass.tex_w, pass.tex_h);
  g.cmd_scissor(cmd, pass.vx, pass.vy, pass.tex_w, pass.tex_h);
  GpuColor c = g_layer_colours[k];
  c.a = 1.0f;
  st = DrawState{-1, -1};
  draw_reserved(pass, layer_quad(pass, c), kMaxQuads - kLayerColours + k, st);
  pass.after_composite = true;
}

// Writes view/element data for the slot, draws the depth layers, then every other quad.
void record_quad_draws(NvnCommandBuffer* cmd, const GpuTarget& tgt, usize slot) noexcept {
  NvnTexture* target = tgt.tex;
  const i32 tex_w = tgt.area.w;
  const i32 tex_h = tgt.area.h;
  const bool lower_left = g.device_origin && g.device_origin(g_dev) == kOriginLowerLeft;
  const i32 vx = tgt.area.x;
  const i32 vy = lower_left ? tgt.tex_h - tgt.area.y - tgt.area.h : tgt.area.y;
  const f32 sw = static_cast<f32>(tex_w);
  const f32 sh = static_cast<f32>(tex_h);
  const std::array<f32, 16> view = {2.0f / sw, 0, 0, 0, 0, -2.0f / sh, 0, 0, 0, 0, 1, 0, -1, 1, 0, 1};
  const usize view_at = g_off_view + slot * kUniformSize;
  std::memcpy(g_data_mem.data() + view_at, view.data(), sizeof(view));
  const usize world_at = g_off_world + slot * kUniformSize;
  std::memcpy(g_data_mem.data() + world_at, g_world.data(), sizeof(g_world));

  const usize elems_base = g_off_elements + slot * kMaxQuads * kElementSize;
  for (usize i = 0; i < g_n_quads; ++i)
    write_element(g_data_mem.data() + elems_base + i * kElementSize, g_quads[i]);
  // The frame's colour mappings, in its slot's place: the texture's black and white to two colours.
  const usize materials = g_off_materials + slot * kMaxMaterials * kUniformSize;
  for (usize m = 0; m < g_mappings.size(); ++m) {
    const GpuColor b = g_mappings[m].black, w = g_mappings[m].white;
    std::array<f32, 16> words = {w.r - b.r, w.g - b.g, w.b - b.b, w.a - b.a, b.r, b.g, b.b, b.a, 1, 1};
    const u32 discard_clear = 0x2u;
    words[10] = std::bit_cast<f32>(discard_clear);
    std::memcpy(g_data_mem.data() + materials + m * kUniformSize, words.data(), sizeof(words));
  }

  g.cmd_render_enable(cmd, true);
  // The scene-tested colours first, against the scene depth as the game left it; then the depth
  // is made Link's alone and the Link-tested colours go against it. On a new depth's first frame
  // the game's isn't copied in yet: all go against the cleared depth.
  const bool layered = g_frame_depth && (g_n_layer_colours > 0 || g_frame_depth_clear);
  if (layered) {
    LayerPass pass{cmd, target, tex_w, tex_h, vx, vy, elems_base, view_at, world_at,
                   g_frame_depth_clear, false};
    const bool scene_first = !g_frame_depth_clear;
    if (scene_first) {
      g.cmd_barrier(cmd, (NvnBarrierBit::OrderPrimitives | NvnBarrierBit::OrderFragments |
                          NvnBarrierBit::InvalidateZcull)
                             .raw());
      for (usize k = 0; k < g_n_layer_colours; ++k)
        if (g_layer_scene[k])
          draw_layer_colour(pass, k);
    }
    if (g_frame_link.has_value()) {
      draw_link_mask(pass);
    } else if (pass.clear_depth) {
      target_layer(pass);
    }
    for (usize k = 0; k < g_n_layer_colours; ++k)
      if (!g_layer_scene[k] || !scene_first)
        draw_layer_colour(pass, k);
    if (g_frame_depth_clear)
      scene_depth_primed();
  }

  NvnTexture* rt = target;
  g.cmd_targets(cmd, 1, &rt, nullptr, nullptr, nullptr);
  g.cmd_viewport(cmd, vx, vy, tex_w, tex_h);
  g.cmd_scissor(cmd, vx, vy, tex_w, tex_h);
  bind_frame(cmd, view_at);
  DrawState st{};
  st.materials = materials;
  for (usize i = 0; i < g_n_quads; ++i) {
    const Quad& q = g_quads[i];
    if ((q.depth_tested && layered) || q.world)
      continue;
    if (!draw_quad(cmd, q, elems_base + i * kElementSize, st))
      break;
  }
  // The game's descriptor pools back, for its next frame's commands.
  if (tgt.game_texture_pool)
    g.cmd_texture_pool(cmd, tgt.game_texture_pool);
  if (tgt.game_sampler_pool)
    g.cmd_sampler_pool(cmd, tgt.game_sampler_pool);
}

}  // namespace

bool gpu_ui_render(NvnCommandBuffer* cmd, const GpuTarget& target, usize slot_idx,
                   const UiFrame& frame, const Overlay3DList& ov) noexcept {
  if (!g_ready || !cmd || !target.tex || target.area.w <= 0 || target.area.h <= 0)
    return false;
  ensure_ctrl_textures();
  game_font_begin_draw();
  gpu::reset_full_atlas();
  if (!emit_ui_quads(frame, ov, target.area.w, target.area.h))
    return false;

  if (g_descriptors_dirty) {
    g.cmd_barrier(cmd, std::to_underlying(NvnBarrierBit::InvalidateTextureDescriptor));
    g_descriptors_dirty = false;
  }
  upload_dirty_glyphs(cmd);
  upload_one_icon(cmd, slot_idx % kSlots);
  record_quad_draws(cmd, target, slot_idx % kSlots);
  return true;
}

}  // namespace gz::render
