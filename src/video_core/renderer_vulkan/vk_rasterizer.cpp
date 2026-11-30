// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <unordered_map>
#include "common/path_util.h"
#include "video_core/renderdoc.h"
#include "common/debug.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "shader_recompiler/resource.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_hle.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {

namespace {
struct DynTableCacheKey {
    VAddr addr;
    u32 stride;
    u32 field_off;
    u32 num_bindings;
    bool indirect;
    bool operator==(const DynTableCacheKey&) const = default;
};
struct DynTableCacheKeyHash {
    size_t operator()(const DynTableCacheKey& k) const noexcept {
        size_t h = std::hash<u64>{}(k.addr);
        h ^= (std::hash<u32>{}(k.stride) << 1);
        h ^= (std::hash<u32>{}(k.field_off) << 2);
        h ^= (std::hash<u32>{}(k.num_bindings) << 3);
        h ^= (static_cast<size_t>(k.indirect) << 4);
        return h;
    }
};
struct DynTableCacheEntry {
    u32 avail_entries{};
    std::array<AmdGpu::Image, Shader::MAX_DYNAMIC_IMAGE_TABLE_SIZE> tsharps{};
};
std::unordered_map<DynTableCacheKey, DynTableCacheEntry, DynTableCacheKeyHash> g_dyn_table_cache;
std::unordered_set<VAddr> g_dma_srt_pages;

struct ImageDescCacheEntry {
    std::array<u64, 4> raw{};
    u32 flags{};
    bool valid{};
    VideoCore::TextureCache::ImageDesc desc{};
    VideoCore::ImageId cached_image_id{};
    u64 cached_image_uid{};
    const VideoCore::Image::BackingImage* cached_backing{};
    vk::ImageView cached_vk_view{};
};
std::array<ImageDescCacheEntry, 4096> g_image_desc_cache{};

static inline u32 HashImageDescKey(const std::array<u64, 4>& raw, u32 flags) {
    u64 h = raw[0] ^ (raw[1] * 0x9e3779b97f4a7c15ULL);
    h ^= (raw[2] * 0xbf58476d1ce4e5b9ULL) ^ (raw[3] * 0x94d049bb133111ebULL);
    h ^= static_cast<u64>(flags) * 0x517cc1b727220a95ULL;
    h ^= (h >> 30);
    h *= 0xbf58476d1ce4e5b9ULL;
    return static_cast<u32>((h ^ (h >> 27)) & 4095u);
}

static void MakeCachedImageDesc(VideoCore::TextureCache::ImageDesc& out,
                                const AmdGpu::Image& tsharp,
                                const Shader::ImageResource& image_desc) {
    std::array<u64, 4> raw{};
    static_assert(sizeof(AmdGpu::Image) == sizeof(raw));
    std::memcpy(raw.data(), &tsharp, sizeof(raw));
    const u32 flags = (static_cast<u32>(image_desc.is_depth) << 0) |
                      (static_cast<u32>(image_desc.is_written) << 1) |
                      (static_cast<u32>(image_desc.is_array) << 2);
    auto& entry = g_image_desc_cache[HashImageDescKey(raw, flags)];
    if (entry.valid && entry.flags == flags && entry.raw == raw) {
        out = entry.desc;
        return;
    }
    std::construct_at(&out, tsharp, image_desc);
    entry.raw = raw;
    entry.flags = flags;
    entry.desc = out;
    entry.cached_image_id = {};
    entry.cached_image_uid = 0;
    entry.cached_backing = nullptr;
    entry.cached_vk_view = VK_NULL_HANDLE;
    entry.valid = true;
}

struct FrameDumpState {
    bool active{};
    u32 draw_idx{};
    u32 dispatch_idx{};
    std::chrono::steady_clock::time_point frame_start{};
    u64 t_pipeline_us{};
    u64 t_bind_us{};
    u64 t_rend_us{};
    u64 t_vbib_us{};
    u64 t_draw_us{};
    u64 t_dma_us{};
    std::ofstream file;

    void CheckTrigger() {
        if (active) {
            if (file.is_open()) {
                const auto frame_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                          std::chrono::steady_clock::now() - frame_start)
                                          .count();
                file << "=== FRAME END: draws=" << draw_idx << " dispatches=" << dispatch_idx
                     << " frame_ms=" << (frame_us / 1000.0)
                     << " pipeline_ms=" << (t_pipeline_us / 1000.0)
                     << " bind_ms=" << (t_bind_us / 1000.0)
                     << " dma_ms=" << (t_dma_us / 1000.0)
                     << " rend_ms=" << (t_rend_us / 1000.0)
                     << " vbib_ms=" << (t_vbib_us / 1000.0)
                     << " draw_ms=" << (t_draw_us / 1000.0) << " ===\n";
                file.close();
            }
            active = false;
            LOG_WARNING(Render_Vulkan, "Completed one-shot frame dump ({} draws, {} dispatches)",
                        draw_idx, dispatch_idx);
            return;
        }
        static u32 burst_remaining = 0;
        if (burst_remaining > 0) {
            --burst_remaining;
            VideoCore::RequestScreenshot(VideoCore::ScreenshotRequest::GameOnly);
            return;
        }
        static u32 poll_div = 0;
        if ((++poll_div & 0xF) != 0) {
            return;
        }
        std::error_code ec;
        const auto burst_req =
            Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "dump_burst.request";
        if (std::filesystem::exists(burst_req, ec)) {
            std::filesystem::remove(burst_req, ec);
            burst_remaining = 5;
            VideoCore::RequestScreenshot(VideoCore::ScreenshotRequest::GameOnly);
            return;
        }
        const auto req = Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "dump_frame.request";
        if (!std::filesystem::exists(req, ec)) {
            return;
        }
        std::filesystem::remove(req, ec);
        const auto out = Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "frame_dump.txt";
        file.open(out, std::ios::out | std::ios::trunc);
        if (file.is_open()) {
            active = true;
            draw_idx = 0;
            dispatch_idx = 0;
            frame_start = std::chrono::steady_clock::now();
            t_pipeline_us = t_bind_us = t_rend_us = t_vbib_us = t_draw_us = t_dma_us = 0;
            VideoCore::RequestScreenshot(VideoCore::ScreenshotRequest::WithOverlays);
            VideoCore::RequestScreenshot(VideoCore::ScreenshotRequest::GameOnly);
            if (VideoCore::IsRenderDocLoaded()) {
                VideoCore::TriggerCapture();
                LOG_WARNING(Render_Vulkan, "Triggered RenderDoc capture via dump_frame.request");
            }
            LOG_WARNING(Render_Vulkan, "Started one-shot frame dump to {}", out.string());
        }
    }
};
FrameDumpState g_frame_dump;
} // namespace

static void ReportUnresolvedBindings(const Shader::Info& stage, const AmdGpu::Regs& regs) {
    static const bool enabled = std::getenv("SHADPS4_RESOURCE_AUDIT") != nullptr;
    if (!enabled) {
        return;
    }
    u64 unresolved_images{}, unresolved_buffers{}, null_images{}, null_buffers{};
    for (u32 i = 0; i < stage.images.size(); ++i) {
        const auto& desc = stage.images[i];
        if (desc.sharp_fetch.summary == Shader::SharpFetch<AmdGpu::Image>::Summary::Invalid) {
            unresolved_images |= u64{1} << i;
        }
        if (!desc.GetSharp(stage)) {
            null_images |= u64{1} << i;
        }
    }
    for (u32 i = 0; i < stage.buffers.size(); ++i) {
        const auto& desc = stage.buffers[i];
        if (desc.IsSpecial()) {
            continue;
        }
        if (desc.sharp_fetch.summary == Shader::SharpFetch<AmdGpu::Buffer>::Summary::Invalid) {
            unresolved_buffers |= u64{1} << i;
        }
        if (!desc.GetSharp(stage)) {
            null_buffers |= u64{1} << i;
        }
    }
    if (!(unresolved_images | unresolved_buffers)) {
        return;
    }
    static std::set<std::array<u64, 5>> reported;
    const std::array key{stage.pgm_hash, unresolved_images, unresolved_buffers, null_images,
                         null_buffers};
    if (reported.size() >= 512 || !reported.insert(key).second) {
        return;
    }
    LOG_WARNING(Render_Vulkan,
                "Resource audit stage={} shader={:#x} unresolved_images={:#x} "
                "unresolved_buffers={:#x} null_images={:#x} null_buffers={:#x} "
                "images={} buffers={} indices={} instances={} viewport=({},{},{},{}) dma={}",
                stage.hw_stage, stage.pgm_hash, unresolved_images, unresolved_buffers, null_images,
                null_buffers, stage.images.size(), stage.buffers.size(), regs.num_indices,
                regs.num_instances.NumInstances(), regs.viewports[0].xoffset,
                regs.viewports[0].yoffset, regs.viewports[0].xscale, regs.viewports[0].yscale,
                stage.uses_dma);
    for (u32 i = 0; i < stage.user_data.size(); ++i) {
        LOG_WARNING(Render_Vulkan, "Resource audit shader={:#x} user_data[{}]={:#x}",
                    stage.pgm_hash, i, stage.user_data[i]);
    }
}

static Shader::PushData MakeUserData(const AmdGpu::Regs& regs) {
    // TODO(roamic): Add support for multiple viewports and geometry shaders when ViewportIndex
    // is encountered and implemented in the recompiler.
    Shader::PushData push_data{};
    push_data.xoffset = regs.viewport_control.xoffset_enable ? regs.viewports[0].xoffset : 0.f;
    push_data.xscale = regs.viewport_control.xscale_enable ? regs.viewports[0].xscale : 1.f;
    push_data.yoffset = regs.viewport_control.yoffset_enable ? regs.viewports[0].yoffset : 0.f;
    push_data.yscale = regs.viewport_control.yscale_enable ? regs.viewports[0].yscale : 1.f;
    return push_data;
}

Rasterizer::Rasterizer(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                       AmdGpu::Liverpool* liverpool_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, page_manager{this},
      buffer_cache{instance, scheduler, runtime, liverpool_, texture_cache, page_manager},
      texture_cache{instance, scheduler, runtime, liverpool_, buffer_cache, page_manager},
      liverpool{liverpool_}, memory{Core::Memory::Instance()},
      pipeline_cache{instance, scheduler, liverpool, buffer_cache.GetSparsePageShift()},
      host_markers_enabled{EmulatorSettings.IsVkHostMarkersEnabled()},
      guest_markers_enabled{EmulatorSettings.IsVkGuestMarkersEnabled()} {
    if (!EmulatorSettings.IsNullGPU()) {
        liverpool->BindRasterizer(this);
    }
    memory->SetRasterizer(this);

    scheduler.SetSubmitCallback([this](Vulkan::SubmitInfo& info) {
        runtime.FlushBarriers();
        buffer_cache.SubmitPendingArenaBinds(info);
    });
}

Rasterizer::~Rasterizer() = default;

bool Rasterizer::FilterDraw() {
    const auto& regs = liverpool->regs;
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::EliminateFastClear) {
        // Clears the render target if FCE is launched before any draws
        EliminateFastClear();
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::FmaskDecompress) {
        // TODO: check for a valid MRT1 to promote the draw to the resolve pass.
        LOG_TRACE(Render_Vulkan, "FMask decompression pass skipped");
        ScopedMarkerInsert("FmaskDecompress");
        EliminateFastClear();
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Resolve) {
        LOG_TRACE(Render_Vulkan, "Resolve pass");
        Resolve();
        return false;
    }
    if (regs.primitive_type == AmdGpu::PrimitiveType::None) {
        LOG_TRACE(Render_Vulkan, "Primitive type 'None' skipped");
        ScopedMarkerInsert("PrimitiveTypeNone");
        return false;
    }

    const bool cb_disabled =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    const auto depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    const auto stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    if (cb_disabled && (depth_copy || stencil_copy)) {
        // Games may disable color buffer and enable force depth/stencil dirty and valid to
        // do a copy from one depth-stencil surface to another, without a pixel shader.
        // We need to detect this case and perform the copy, otherwise it will have no effect.
        LOG_TRACE(Render_Vulkan, "Performing depth-stencil override copy");
        DepthStencilCopy(depth_copy, stencil_copy);
        return false;
    }

    return true;
}

void Rasterizer::PrepareRenderState(const GraphicsPipeline* pipeline) {
    // Prefetch render targets to handle overlaps with bound textures (e.g. mipgen)
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = liverpool->regs;
    if (regs.color_control.degamma_enable) {
        LOG_WARNING(Render_Vulkan, "Color buffers require gamma correction");
    }

    const u64 current_tick = scheduler.CurrentTick();
    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    for (s32 cb = 0; cb < std::bit_width(key.mrt_mask); ++cb) {
        auto& cb_binding = cb_descs[cb];
        auto& image_id = cb_binding.image_id;
        auto& desc = cb_binding.desc;
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask = regs.color_target_mask.GetMask(cb);
        if (skip_cb_binding || !col_buf || !target_mask || (key.mrt_mask & (1 << cb)) == 0) {
            image_id = {};
            continue;
        }
        const auto& hint = liverpool->last_cb_extent[cb];
        auto& caches = cb_desc_cache[cb];
        bool cb_cached = false;
        const u32 start_idx = cb_desc_cache_last[cb];
        for (u32 i = 0; i < RT_DESC_CACHE_SIZE; ++i) {
            const u32 idx = (start_idx + i) & (RT_DESC_CACHE_SIZE - 1);
            auto& cache = caches[idx];
            if (cache.valid && cache.hint == hint.raw &&
                std::memcmp(cache.raw.data(), &col_buf, sizeof(cache.raw)) == 0) {
                if (auto* cached_img = texture_cache.TryGetValidImage(
                        cache.image_id, cache.image_uid, current_tick)) {
                    if (image_id != cache.image_id) {
                        desc = cache.desc;
                    }
                    image_id = bound_images.emplace_back(cache.image_id);
                    cached_img->binding.is_target = 1u;
                    cb_desc_cache_last[cb] = idx;
                    cb_cached = true;
                    break;
                }
            }
        }
        if (cb_cached) {
            continue;
        }
        std::construct_at(&desc, col_buf, hint);
        image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
        const u32 slot_idx = cb_desc_cache_next[cb]++ & (RT_DESC_CACHE_SIZE - 1);
        auto& slot = caches[slot_idx];
        std::memcpy(slot.raw.data(), &col_buf, sizeof(slot.raw));
        slot.hint = hint.raw;
        slot.image_id = image_id;
        slot.image_uid = image.image_uid;
        slot.desc = desc;
        slot.valid = true;
        cb_desc_cache_last[cb] = slot_idx;
    }

    if ((regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
        (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid())) {
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& hint = liverpool->last_db_extent;
        auto& image_id = db_desc.image_id;
        auto& desc = db_desc.desc;
        const u32 view_raw = std::bit_cast<u32>(regs.depth_view);
        const u32 ctl_raw = static_cast<u32>(regs.depth_control.depth_write_enable);
        const u32 start_idx = db_desc_cache_last;
        for (u32 i = 0; i < RT_DESC_CACHE_SIZE; ++i) {
            const u32 idx = (start_idx + i) & (RT_DESC_CACHE_SIZE - 1);
            auto& cache = db_desc_cache[idx];
            if (cache.valid && cache.htile_addr == htile_address && cache.hint == hint.raw &&
                cache.view_raw == view_raw && cache.ctl_raw == ctl_raw &&
                std::memcmp(cache.db_raw.data(), &regs.depth_buffer, sizeof(cache.db_raw)) == 0) {
                if (auto* cached_img = texture_cache.TryGetValidImage(
                        cache.image_id, cache.image_uid, current_tick)) {
                    if (image_id != cache.image_id) {
                        desc = cache.desc;
                    }
                    image_id = bound_images.emplace_back(cache.image_id);
                    cached_img->binding.is_target = 1u;
                    db_desc_cache_last = idx;
                    return;
                }
            }
        }
        std::construct_at(&desc, regs.depth_buffer, regs.depth_view, regs.depth_control,
                          htile_address, hint);
        image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
        const u32 slot_idx = db_desc_cache_next++ & (RT_DESC_CACHE_SIZE - 1);
        auto& slot = db_desc_cache[slot_idx];
        std::memcpy(slot.db_raw.data(), &regs.depth_buffer, sizeof(slot.db_raw));
        slot.view_raw = view_raw;
        slot.ctl_raw = ctl_raw;
        slot.htile_addr = htile_address;
        slot.hint = hint.raw;
        slot.image_id = image_id;
        slot.image_uid = image.image_uid;
        slot.desc = desc;
        slot.valid = true;
        db_desc_cache_last = slot_idx;
    } else {
        db_desc.image_id = {};
    }
}

static std::pair<u32, u32> GetDrawOffsets(const AmdGpu::Regs& regs, const Shader::Info& info,
                                          const Shader::Gcn::FetchShaderData& fetch_shader) {
    u32 vertex_offset = regs.index_offset;
    u32 instance_offset = 0;
    if (!fetch_shader.Empty()) {
        if (vertex_offset == 0 && fetch_shader.vertex_offset_sgpr != -1) {
            vertex_offset = info.user_data[fetch_shader.vertex_offset_sgpr];
        }
        if (fetch_shader.instance_offset_sgpr != -1) {
            instance_offset = info.user_data[fetch_shader.instance_offset_sgpr];
        }
    }
    return {vertex_offset, instance_offset};
}

void Rasterizer::EliminateFastClear() {
    auto& col_buf = liverpool->regs.color_buffers[0];
    if (!col_buf || !col_buf.info.fast_clear) {
        return;
    }
    VideoCore::TextureCache::ImageDesc desc(col_buf, liverpool->last_cb_extent[0]);
    const auto image_id = texture_cache.FindImage(desc);
    const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
    if (!texture_cache.IsMetaCleared(col_buf.CmaskAddress(), col_buf.view.slice_start)) {
        return;
    }
    for (u32 slice = col_buf.view.slice_start; slice <= col_buf.view.slice_max; ++slice) {
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);
    }
    auto& image = texture_cache.GetImage(image_id);
    const auto clear_value = LiverpoolToVK::ColorBufferClearValue(col_buf);

    ScopeMarkerBegin(fmt::format("EliminateFastClear:MRT={:#x}:M={:#x}", col_buf.Address(),
                                 col_buf.CmaskAddress()));
    runtime.ClearImage(&image, desc.view_info.range, clear_value);
    ScopeMarkerEnd();
}



void Rasterizer::Draw(bool is_indexed, u32 index_offset) {
    RENDERER_TRACE;

    if (!FilterDraw()) {
        return;
    }

    const auto& regs = liverpool->regs;
    const GraphicsPipeline* pipeline =
        pipeline_cache.GetGraphicsPipeline({}, is_indexed || regs.num_indices > 6);
    if (!pipeline) {
        return;
    }
    PrepareRenderState(pipeline);
    if (!BindResources(pipeline)) {
        return;
    }
    const auto state = BeginRendering(pipeline);

    BindVertexBuffers(pipeline);
    if (is_indexed) {
        BindIndexBuffer(index_offset);
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    pipeline->BindResources(set_writes, push_data);
    UpdateDynamicState(pipeline, is_indexed);
    scheduler.BeginRendering(state);

    const auto& vs_info = pipeline->GetStage(Shader::SwStage::Vertex);
    const auto& fetch_shader = pipeline->GetFetchShader();
    const auto [vertex_offset, instance_offset] = GetDrawOffsets(regs, vs_info, fetch_shader);

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline->Handle());

    if (is_indexed) {
        cmdbuf.drawIndexed(regs.num_indices, regs.num_instances.NumInstances(), 0,
                           s32(vertex_offset), instance_offset);
    } else {
        cmdbuf.draw(regs.num_indices, regs.num_instances.NumInstances(), vertex_offset,
                    instance_offset);
    }
    DebugState.IncDrawCall();

    if (g_frame_dump.active && g_frame_dump.draw_idx < 4096) {
        const auto& key = pipeline->GetGraphicsKey();
        const auto* fs_stage = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        const u64 vs_hash = vs_info.pgm_hash;
        const u64 fs_hash = fs_stage ? fs_stage->pgm_hash : 0;
        const u64 cb0_addr = regs.color_buffers[0] ? regs.color_buffers[0].Address() : 0;
        g_frame_dump.file << "DRAW #" << g_frame_dump.draw_idx++
                          << " indexed=" << is_indexed
                          << " indices=" << regs.num_indices
                          << " inst=" << regs.num_instances.NumInstances()
                          << " vs=0x" << std::hex << vs_hash
                          << " fs=0x" << fs_hash
                          << " mrt=0x" << u32(key.mrt_mask)
                          << " cb0=0x" << cb0_addr << std::dec << "(" << state.width << "x" << state.height << ")"
                          << " depth=" << u32(regs.depth_control.depth_enable)
                          << "/" << u32(regs.depth_control.depth_write_enable)
                          << " dfunc=" << u32(regs.depth_control.depth_func)
                          << " aa=" << regs.aa_config.NumSamples()
                          << " db=0x" << std::hex << (regs.depth_buffer.DepthValid() ? regs.depth_buffer.DepthAddress() : 0) << std::dec
                          << " cull=" << u32(regs.polygon_control.CullingMode())
                          << " vp=(" << regs.viewports[0].xoffset << "," << regs.viewports[0].yoffset
                          << "," << regs.viewports[0].xscale << "," << regs.viewports[0].yscale << ")"
                          << " vs_dma=" << vs_info.uses_dma
                          << " fs_dma=" << (fs_stage ? fs_stage->uses_dma : false)
                          << "\n";
    }

    ResetBindings(false);
}

void Rasterizer::DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 stride,
                              u32 max_count, VAddr count_address, u16 vertex_sgpr_offset,
                              u16 instance_sgpr_offset) {
    RENDERER_TRACE;

    if (!FilterDraw()) {
        return;
    }

    const DrawIndirectParams params = {
        .vertex_sgpr_offset = vertex_sgpr_offset,
        .instance_sgpr_offset = instance_sgpr_offset,
    };
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline(params);
    if (!pipeline) {
        return;
    }

    PrepareRenderState(pipeline);
    if (!BindResources(pipeline)) {
        return;
    }
    const auto state = BeginRendering(pipeline);

    BindVertexBuffers(pipeline);
    if (is_indexed) {
        BindIndexBuffer(0, true);
    }

    const auto* stream_buf = &buffer_cache.GetStreamBuffer();
    const auto size = stride * max_count;
    const auto [buffer, base] = buffer_cache.ObtainBuffer(arg_address + offset, size, false);
    if (buffer != stream_buf) {
        needs_barrier |= runtime.IsBufferAccessed(buffer, base, size);
        bound_buffers.emplace_back(buffer, base, size, vk::AccessFlagBits2::eIndirectCommandRead);
    }

    const VideoCore::Buffer* count_buffer;
    u64 count_offset;
    if (count_address != 0) {
        std::tie(count_buffer, count_offset) = buffer_cache.ObtainBuffer(count_address, 4, false);
        if (count_buffer != stream_buf) {
            needs_barrier |= runtime.IsBufferAccessed(count_buffer, count_offset, 4);
            bound_buffers.emplace_back(count_buffer, count_offset, 4,
                                       vk::AccessFlagBits2::eIndirectCommandRead);
        }
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    pipeline->BindResources(set_writes, push_data);
    UpdateDynamicState(pipeline, is_indexed);
    scheduler.BeginRendering(state);

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline->Handle());

    if (is_indexed) {
        ASSERT(sizeof(VkDrawIndexedIndirectCommand) == stride);

        if (count_address != 0) {
            cmdbuf.drawIndexedIndirectCount(buffer->Handle(), base, count_buffer->Handle(),
                                            count_offset, max_count, stride);
        } else {
            cmdbuf.drawIndexedIndirect(buffer->Handle(), base, max_count, stride);
        }
        DebugState.IncDrawCall();
    } else {
        ASSERT(sizeof(VkDrawIndirectCommand) == stride);

        if (count_address != 0) {
            cmdbuf.drawIndirectCount(buffer->Handle(), base, count_buffer->Handle(), count_offset,
                                     max_count, stride);
        } else {
            cmdbuf.drawIndirect(buffer->Handle(), base, max_count, stride);
        }
        DebugState.IncDrawCall();
    }

    if (g_frame_dump.active && g_frame_dump.draw_idx < 4096) {
        const auto& vs_info = pipeline->GetStage(Shader::SwStage::Vertex);
        const auto* fs_stage = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        g_frame_dump.file << "DRAWINDIRECT #" << g_frame_dump.draw_idx++
                          << " indexed=" << is_indexed
                          << " max_count=" << max_count
                          << " count_addr=0x" << std::hex << count_address
                          << " vs=0x" << vs_info.pgm_hash
                          << " fs=0x" << (fs_stage ? fs_stage->pgm_hash : 0) << std::dec
                          << "\n";
    }

    ResetBindings(false);
}

void Rasterizer::DispatchDirect() {
    RENDERER_TRACE;

    const auto& cs_program = liverpool->GetCsRegs();
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    if (!pipeline) {
        return;
    }

    const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
    if (ExecuteShaderHLE(cs, liverpool->regs, cs_program, *this)) {
        return;
    }

    if (!BindResources(pipeline)) {
        return;
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();
    pipeline->BindResources(set_writes, push_data);

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->Handle());
    cmdbuf.dispatch(cs_program.dim_x, cs_program.dim_y, cs_program.dim_z);
    if (g_frame_dump.active && g_frame_dump.dispatch_idx < 1024) {
        g_frame_dump.file << "DISPATCH #" << g_frame_dump.dispatch_idx++
                          << " cs=0x" << std::hex << cs.pgm_hash << std::dec
                          << " dim=(" << cs_program.dim_x << "," << cs_program.dim_y << "," << cs_program.dim_z << ")"
                          << " dma=" << cs.uses_dma << "\n";
    }
    DebugState.IncDispatch();

    ResetBindings(true);
}

void Rasterizer::DispatchIndirect(VAddr address, u32 offset, u32 size) {
    RENDERER_TRACE;

    const auto& cs_program = liverpool->GetCsRegs();
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    if (!pipeline) {
        return;
    }

    if (!BindResources(pipeline)) {
        return;
    }

    const auto [buffer, base] = buffer_cache.ObtainBuffer(address + offset, size, false);
    if (buffer != &buffer_cache.GetStreamBuffer()) {
        needs_barrier |= runtime.IsBufferAccessed(buffer, base, size);
        bound_buffers.emplace_back(buffer, base, size, vk::AccessFlagBits2::eIndirectCommandRead);
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();
    pipeline->BindResources(set_writes, push_data);

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->Handle());
    cmdbuf.dispatchIndirect(buffer->Handle(), base);
    DebugState.IncDispatch();

    ResetBindings(true);
}

u64 Rasterizer::Flush() {
    const u64 current_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return current_tick;
}

void Rasterizer::Finish() {
    scheduler.Finish();
}

void Rasterizer::OnSubmit() {
    scheduler.PopPendingOperations();
    g_dyn_table_cache.clear();
    g_dma_srt_pages.clear();
    g_frame_dump.CheckTrigger();
    buffer_cache.TickFrame();
    texture_cache.ProcessDownloadImages();
    texture_cache.RunGarbageCollector();
    runtime.TickFrame();
}

void Rasterizer::OnFence() {
    texture_cache.ProcessDownloadImages();
}

bool Rasterizer::BindResources(const Pipeline* pipeline) {
    if (IsComputeImageCopy(pipeline) || IsComputeMetaClear(pipeline) ||
        IsComputeImageClear(pipeline)) {
        return false;
    }

    set_write_index = 0;
    set_writes.clear();
    buffer_infos.clear();
    image_infos.clear();

    bool uses_dma = false;

    // Bind resource buffers and textures.
    Shader::Backend::Bindings binding{};
    push_data = MakeUserData(liverpool->regs);
    for (const auto* stage : pipeline->GetStages()) {
        if (!stage) {
            continue;
        }
        set_writes.resize(set_writes.size() + stage->buffers.size() + stage->images.size() +
                          stage->samplers.size());
        BindBuffers(*stage, binding, push_data);
        BindTextures(*stage, binding);
        ReportUnresolvedBindings(*stage, liverpool->regs);
        if (stage->uses_dma &&
            True(stage->readconst_types & Shader::Info::ReadConstType::Dynamic)) {
            const auto ud = stage->user_data;
            for (size_t ui = 0; ui + 1 < ud.size(); ui += 2) {
                const u32 hi = ud[ui + 1];
                if (hi == 0 || hi > 0xFFFFu) {
                    continue;
                }
                const VAddr ptr = static_cast<VAddr>(ud[ui]) | (static_cast<VAddr>(hi) << 32);
                const VAddr page = ptr & ~VAddr{0xFFFFULL};
                if (!g_dma_srt_pages.insert(page).second) {
                    continue;
                }
                if (!memory->IsValidGpuMapping(page, 64)) {
                    continue;
                }
                const u64 avail = memory->ClampRangeSize(page, 131072);
                if (avail >= 64) {
                    (void)buffer_cache.ObtainBuffer(page, static_cast<u32>(avail), false);
                }
            }
        }
        uses_dma |= stage->uses_dma;
    }

    if (uses_dma) {
        buffer_cache.SynchronizeDmaBuffers([&](const VideoCore::Buffer* buffer, u64 offset,
                                               u64 size) {
            needs_barrier |= runtime.IsBufferAccessed(buffer, offset, size);
            bound_buffers.emplace_back(buffer, offset, size, vk::AccessFlagBits2::eShaderRead);
        });
    }

    return true;
}

void Rasterizer::BindVertexBuffers(const GraphicsPipeline* pipeline) {
    const auto& regs = liverpool->regs;
    VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
    VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<AmdGpu::Buffer> guest_buffers;
    pipeline->GetVertexInputs(attributes, bindings, divisors, guest_buffers,
                              regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1);

    if (instance.IsVertexInputDynamicState()) {
        // Update current vertex inputs.
        const auto cmdbuf = scheduler.CommandBuffer();
        cmdbuf.setVertexInputEXT(bindings, attributes);
    }

    if (bindings.empty()) {
        // If there are no bindings, there is nothing further to do.
        return;
    }

    struct BufferRange {
        VAddr base_address;
        VAddr end_address;
        const VideoCore::Buffer* buffer;
        u64 offset;

        [[nodiscard]] size_t GetSize() const {
            return end_address - base_address;
        }
    };

    // Build list of ranges covering the requested buffers
    VertexInputs<BufferRange> ranges{};
    for (const auto& buffer : guest_buffers) {
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            ranges.emplace_back(buffer.base_address, buffer.base_address + buffer.GetSize());
        }
    }

    // Merge connecting ranges together
    VertexInputs<BufferRange> ranges_merged{};
    if (!ranges.empty()) {
        std::ranges::sort(ranges, [](const BufferRange& lhv, const BufferRange& rhv) {
            return lhv.base_address < rhv.base_address;
        });
        ranges_merged.emplace_back(ranges[0]);
        for (auto range : ranges) {
            auto& prev_range = ranges_merged.back();
            if (prev_range.end_address < range.base_address) {
                ranges_merged.emplace_back(range);
            } else {
                prev_range.end_address = std::max(prev_range.end_address, range.end_address);
            }
        }
    }

    // Map buffers for merged ranges
    const auto* stream_buf = &buffer_cache.GetStreamBuffer();
    for (auto& range : ranges_merged) {
        const u64 req_size = range.GetSize();
        const u64 size = memory->ClampRangeSize(range.base_address, req_size);
        if (g_frame_dump.active && size < req_size) {
            g_frame_dump.file << "VB_CLAMP addr=0x" << std::hex << range.base_address
                              << " req=" << std::dec << req_size << " clamped=" << size << "\n";
        }
        std::tie(range.buffer, range.offset) =
            buffer_cache.ObtainBuffer(range.base_address, size, false);
        if (range.buffer != stream_buf) {
            needs_barrier |= runtime.IsBufferAccessed(range.buffer, range.offset, size);
            bound_buffers.emplace_back(range.buffer, range.offset, size,
                                       vk::AccessFlagBits2::eVertexAttributeRead);
        }
    }

    // Bind vertex buffers
    VertexInputs<vk::Buffer> host_buffers;
    VertexInputs<vk::DeviceSize> host_offsets;
    VertexInputs<vk::DeviceSize> host_sizes;
    VertexInputs<vk::DeviceSize> host_strides;
    for (const auto& buffer : guest_buffers) {
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            const auto host_buffer_info =
                std::ranges::find_if(ranges_merged, [&](const BufferRange& range) {
                    return buffer.base_address >= range.base_address &&
                           buffer.base_address < range.end_address;
                });
            ASSERT(host_buffer_info != ranges_merged.cend());
            host_buffers.emplace_back(host_buffer_info->buffer->Handle());
            host_offsets.push_back(host_buffer_info->offset + buffer.base_address -
                                   host_buffer_info->base_address);
        } else {
            host_buffers.emplace_back(VK_NULL_HANDLE);
            host_offsets.push_back(0);
        }
        host_sizes.push_back(buffer.GetSize());
        host_strides.push_back(buffer.GetStride());
    }

    const auto cmdbuf = scheduler.CommandBuffer();
    const auto num_buffers = guest_buffers.size();
    if (instance.IsVertexInputDynamicState()) {
        cmdbuf.bindVertexBuffers(0, num_buffers, host_buffers.data(), host_offsets.data());
    } else {
        cmdbuf.bindVertexBuffers2(0, num_buffers, host_buffers.data(), host_offsets.data(),
                                  host_sizes.data(), host_strides.data());
    }
}

void Rasterizer::BindIndexBuffer(u32 index_offset, bool is_indirect) {
    const auto& regs = liverpool->regs;

    // Figure out index type and size.
    const bool is_index16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
    const vk::IndexType index_type = is_index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32;
    const u32 index_size = is_index16 ? sizeof(u16) : sizeof(u32);
    const VAddr index_address =
        regs.index_base_address.Address<VAddr>() + u64(index_offset) * index_size;

    // Bind index buffer.
    const u32 num_indices =
        is_indirect ? regs.max_index_size : std::min(regs.num_indices, regs.max_index_size);
    const u64 requested_size = u64(num_indices) * index_size;
    const u64 mapped_size = memory->ClampRangeSize(index_address, requested_size);
    if (g_frame_dump.active && mapped_size < requested_size) {
        g_frame_dump.file << "IB_CLAMP addr=0x" << std::hex << index_address
                          << " req=" << std::dec << requested_size << " clamped=" << mapped_size << "\n";
    }
    u32 index_buffer_size = static_cast<u32>(Common::AlignDown(mapped_size, index_size));
    vk::Buffer index_buffer{};
    u64 buffer_offset{};
    if (index_buffer_size != 0) {
        const auto [buffer, offset] =
            buffer_cache.ObtainBuffer(index_address, index_buffer_size, false);
        if (buffer != &buffer_cache.GetStreamBuffer()) {
            needs_barrier |= runtime.IsBufferAccessed(buffer, offset, index_buffer_size);
            bound_buffers.emplace_back(buffer, offset, index_buffer_size,
                                       vk::AccessFlagBits2::eIndexRead);
        }
        index_buffer = buffer->Handle();
        buffer_offset = offset;
    } else if (!instance.IsMaintenance6Supported()) {
        const auto* null_buffer = buffer_cache.GetNullIndexBuffer();
        index_buffer_size = static_cast<u32>(null_buffer->SizeBytes());
        needs_barrier |= runtime.IsBufferAccessed(null_buffer, 0, index_buffer_size);
        bound_buffers.emplace_back(null_buffer, 0, index_buffer_size,
                                   vk::AccessFlagBits2::eIndexRead);
        index_buffer = null_buffer->Handle();
    }

    const auto cmdbuf = scheduler.CommandBuffer();
    if (instance.IsMaintenance5Supported()) {
        cmdbuf.bindIndexBuffer2KHR(index_buffer, buffer_offset, index_buffer_size, index_type);
    } else {
        cmdbuf.bindIndexBuffer(index_buffer, buffer_offset, index_type);
    }
}

void Rasterizer::ResetBindings(bool is_compute) {
    for (auto& image_id : bound_images) {
        texture_cache.GetImage(image_id).binding = {};
    }
    for (const auto [buffer, offset, size, src_access] : bound_buffers) {
        const auto dst_stage = is_compute ? vk::PipelineStageFlagBits2::eComputeShader
                                          : vk::PipelineStageFlagBits2::eAllGraphics;
        runtime.AccessBuffer(buffer, offset, size, dst_stage, src_access);
    }
    bound_images.clear();
    bound_buffers.clear();
    needs_barrier = false;
}

bool Rasterizer::IsComputeMetaClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Most of the time when a metadata is updated with a shader it gets cleared. It means
    // we can skip the whole dispatch and update the tracked state instead. Also, it is not
    // intended to be consumed and in such rare cases (e.g. HTile introspection, CRAA) we
    // will need its full emulation anyways.
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);

    // Assume if a shader reads metadata, it is a copy shader.
    for (const auto& desc : info.buffers) {
        const VAddr address = desc.GetSharp(info).base_address;
        if (!desc.IsSpecial() && !desc.is_written && texture_cache.IsMeta(address)) {
            return false;
        }
    }

    // Metadata surfaces are tiled and thus need address calculation to be written properly.
    // If a shader wants to encode HTILE, for example, from a depth image it will have to compute
    // proper tile address from dispatch invocation id. This address calculation contains an xor
    // operation so use it as a heuristic for metadata writes that are probably not clears.
    if (!info.has_bitwise_xor) {
        // Assume if a shader writes metadata without address calculation, it is a clear shader.
        for (const auto& desc : info.buffers) {
            const VAddr address = desc.GetSharp(info).base_address;
            if (!desc.IsSpecial() && desc.is_written && texture_cache.ClearMeta(address)) {
                // Assume all slices were updates
                LOG_TRACE(Render_Vulkan, "Metadata update skipped");
                return true;
            }
        }
    }
    return false;
}

bool Rasterizer::IsComputeImageCopy(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = liverpool->GetCsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() < 2 || info.buffers.size() > 3 ||
        !info.images.empty()) {
        return false;
    }

    // Those 2 buffers must both be formatted. One must be source and another destination.
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (!desc0.is_formatted || !desc1.is_formatted || desc0.is_written == desc1.is_written) {
        return false;
    }
    if (info.buffers.size() == 3 && info.buffers[2].buffer_type != Shader::BufferType::Flatbuf) {
        return false;
    }

    // Buffers must have the same size and each thread of the dispatch must copy 1 dword of data
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    if (buf0.GetSize() != buf1.GetSize() || cs_pgm.dim_x != (buf0.GetSize() / 256)) {
        return false;
    }

    // Find images the buffer alias
    const auto image0_id = texture_cache.FindImageFromRange(buf0.base_address, buf0.GetSize());
    if (!image0_id) {
        return false;
    }
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image copy must be valid
    VideoCore::Image& image0 = texture_cache.GetImage(image0_id);
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image0.info.guest_size != image1.info.guest_size ||
        image0.info.pitch != image1.info.pitch || image0.info.guest_size != buf0.GetSize() ||
        image0.info.num_bits != image1.info.num_bits) {
        return false;
    }

    // Perform image copy
    VideoCore::Image& src_image = desc0.is_written ? image1 : image0;
    VideoCore::Image& dst_image = desc0.is_written ? image0 : image1;
    runtime.CopyColorAndDepth(&src_image, &dst_image);
    return true;
}

bool Rasterizer::IsComputeImageClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = liverpool->GetCsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() < 2 || info.buffers.size() > 3 ||
        !info.images.empty()) {
        return false;
    }

    // From those 2 buffers, first must hold the clear vector and second the image being cleared
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (desc0.is_formatted || !desc1.is_formatted || desc0.is_written || !desc1.is_written) {
        return false;
    }
    if (info.buffers.size() == 3 && info.buffers[2].buffer_type != Shader::BufferType::Flatbuf) {
        return false;
    }

    // First buffer must have size of vec4 and second the size of a single layer
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    const u32 buf1_bpp = AmdGpu::NumBitsPerBlock(buf1.GetDataFmt());
    if (buf0.GetSize() != 16 || (cs_pgm.dim_x * 128ULL * (buf1_bpp / 8)) != buf1.GetSize()) {
        return false;
    }

    // Find image the buffer alias
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image clear must be valid
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image1.info.guest_size != buf1.GetSize() || image1.info.num_bits != buf1_bpp ||
        image1.info.props.is_depth) {
        return false;
    }

    // Perform image clear
    const float* values = reinterpret_cast<float*>(buf0.base_address);
    const vk::ClearValue clear = {
        .color = {.float32 = std::array<float, 4>{values[0], values[1], values[2], values[3]}},
    };
    const VideoCore::SubresourceRange range = {
        .base =
            {
                .level = 0,
                .layer = 0,
            },
        .extent = image1.info.resources,
    };
    runtime.ClearImage(&image1, range, clear);
    return true;
}

void Rasterizer::BindBuffers(const Shader::Info& stage, Shader::Backend::Bindings& binding,
                             Shader::PushData& push_data) {
    const u64 alignment = instance.StorageMinAlignment();
    for (const auto& desc : stage.buffers) {
        const auto src_access =
            vk::AccessFlagBits2::eShaderRead |
            (desc.is_written ? vk::AccessFlagBits2::eShaderWrite : vk::AccessFlagBits2::eNone);
        if (desc.IsSpecial()) {
            if (desc.buffer_type == Shader::BufferType::GdsBuffer) {
                const auto* gds_buf = buffer_cache.GetGdsBuffer();
                buffer_infos.emplace_back(gds_buf->Handle(), 0, gds_buf->SizeBytes());
                needs_barrier |=
                    runtime.IsBufferAccessed(gds_buf, 0, gds_buf->SizeBytes(), desc.is_written);
                bound_buffers.emplace_back(gds_buf, 0, gds_buf->SizeBytes(), src_access);
            } else if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                auto& vk_buffer = buffer_cache.GetStreamBuffer();
                const u32 ubo_size = stage.flattened_ud_buf.size() * sizeof(u32);
                const u64 offset =
                    vk_buffer.Copy(stage.flattened_ud_buf.data(), ubo_size, alignment);
                buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
            } else if (desc.buffer_type == Shader::BufferType::ClipPlanes) {
                // Permutations compiled without enabled planes never read the buffer, so the
                // declared binding is satisfied with a null descriptor instead of a copy.
                if (liverpool->regs.clipper_control.user_clip_plane_enable == 0) {
                    buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
                } else {
                    auto& vk_buffer = buffer_cache.GetStreamBuffer();
                    std::array<float, AmdGpu::NUM_CLIP_PLANES * 4> planes{};
                    for (u32 i = 0; i < AmdGpu::NUM_CLIP_PLANES; ++i) {
                        const auto& plane = liverpool->regs.clip_user_data[i];
                        planes[i * 4 + 0] = std::bit_cast<float>(plane.data_x);
                        planes[i * 4 + 1] = std::bit_cast<float>(plane.data_y);
                        planes[i * 4 + 2] = std::bit_cast<float>(plane.data_z);
                        planes[i * 4 + 3] = std::bit_cast<float>(plane.data_w);
                    }
                    const u32 ubo_size = static_cast<u32>(sizeof(planes));
                    const u64 offset = vk_buffer.Copy(planes.data(), ubo_size, alignment);
                    buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
                }
            } else if (desc.buffer_type == Shader::BufferType::BdaPagetable) {
                const auto* bda_buffer = buffer_cache.GetBdaPageTableBuffer();
                buffer_infos.emplace_back(bda_buffer->Handle(), 0, bda_buffer->SizeBytes());
                needs_barrier |= runtime.IsBufferAccessed(bda_buffer, 0, bda_buffer->SizeBytes());
                bound_buffers.emplace_back(bda_buffer, 0, bda_buffer->SizeBytes(),
                                           vk::AccessFlagBits2::eShaderRead);
            } else if (desc.buffer_type == Shader::BufferType::FaultBuffer) {
                const auto* fault_buffer = buffer_cache.GetFaultBuffer();
                buffer_infos.emplace_back(fault_buffer->Handle(), 0, fault_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::SharedMemory) {
                auto& lds_buffer = buffer_cache.GetStreamBuffer();
                const auto& cs_program = liverpool->GetCsRegs();
                const auto lds_size = cs_program.SharedMemSize() * cs_program.NumWorkgroups();
                const auto [data, offset] = lds_buffer.Map(lds_size, alignment);
                std::memset(data, 0, lds_size);
                lds_buffer.Commit();
                buffer_infos.emplace_back(lds_buffer.Handle(), offset, lds_size);
            } else {
                UNREACHABLE_MSG("Unexpected buffer type {}", u32(desc.buffer_type));
            }
        } else {
            const auto vsharp = desc.GetSharp(stage);
            if (vsharp.base_address == 0 || vsharp.GetSize() == 0) {
                buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
            } else {
                const u64 size = memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize());
                if (size != vsharp.GetSize()) {
                    LOG_ERROR(Render, "Clamped size from {} to {} for stage {:#x}",
                              vsharp.GetSize(), size, stage.pgm_hash);
                }
                const auto [buffer, offset] = buffer_cache.ObtainBuffer(
                    vsharp.base_address, size, desc.is_written, desc.is_formatted);
                const u64 offset_aligned = Common::AlignDown(offset, alignment);
                const u64 adjust = offset - offset_aligned;
                if (adjust % 4 != 0) {
                    LOG_WARNING(Render_Vulkan, "Buffer binding in shader {:#x} isn't dword aligned",
                                stage.pgm_hash);
                }
                push_data.AddOffset(binding.buffer, adjust);
                buffer_infos.emplace_back(buffer->Handle(), offset_aligned, size + adjust);
                if (buffer != &buffer_cache.GetStreamBuffer()) {
                    bound_buffers.emplace_back(buffer, offset, size, src_access);
                    if (desc.is_written) {
                        // Raw storage-buffer writes can also make an aliased cached image stale.
                        texture_cache.InvalidateMemoryFromGPU(vsharp.base_address, size);
                    }
                    needs_barrier |= runtime.IsBufferAccessed(buffer, offset, size, desc.is_written);
                }
            }
        }

        auto& set_write = set_writes[set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eStorageBuffer;
        set_write.pBufferInfo = &buffer_infos.back();
        ++binding.buffer;
    }
}

void Rasterizer::BindTextures(const Shader::Info& stage, Shader::Backend::Bindings& binding) {
    const u32 first_image_idx = image_infos.size();
    // To emulate storing to explicit mip levels, build a descriptor array with each mip level.
    boost::container::small_vector<u32, 8> image_descriptor_array_sizes;

    const u64 current_tick = scheduler.CurrentTick();
    u32 num_images{};
    for (const auto& image_desc : stage.images) {
        if (image_desc.IsDynamicTable()) {
            const u32 num_bindings = image_desc.NumBindings(stage);
            const auto table_vsharp = image_desc.GetDynamicTable(stage);
            const VAddr table_addr = table_vsharp.base_address;
            const u32 stride =
                image_desc.dynamic_table_stride ? image_desc.dynamic_table_stride : sizeof(AmdGpu::Image);
            const DynTableCacheKey cache_key{
                .addr = table_addr,
                .stride = stride,
                .field_off = image_desc.dynamic_table_field_offset,
                .num_bindings = num_bindings,
                .indirect = image_desc.dynamic_table_indirect_ptr,
            };
            auto [cache_it, inserted] = g_dyn_table_cache.try_emplace(cache_key);
            if (inserted) {
                const u64 table_bytes = static_cast<u64>(num_bindings) * stride;
                const u64 avail_bytes =
                    table_addr != 0 ? memory->ClampRangeSize(table_addr, table_bytes) : 0;
                const u32 avail =
                    std::min<u32>(num_bindings, static_cast<u32>(avail_bytes / stride));
                cache_it->second.avail_entries = avail;
                if (avail > 0) {
                    if (buffer_cache.IsRegionGpuModified(table_addr, avail_bytes)) {
                        buffer_cache.ReadMemory(table_addr, avail_bytes, false, true);
                    }
                    if (!image_desc.dynamic_table_indirect_ptr) {
                        memory->CopySparseMemory(
                            table_addr, reinterpret_cast<u8*>(cache_it->second.tsharps.data()),
                            avail * sizeof(AmdGpu::Image));
                    } else {
                        const u32 field_off = image_desc.dynamic_table_field_offset;
                        for (u32 i = 0; i < avail; ++i) {
                            u64 tsharp_ptr = 0;
                            memory->CopySparseMemory(
                                table_addr + static_cast<u64>(i) * stride + field_off,
                                reinterpret_cast<u8*>(&tsharp_ptr), sizeof(tsharp_ptr));
                            tsharp_ptr &= 0xFFFFFFFFFFFFULL;
                            if (tsharp_ptr != 0 &&
                                memory->IsValidGpuMapping(tsharp_ptr, sizeof(AmdGpu::Image))) {
                                memory->CopySparseMemory(
                                    tsharp_ptr,
                                    reinterpret_cast<u8*>(&cache_it->second.tsharps[i]),
                                    sizeof(AmdGpu::Image));
                            }
                        }
                    }
                }
            }
            const u32 avail_entries = cache_it->second.avail_entries;
            const auto& raw_tsharps = cache_it->second.tsharps;
            const auto expected_view =
                image_desc.GetSharp(stage).GetViewType(image_desc.is_array);
            u32 valid_count = 0;
            for (u32 i = 0; i < num_bindings; ++i) {
                auto& slot_bind = image_bindings[num_images++];
                slot_bind.cached_vk_view = VK_NULL_HANDLE;
                slot_bind.cache_slot = UINT32_MAX;
                auto& image_id = slot_bind.image_id;
                auto& desc = slot_bind.desc;
                desc.type = image_desc.is_written ? VideoCore::TextureCache::BindingType::Storage
                                                  : VideoCore::TextureCache::BindingType::Texture;
                if (i >= avail_entries) {
                    image_id = {};
                    continue;
                }
                const auto& entry_tsharp = raw_tsharps[i];
                const auto data_fmt = entry_tsharp.GetDataFmt();
                const auto num_fmt = entry_tsharp.GetNumberFmt();
                const bool depth_ok =
                    !image_desc.is_depth ||
                    (data_fmt == AmdGpu::DataFormat::Format32 &&
                     (num_fmt == AmdGpu::NumberFormat::Float ||
                      num_fmt == AmdGpu::NumberFormat::Uint)) ||
                    (data_fmt == AmdGpu::DataFormat::Format16 &&
                     num_fmt == AmdGpu::NumberFormat::Unorm);
                const bool type_ok = image_desc.is_depth || !AmdGpu::IsInteger(num_fmt);
                if (entry_tsharp.Address() == 0 ||
                    data_fmt == AmdGpu::DataFormat::FormatInvalid ||
                    !memory->IsValidGpuMapping(entry_tsharp.Address(), 0) ||
                    !magic_enum::enum_contains(data_fmt) || !magic_enum::enum_contains(num_fmt) ||
                    entry_tsharp.GetViewType(image_desc.is_array) != expected_view ||
                    !depth_ok || !type_ok) {
                    image_id = {};
                    continue;
                }
                std::construct_at(&desc, entry_tsharp, image_desc);
                image_id = texture_cache.FindImage(desc);
                auto* image = &texture_cache.GetImage(image_id);
                if (auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
                    image_id = depth_image_id;
                    image = &texture_cache.GetImage(image_id);
                }
                image->binding.is_bound = 1u;
                ++valid_count;
            }
            image_descriptor_array_sizes.push_back(num_bindings);
            if (std::getenv("SHADPS4_RESOURCE_AUDIT") != nullptr) {
                static std::set<std::array<u64, 4>> logged_tables;
                if (logged_tables.size() < 256 &&
                    logged_tables
                        .insert({stage.pgm_hash, table_addr,
                                 (static_cast<u64>(image_desc.dynamic_table_indirect_ptr) << 32) |
                                     image_desc.dynamic_table_field_offset,
                                 valid_count})
                        .second) {
                    LOG_WARNING(Render_Vulkan,
                                "Dynamic table bind stage={} shader={:#x} addr={:#x} "
                                "indirect={} stride={} off={} entries={}/{} valid={}",
                                stage.hw_stage, stage.pgm_hash, table_addr,
                                image_desc.dynamic_table_indirect_ptr, stride,
                                image_desc.dynamic_table_field_offset, avail_entries,
                                num_bindings, valid_count);
                }
            }
            continue;
        }
        const auto tsharp = image_desc.GetSharp(stage);
        const Shader::MipStorageFallbackMode mip_fallback_mode = image_desc.mip_fallback_mode;
        const u32 num_bindings = image_desc.NumBindings(stage);

        if (mip_fallback_mode == Shader::MipStorageFallbackMode::None && num_bindings == 1) {
            std::array<u64, 4> raw{};
            std::memcpy(raw.data(), &tsharp, sizeof(raw));
            const u32 flags = (static_cast<u32>(image_desc.is_depth) << 0) |
                              (static_cast<u32>(image_desc.is_written) << 1) |
                              (static_cast<u32>(image_desc.is_array) << 2);
            const u32 slot = HashImageDescKey(raw, flags);
            auto& entry = g_image_desc_cache[slot];
            if (entry.valid && entry.flags == flags && entry.raw == raw) {
                auto& bind_slot = image_bindings[num_images++];
                if (auto* cached_img = texture_cache.TryGetValidImage(
                        entry.cached_image_id, entry.cached_image_uid, current_tick);
                    cached_img != nullptr && !cached_img->depth_id) {
                    bind_slot.image_id = entry.cached_image_id;
                    bind_slot.desc.type = entry.desc.type;
                    bind_slot.cached_range = entry.desc.view_info.range;
                    bind_slot.cache_slot = slot;
                    if (!image_desc.is_written && entry.cached_backing == cached_img->backing &&
                        (cached_img->backing->num_samples > 1) ==
                            (cached_img->info.num_samples > 1)) {
                        bind_slot.cached_vk_view = entry.cached_vk_view;
                    } else {
                        bind_slot.desc = entry.desc;
                        bind_slot.cached_vk_view = VK_NULL_HANDLE;
                    }
                    if (cached_img->binding.is_bound) {
                        cached_img->binding.force_general |= image_desc.is_written;
                    }
                    cached_img->binding.is_bound = 1u;
                    image_descriptor_array_sizes.push_back(1);
                    continue;
                }
                bind_slot.desc = entry.desc;
                bind_slot.cached_vk_view = VK_NULL_HANDLE;
                bind_slot.cache_slot = slot;
                auto& image_id = bind_slot.image_id;
                image_id = texture_cache.FindImage(bind_slot.desc);
                auto* image = &texture_cache.GetImage(image_id);
                if (auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
                    image_id = depth_image_id;
                    image = &texture_cache.GetImage(image_id);
                    bind_slot.cache_slot = UINT32_MAX;
                } else if (image->info.guest_address == bind_slot.desc.info.guest_address &&
                           !image->depth_id) {
                    entry.desc = bind_slot.desc;
                    entry.cached_image_id = image_id;
                    entry.cached_image_uid = image->image_uid;
                    entry.cached_backing = nullptr;
                    entry.cached_vk_view = VK_NULL_HANDLE;
                } else {
                    bind_slot.cache_slot = UINT32_MAX;
                }
                bind_slot.cached_range = bind_slot.desc.view_info.range;
                if (image->binding.is_bound) {
                    image->binding.force_general |= image_desc.is_written;
                }
                image->binding.is_bound = 1u;
                image_descriptor_array_sizes.push_back(1);
                continue;
            }
        }

        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        if (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid) {
            auto& bind_slot = image_bindings[num_images++];
            bind_slot.image_id = {};
            bind_slot.cached_vk_view = VK_NULL_HANDLE;
            bind_slot.cache_slot = UINT32_MAX;
            image_descriptor_array_sizes.push_back(1);
            continue;
        }

        if (!memory->IsValidGpuMapping(tsharp.Address(), 0) ||
            !magic_enum::enum_contains(data_fmt) || !magic_enum::enum_contains(num_fmt)) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid T# address={:#x}, pitch={}, width={}, "
                        "data_format={}, num_format={}",
                        tsharp.Address(), tsharp.pitch, tsharp.width, static_cast<u32>(data_fmt),
                        static_cast<u32>(num_fmt));
            auto& bind_slot = image_bindings[num_images++];
            bind_slot.image_id = {};
            bind_slot.cached_vk_view = VK_NULL_HANDLE;
            bind_slot.cache_slot = UINT32_MAX;
            image_descriptor_array_sizes.push_back(1);
            continue;
        }

        for (auto i = 0; i < num_bindings; i++) {
            auto& bind_slot = image_bindings[num_images++];
            bind_slot.cached_vk_view = VK_NULL_HANDLE;
            bind_slot.cache_slot = UINT32_MAX;
            auto& image_id = bind_slot.image_id;
            auto& desc = bind_slot.desc;
            MakeCachedImageDesc(desc, tsharp, image_desc);

            if (mip_fallback_mode == Shader::MipStorageFallbackMode::ConstantIndex) {
                ASSERT(num_bindings == 1);
                desc.view_info.range.base.level += image_desc.constant_mip_index;
                desc.view_info.range.extent.levels = 1;
            } else if (mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex) {
                desc.view_info.range.base.level += i;
                desc.view_info.range.extent.levels = 1;
            }

            image_id = texture_cache.FindImage(desc);
            auto* image = &texture_cache.GetImage(image_id);
            if (auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
                // If this image has an associated depth image, it's a stencil attachment.
                // Redirect the access to the actual depth-stencil buffer.
                image_id = depth_image_id;
                image = &texture_cache.GetImage(image_id);
            } else if (mip_fallback_mode == Shader::MipStorageFallbackMode::None &&
                       num_bindings == 1 && image->info.guest_address == desc.info.guest_address &&
                       !image->depth_id) {
                std::array<u64, 4> raw{};
                std::memcpy(raw.data(), &tsharp, sizeof(raw));
                const u32 flags = (static_cast<u32>(image_desc.is_depth) << 0) |
                                  (static_cast<u32>(image_desc.is_written) << 1) |
                                  (static_cast<u32>(image_desc.is_array) << 2);
                const u32 slot = HashImageDescKey(raw, flags);
                auto& entry = g_image_desc_cache[slot];
                if (entry.valid && entry.flags == flags && entry.raw == raw) {
                    entry.desc = desc;
                    entry.cached_image_id = image_id;
                    entry.cached_image_uid = image->image_uid;
                    entry.cached_backing = nullptr;
                    entry.cached_vk_view = VK_NULL_HANDLE;
                    bind_slot.cache_slot = slot;
                }
            }
            bind_slot.cached_range = desc.view_info.range;
            if (image->binding.is_bound) {
                // The image is already bound. In case if it is about to be used as storage we
                // need to force general layout on it.
                image->binding.force_general |= image_desc.is_written;
            }
            image->binding.is_bound = 1u;
        }

        image_descriptor_array_sizes.push_back(num_bindings);
    }

    // Second pass to re-bind images that were updated after binding
    for (u32 i = 0; i < num_images; ++i) {
        auto& bind_slot = image_bindings[i];
        auto& image_id = bind_slot.image_id;
        auto& desc = bind_slot.desc;
        bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        if (!image_id) {
            image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        } else {
            if (auto& old_image = texture_cache.GetImage(image_id);
                old_image.binding.needs_rebind) {
                old_image.binding = {};
                if (bind_slot.cached_vk_view != VK_NULL_HANDLE &&
                    bind_slot.cache_slot != UINT32_MAX) {
                    desc = g_image_desc_cache[bind_slot.cache_slot].desc;
                }
                bind_slot.cached_vk_view = VK_NULL_HANDLE;
                image_id = texture_cache.FindImage(desc);
                bind_slot.cached_range = desc.view_info.range;
            }

            bound_images.emplace_back(image_id);

            auto& image = texture_cache.GetImage(image_id);
            vk::ImageView vk_view = bind_slot.cached_vk_view;
            const auto& view_range =
                (vk_view != VK_NULL_HANDLE) ? bind_slot.cached_range : desc.view_info.range;
            if (!is_storage && vk_view != VK_NULL_HANDLE) {
                texture_cache.UpdateImage(image_id);
            } else {
                auto& image_view = texture_cache.FindTexture(image_id, desc);
                vk_view = *image_view.image_view;
                if (!is_storage && bind_slot.cache_slot != UINT32_MAX) {
                    auto& entry = g_image_desc_cache[bind_slot.cache_slot];
                    if (entry.valid && entry.cached_image_id == image_id &&
                        entry.cached_image_uid == image.image_uid) {
                        entry.cached_backing = image.backing;
                        entry.cached_vk_view = vk_view;
                    }
                }
            }
            const auto binding = image.binding;

            // The image is either bound as storage in a separate descriptor or bound as render
            // target in feedback loop. Depth images are excluded because they can't be bound as
            // storage and feedback loop doesn't make sense for them
            if ((binding.force_general || binding.is_target) && !image.info.props.is_depth) {
                if (instance.IsAttachmentFeedbackLoopLayoutSupported() && image.binding.is_target) {
                    needs_barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT,
                        vk::PipelineStageFlagBits2::eAllGraphics, vk::AccessFlagBits2::eShaderRead);
                } else {
                    needs_barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                        view_range);
                }
            } else {
                if (is_storage) {
                    needs_barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                        view_range);
                } else {
                    const auto new_layout = image.info.props.is_depth
                                                ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                                : vk::ImageLayout::eShaderReadOnlyOptimal;
                    const auto* backing = image.backing;
                    if (backing->state.layout != new_layout ||
                        backing->state.access_mask != vk::AccessFlagBits2::eShaderRead ||
                        !backing->subresource_states.empty()) {
                        needs_barrier |= runtime.Transit(
                            &image, new_layout, vk::PipelineStageFlagBits2::eAllCommands,
                            vk::AccessFlagBits2::eShaderRead, view_range);
                    }
                }
            }
            image.usage.storage |= is_storage;
            image.usage.texture |= !is_storage;

            image_infos.emplace_back(VK_NULL_HANDLE, vk_view, image.backing->state.layout);
        }
    }

    u32 image_info_idx = first_image_idx;
    u32 image_binding_idx = 0;
    for (u32 desc_idx = 0; desc_idx < image_descriptor_array_sizes.size(); ++desc_idx) {
        const u32 array_size = image_descriptor_array_sizes[desc_idx];
        const bool is_storage = stage.images[desc_idx].is_written;
        auto& set_write = set_writes[set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = array_size;
        set_write.descriptorType =
            is_storage ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage;
        set_write.pImageInfo = &image_infos[image_info_idx];

        image_info_idx += array_size;
        image_binding_idx += array_size;
        binding.unified += array_size;
    }

    for (const auto& sampler : stage.samplers) {
        auto ssharp = sampler.GetSharp(stage);
        if (!ssharp.Valid() || (ssharp.border_color_type.Value() == AmdGpu::BorderColor::Custom &&
                                liverpool->regs.ta_bc_base.Address() == 0)) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid S# max_aniso={}, filter_mode={}, mip_filter={}, "
                        "border_color_type={}, border_color_base={:#x}",
                        static_cast<u32>(ssharp.max_aniso.Value()),
                        static_cast<u32>(ssharp.filter_mode.Value()),
                        static_cast<u32>(ssharp.mip_filter.Value()),
                        static_cast<u32>(ssharp.border_color_type.Value()),
                        liverpool->regs.ta_bc_base.Address());
            ssharp = AmdGpu::Sampler{};
        }
        const auto vk_sampler =
            texture_cache.GetSampler(ssharp, liverpool->regs.ta_bc_base, sampler.is_depth);
        image_infos.emplace_back(vk_sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        auto& set_write = set_writes[set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eSampler;
        set_write.pImageInfo = &image_infos.back();
    }
}

RenderState Rasterizer::BeginRendering(const GraphicsPipeline* pipeline) {
    attachment_feedback_loop = false;
    const auto& regs = liverpool->regs;
    const auto& key = pipeline->GetGraphicsKey();
    RenderState state;
    state.width = instance.GetMaxFramebufferWidth();
    state.height = instance.GetMaxFramebufferHeight();
    state.num_layers = std::numeric_limits<u16>::max();
    state.num_color_attachments = std::bit_width(key.mrt_mask);
    for (auto cb = 0u; cb < state.num_color_attachments; ++cb) {
        auto& cb_binding = cb_descs[cb];
        auto& image_id = cb_binding.image_id;
        auto& desc = cb_binding.desc;
        if (!image_id) {
            state.color_attachments[cb] = {};
            continue;
        }
        auto* image = &texture_cache.GetImage(image_id);
        if (image->binding.needs_rebind) {
            image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
            image = &texture_cache.GetImage(image_id);
        }
        texture_cache.UpdateImage(image_id);
        runtime.SetBackingSamples(image, key.color_samples[cb]);
        const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
        const auto slice = image_view.info.range.base.layer;
        const auto mip = image_view.info.range.base.level;

        const auto& col_buf = regs.color_buffers[cb];
        const bool is_clear = texture_cache.IsMetaCleared(col_buf.CmaskAddress(), slice);
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);

        if (image->binding.is_bound) {
            ASSERT_MSG(!image->binding.force_general,
                       "Having image both as storage and render target is unsupported");
            runtime.FlushBarriers();
            needs_barrier |=
                runtime.Transit(image,
                                instance.IsAttachmentFeedbackLoopLayoutSupported()
                                    ? vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT
                                    : vk::ImageLayout::eGeneral,
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                vk::AccessFlagBits2::eColorAttachmentWrite |
                                    vk::AccessFlagBits2::eColorAttachmentRead);
            attachment_feedback_loop = true;
        } else {
            constexpr auto cb_access = vk::AccessFlagBits2::eColorAttachmentWrite |
                                       vk::AccessFlagBits2::eColorAttachmentRead;
            const auto* backing = image->backing;
            if (backing->state.layout != vk::ImageLayout::eColorAttachmentOptimal ||
                backing->state.access_mask != cb_access || !backing->subresource_states.empty()) {
                needs_barrier |= runtime.Transit(image, vk::ImageLayout::eColorAttachmentOptimal,
                                                 vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                                 cb_access, desc.view_info.range);
            }
        }

        state.width = std::min<u32>(state.width, std::max(image->info.size.width >> mip, 1u));
        state.height = std::min<u32>(state.height, std::max(image->info.size.height >> mip, 1u));
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        const auto clear_value =
            is_clear ? LiverpoolToVK::ColorBufferClearValue(col_buf) : vk::ClearValue{};
        auto& attachment = state.color_attachments[cb];
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image->backing->state.layout;
        attachment.clear_value = clear_value.color.uint32;
        attachment.is_clear = is_clear;

        image->usage.render_target = 1u;
    }
    for (u32 cb = state.num_color_attachments; cb < state.color_attachments.size(); ++cb) {
        state.color_attachments[cb] = {};
    }

    if (auto image_id = db_desc.image_id; image_id) {
        auto& desc = db_desc.desc;
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& image_view = texture_cache.FindDepthTarget(image_id, desc);
        auto& image = texture_cache.GetImage(image_id);

        const auto slice = image_view.info.range.base.layer;
        const bool is_depth_clear =
            (regs.depth_render_control.depth_clear_enable && regs.depth_control.depth_enable &&
             regs.depth_control.depth_write_enable) ||
            texture_cache.IsMetaCleared(htile_address, slice);
        const bool is_stencil_clear = regs.depth_render_control.stencil_clear_enable;
        texture_cache.TouchMeta(htile_address, slice, false);
        ASSERT(desc.view_info.range.extent.levels == 1 && !image.binding.needs_rebind);

        const bool has_stencil = image.info.props.has_stencil;
        // Stencil writes can be enabled while depth writes are off.
        const bool stencil_write =
            has_stencil && regs.depth_control.stencil_enable && !desc.view_info.is_storage;
        const auto new_layout = desc.view_info.is_storage
                                    ? has_stencil ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                                  : vk::ImageLayout::eDepthAttachmentOptimal
                                : stencil_write
                                    ? vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal
                                : has_stencil ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                              : vk::ImageLayout::eDepthReadOnlyOptimal;
        needs_barrier |= runtime.Transit(&image, new_layout,
                                         vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                             vk::PipelineStageFlagBits2::eLateFragmentTests,
                                         vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                                             vk::AccessFlagBits2::eDepthStencilAttachmentRead,
                                         desc.view_info.range);

        state.width = std::min<u32>(state.width, image.info.size.width);
        state.height = std::min<u32>(state.height, image.info.size.height);
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        auto& attachment = state.depth_stencil_attachment;
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image.backing->state.layout;
        attachment.clear_value = {};
        attachment.is_clear = 0;

        if (regs.depth_buffer.DepthValid()) {
            attachment.clear_value[0] = is_depth_clear ? std::bit_cast<u32>(regs.depth_clear) : 0u;
            attachment.has_depth = true;
            attachment.depth_clear = is_depth_clear;
        }
        if (regs.depth_buffer.StencilValid()) {
            attachment.clear_value[1] = is_stencil_clear ? regs.stencil_clear : 0u;
            attachment.has_stencil = true;
            attachment.stencil_clear = is_stencil_clear;
        }

        image.usage.depth_target = true;
    } else {
        state.depth_stencil_attachment = {};
    }

    if (state.num_layers == std::numeric_limits<u16>::max()) {
        state.num_layers = 1;
    }

    return state;
}

void Rasterizer::Resolve() {
    const auto& mrt0_hint = liverpool->last_cb_extent[0];
    const auto& mrt1_hint = liverpool->last_cb_extent[1];
    VideoCore::TextureCache::ImageDesc mrt0_desc{liverpool->regs.color_buffers[0], mrt0_hint};
    VideoCore::TextureCache::ImageDesc mrt1_desc{liverpool->regs.color_buffers[1], mrt1_hint};
    auto& mrt0_image = texture_cache.GetImage(texture_cache.FindImage(mrt0_desc, true));
    auto& mrt1_image = texture_cache.GetImage(texture_cache.FindImage(mrt1_desc, true));

    ScopeMarkerBegin(fmt::format("Resolve:MRT0={:#x}:MRT1={:#x}",
                                 liverpool->regs.color_buffers[0].Address(),
                                 liverpool->regs.color_buffers[1].Address()));
    runtime.ResolveImage(&mrt0_image, &mrt1_image, mrt0_desc.view_info.range,
                         mrt1_desc.view_info.range);
    ScopeMarkerEnd();
}

void Rasterizer::DepthStencilCopy(bool is_depth, bool is_stencil) {
    auto& regs = liverpool->regs;

    auto read_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), liverpool->last_db_extent, false);
    auto write_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), liverpool->last_db_extent, true);

    auto& read_image = texture_cache.GetImage(texture_cache.FindImage(read_desc));
    const auto write_id = texture_cache.FindImage(write_desc);
    auto& write_image = texture_cache.GetImage(write_id);
    // The copy destination is never bound as a target, so its stencil plane is linked here.
    texture_cache.AssociateStencil(write_id, write_desc.info);

    VideoCore::SubresourceRange sub_range;
    sub_range.base.layer = liverpool->regs.depth_view.slice_start;
    sub_range.extent.layers = liverpool->regs.depth_view.NumSlices() - sub_range.base.layer;

    ScopeMarkerBegin(fmt::format(
        "DepthStencilCopy:DR={:#x}:SR={:#x}:DW={:#x}:SW={:#x}", regs.depth_buffer.DepthAddress(),
        regs.depth_buffer.StencilAddress(), regs.depth_buffer.DepthWriteAddress(),
        regs.depth_buffer.StencilWriteAddress()));

    runtime.CopyDepthStencil(&read_image, &write_image, sub_range);

    ScopeMarkerEnd();
}

void Rasterizer::FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds) {
    ASSERT_MSG(address % 4 == 0 && num_bytes % 4 == 0,
               "FillBuffer address and size must be a multiple of 4 bytes");
    if (!is_gds) {
        texture_cache.ClearMeta(address);
        if (!buffer_cache.IsRegionGpuModified(address, num_bytes)) {
            u32* buffer = std::bit_cast<u32*>(address);
            std::fill(buffer, buffer + (num_bytes / sizeof(u32)), value);
            return;
        }
    }
    const auto [buffer, offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (is_gds) {
            return {buffer_cache.GetGdsBuffer(), address};
        }
        return buffer_cache.ObtainBuffer(address, num_bytes, true);
    }();
    runtime.FillBuffer(buffer, offset, num_bytes, value);
}

void Rasterizer::CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds) {
    if (!dst_gds && !buffer_cache.IsRegionGpuModified(dst, num_bytes)) {
        if (!src_gds && !buffer_cache.IsRegionGpuModified(src, num_bytes) &&
            !texture_cache.FindImageFromRange(src, num_bytes)) {
            // Both buffers were not transferred to GPU yet. Can safely copy in host memory.
            std::memcpy(std::bit_cast<void*>(dst), std::bit_cast<void*>(src), num_bytes);
            return;
        }
    }
    texture_cache.InvalidateMemoryFromGPU(dst, num_bytes);
    const auto* gds_buffer = buffer_cache.GetGdsBuffer();
    const auto [src_buffer, src_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (src_gds) {
            return {gds_buffer, src};
        }
        return buffer_cache.ObtainBuffer(src, num_bytes, false, true);
    }();
    const auto [dst_buffer, dst_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (dst_gds) {
            return {gds_buffer, dst};
        }
        return buffer_cache.ObtainBuffer(dst, num_bytes, true, true);
    }();
    const vk::BufferCopy copy = {
        .srcOffset = src_offset,
        .dstOffset = dst_offset,
        .size = num_bytes,
    };
    runtime.CopyBuffer(src_buffer, dst_buffer, std::span{&copy, 1});
}

u32 Rasterizer::ReadDataFromGds(u32 gds_offset) {
    auto* gds_buf = buffer_cache.GetGdsBuffer();
    u32 value;
    std::memcpy(&value, gds_buf->mapped_data.data() + gds_offset, sizeof(u32));
    return value;
}

bool Rasterizer::InvalidateMemory(VAddr addr, u64 size, bool assume_locks) {
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.InvalidateMemory(addr, size, assume_locks);
    texture_cache.InvalidateMemory(addr, size);
    return true;
}

bool Rasterizer::ReadMemory(VAddr addr, u64 size, bool assume_locks) {
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.ReadMemory(addr, size, false, assume_locks);
    return true;
}

bool Rasterizer::IsMapped(VAddr addr, u64 size) {
    if (size == 0) {
        // There is no memory, so not mapped.
        return false;
    }
    if (static_cast<u64>(addr) > std::numeric_limits<u64>::max() - size) {
        // Memory range wrapped the address space, cannot be mapped.
        return false;
    }
    const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);

    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    return boost::icl::contains(mapped_ranges, range);
}

void Rasterizer::MapMemory(VAddr addr, u64 size) {
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges += decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::RegisterMemory(VAddr addr, u64 size) {
    page_manager.OnGpuMap(addr, size);
}

void Rasterizer::UnmapMemory(VAddr addr, u64 size) {
    buffer_cache.InvalidateMemory(addr, size);
    texture_cache.UnmapMemory(addr, size);
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges -= decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::UpdateDynamicState(const GraphicsPipeline* pipeline, const bool is_indexed) const {
    UpdateViewportScissorState();
    UpdateDepthStencilState();
    UpdatePrimitiveState(is_indexed);
    UpdateRasterizationState();
    UpdateColorBlendingState(pipeline);

    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.Commit(instance, scheduler.CommandBuffer());

    const u32 num_samples = pipeline->GetGraphicsKey().num_samples;
    struct SampleLocCache {
        vk::CommandBuffer cmdbuf{};
        vk::SampleCountFlagBits vk_samples{};
        std::array<u32, 16> raw_words{};
        std::array<vk::SampleLocationEXT, 64> locs{};
        u32 count{};
        u32 grid_w{};
        u32 grid_h{};
        bool active{};
    };
    static thread_local SampleLocCache sl_cache{};
    if (num_samples > 1) {
        const auto vk_samples = LiverpoolToVK::NumSamples(
            num_samples, instance.GetColorSampleCounts() & instance.GetDepthSampleCounts());
        if (instance.IsSampleLocationsSupported(vk_samples)) {
            const auto& regs = liverpool->regs;
            std::array<u32, 16> cur_words;
            std::memcpy(&cur_words[0], regs.aa_sample_locs_pixel_x0y0, 16);
            std::memcpy(&cur_words[4], regs.aa_sample_locs_pixel_x1y0, 16);
            std::memcpy(&cur_words[8], regs.aa_sample_locs_pixel_x0y1, 16);
            std::memcpy(&cur_words[12], regs.aa_sample_locs_pixel_x1y1, 16);
            const auto cmdbuf = scheduler.CommandBuffer();
            const bool params_changed =
                sl_cache.vk_samples != vk_samples || sl_cache.raw_words != cur_words;
            if (params_changed) {
                const auto& props = instance.GetSampleLocationsProperties();
                const float min_c = props.sampleLocationCoordinateRange[0];
                const float max_c = props.sampleLocationCoordinateRange[1];
                const u32 sample_count = static_cast<u32>(vk_samples);
                const u32 grid_w = std::min(props.maxSampleLocationGridSize.width, 2u);
                const u32 grid_h = std::min(props.maxSampleLocationGridSize.height, 2u);
                u32 idx = 0;
                for (u32 py = 0; py < grid_h; ++py) {
                    for (u32 px = 0; px < grid_w; ++px) {
                        const u32 p = py * 2u + px;
                        for (u32 s = 0; s < sample_count; ++s) {
                            const u32 word = cur_words[p * 4u + (s >> 2)];
                            const u32 shift = (s & 3u) * 8u;
                            const s32 sx = static_cast<s8>((word >> shift) << 4) >> 4;
                            const s32 sy = static_cast<s8>((word >> (shift + 4)) << 4) >> 4;
                            sl_cache.locs[idx++] = vk::SampleLocationEXT{
                                .x = std::clamp(0.5f + static_cast<float>(sx) / 16.0f, min_c,
                                                max_c),
                                .y = std::clamp(0.5f + static_cast<float>(sy) / 16.0f, min_c,
                                                max_c),
                            };
                        }
                    }
                }
                sl_cache.vk_samples = vk_samples;
                sl_cache.raw_words = cur_words;
                sl_cache.count = idx;
                sl_cache.grid_w = grid_w;
                sl_cache.grid_h = grid_h;
            }
            if (!sl_cache.active || sl_cache.cmdbuf != cmdbuf || params_changed) {
                const vk::SampleLocationsInfoEXT sl_info = {
                    .sampleLocationsPerPixel = vk_samples,
                    .sampleLocationGridSize = {sl_cache.grid_w, sl_cache.grid_h},
                    .sampleLocationsCount = sl_cache.count,
                    .pSampleLocations = sl_cache.locs.data(),
                };
                cmdbuf.setSampleLocationsEXT(sl_info);
                sl_cache.cmdbuf = cmdbuf;
                sl_cache.active = true;
            }
        } else {
            sl_cache.active = false;
        }
    } else {
        sl_cache.active = false;
    }
}

void Rasterizer::UpdateViewportScissorState() const {
    const auto& regs = liverpool->regs;

    const auto combined_scissor_value_tl = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::max({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const auto combined_scissor_value_br = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::min({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const bool enable_offset = !regs.window_scissor.window_offset_disable;

    AmdGpu::Scissor scsr{};
    scsr.top_left_x = combined_scissor_value_tl(
        regs.screen_scissor.top_left_x, s16(regs.window_scissor.top_left_x),
        s16(regs.generic_scissor.top_left_x),
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.top_left_y = combined_scissor_value_tl(
        regs.screen_scissor.top_left_y, s16(regs.window_scissor.top_left_y),
        s16(regs.generic_scissor.top_left_y),
        enable_offset ? regs.window_offset.window_y_offset : 0);
    scsr.bottom_right_x = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_x, regs.window_scissor.bottom_right_x,
        regs.generic_scissor.bottom_right_x,
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.bottom_right_y = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_y, regs.window_scissor.bottom_right_y,
        regs.generic_scissor.bottom_right_y,
        enable_offset ? regs.window_offset.window_y_offset : 0);

    boost::container::static_vector<vk::Viewport, AmdGpu::NUM_VIEWPORTS> viewports;
    boost::container::static_vector<vk::Rect2D, AmdGpu::NUM_VIEWPORTS> scissors;

    if (regs.polygon_control.enable_window_offset &&
        (regs.window_offset.window_x_offset != 0 || regs.window_offset.window_y_offset != 0)) {
        LOG_ERROR(Render_Vulkan,
                  "PA_SU_SC_MODE_CNTL.VTX_WINDOW_OFFSET_ENABLE support is not yet implemented.");
    }

    const auto& vp_ctl = regs.viewport_control;
    for (u32 i = 0; i < AmdGpu::NUM_VIEWPORTS; i++) {
        const auto& vp = regs.viewports[i];
        const auto& vp_d = regs.viewport_depths[i];
        if (vp.xscale == 0) {
            continue;
        }

        const auto zoffset = vp_ctl.zoffset_enable ? vp.zoffset : 0.f;
        const auto zscale = vp_ctl.zscale_enable ? vp.zscale : 1.f;

        vk::Viewport viewport{};

        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_pipeline_graphics.c#L688-689
        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_cmd_buffer.c#L3103-3109
        // When the clip space is ranged [-1...1], the zoffset is centered.
        // By reversing the above viewport calculations, we get the following:
        if (regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW) {
            viewport.minDepth = zoffset - zscale;
            viewport.maxDepth = zoffset + zscale;
        } else {
            viewport.minDepth = zoffset;
            viewport.maxDepth = zoffset + zscale;
        }

        if (!instance.IsDepthRangeUnrestrictedSupported()) {
            // Unrestricted depth range not supported by device. Restrict to valid range.
            viewport.minDepth = std::max(viewport.minDepth, 0.f);
            viewport.maxDepth = std::min(viewport.maxDepth, 1.f);
        }

        if (regs.IsClipDisabled()) {
            // In case if clipping is disabled we patch the shader to convert vertex position
            // from screen space coordinates to NDC by defining a render space as full hardware
            // window range [0..16383, 0..16383] and setting the viewport to its size.
            viewport.x = 0.f;
            viewport.y = 0.f;
            viewport.width = float(std::min<u32>(instance.GetMaxViewportWidth(), 16_KB));
            viewport.height = float(std::min<u32>(instance.GetMaxViewportHeight(), 16_KB));
        } else {
            const auto xoffset = vp_ctl.xoffset_enable ? vp.xoffset : 0.f;
            const auto xscale = vp_ctl.xscale_enable ? vp.xscale : 1.f;
            const auto yoffset = vp_ctl.yoffset_enable ? vp.yoffset : 0.f;
            const auto yscale = vp_ctl.yscale_enable ? vp.yscale : 1.f;

            viewport.x = xoffset - xscale;
            viewport.y = yoffset - yscale;
            viewport.width = xscale * 2.0f;
            viewport.height = yscale * 2.0f;
        }

        viewports.push_back(viewport);

        auto vp_scsr = scsr;
        if (regs.mode_control.vport_scissor_enable) {
            vp_scsr.top_left_x =
                std::max(vp_scsr.top_left_x, s16(regs.viewport_scissors[i].top_left_x));
            vp_scsr.top_left_y =
                std::max(vp_scsr.top_left_y, s16(regs.viewport_scissors[i].top_left_y));
            vp_scsr.bottom_right_x = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_x),
                                              regs.viewport_scissors[i].bottom_right_x);
            vp_scsr.bottom_right_y = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_y),
                                              regs.viewport_scissors[i].bottom_right_y);
        }
        scissors.push_back({
            .offset = {vp_scsr.top_left_x, vp_scsr.top_left_y},
            .extent = {vp_scsr.GetWidth(), vp_scsr.GetHeight()},
        });
    }

    if (viewports.empty()) {
        // Vulkan requires providing at least one viewport.
        constexpr vk::Viewport empty_viewport = {
            .x = -1.0f,
            .y = -1.0f,
            .width = 1.0f,
            .height = 1.0f,
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
        constexpr vk::Rect2D empty_scissor = {
            .offset = {0, 0},
            .extent = {1, 1},
        };
        viewports.push_back(empty_viewport);
        scissors.push_back(empty_scissor);
    }

    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetViewports(viewports);
    dynamic_state.SetScissors(scissors);
}

void Rasterizer::UpdateDepthStencilState() const {
    const auto& regs = liverpool->regs;
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto depth_test_enabled =
        regs.depth_control.depth_enable && regs.depth_buffer.DepthValid();
    dynamic_state.SetDepthTestEnabled(depth_test_enabled);
    if (depth_test_enabled) {
        dynamic_state.SetDepthWriteEnabled(regs.depth_control.depth_write_enable &&
                                           !regs.depth_render_control.depth_clear_enable);
        dynamic_state.SetDepthCompareOp(LiverpoolToVK::CompareOp(regs.depth_control.depth_func));
    }

    const auto depth_bounds_test_enabled = regs.depth_control.depth_bounds_enable;
    dynamic_state.SetDepthBoundsTestEnabled(depth_bounds_test_enabled);
    if (depth_bounds_test_enabled) {
        dynamic_state.SetDepthBounds(regs.depth_bounds_min, regs.depth_bounds_max);
    }

    const auto depth_bias_enabled = regs.polygon_control.NeedsBias();
    dynamic_state.SetDepthBiasEnabled(depth_bias_enabled);
    if (depth_bias_enabled) {
        const bool front = regs.polygon_control.enable_polygon_offset_front;
        dynamic_state.SetDepthBias(
            front ? regs.poly_offset.front_offset : regs.poly_offset.back_offset,
            regs.poly_offset.depth_bias,
            (front ? regs.poly_offset.front_scale : regs.poly_offset.back_scale) / 16.f);
    }

    const auto stencil_test_enabled =
        regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid();
    dynamic_state.SetStencilTestEnabled(stencil_test_enabled);
    if (stencil_test_enabled) {
        const StencilOps front_ops{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_front),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_front),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_front),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_ref_func),
        };
        const StencilOps back_ops = regs.depth_control.backface_enable ? StencilOps{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_back),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_back),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_back),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_bf_func),
        } : front_ops;
        dynamic_state.SetStencilOps(front_ops, back_ops);

        const bool stencil_clear = regs.depth_render_control.stencil_clear_enable;
        const auto front = regs.stencil_ref_front;
        const auto back =
            regs.depth_control.backface_enable ? regs.stencil_ref_back : regs.stencil_ref_front;
        // GCN REPLACE_OP writes DB_STENCILREFMASK.STENCILOPVAL, so a face whose stencil ops
        // include ReplaceOp takes its Vulkan reference from op_val.
        const auto& sc = regs.stencil_control;
        const auto uses_op_val = [](AmdGpu::StencilFunc fail, AmdGpu::StencilFunc zpass,
                                    AmdGpu::StencilFunc zfail) {
            return fail == AmdGpu::StencilFunc::ReplaceOp ||
                   zpass == AmdGpu::StencilFunc::ReplaceOp ||
                   zfail == AmdGpu::StencilFunc::ReplaceOp;
        };
        const bool front_op =
            uses_op_val(sc.stencil_fail_front, sc.stencil_zpass_front, sc.stencil_zfail_front);
        const bool back_op =
            regs.depth_control.backface_enable
                ? uses_op_val(sc.stencil_fail_back, sc.stencil_zpass_back, sc.stencil_zfail_back)
                : front_op;
        const auto ref_conflict = [](AmdGpu::CompareFunc func, const AmdGpu::StencilRefMask& ref) {
            return func != AmdGpu::CompareFunc::Always && func != AmdGpu::CompareFunc::Never &&
                   ref.stencil_test_val != ref.stencil_op_val;
        };
        if ((front_op && ref_conflict(regs.depth_control.stencil_ref_func, front)) ||
            (back_op && regs.depth_control.backface_enable &&
             ref_conflict(regs.depth_control.stencil_bf_func, back))) {
            LOG_WARNING(Render_Vulkan, "Stencil test requires test_val while ReplaceOp requires "
                                       "op_val; the stencil test will use op_val");
        }
        dynamic_state.SetStencilReferences(front_op ? front.stencil_op_val : front.stencil_test_val,
                                           back_op ? back.stencil_op_val : back.stencil_test_val);
        dynamic_state.SetStencilWriteMasks(!stencil_clear ? front.stencil_write_mask : 0U,
                                           !stencil_clear ? back.stencil_write_mask : 0U);
        dynamic_state.SetStencilCompareMasks(front.stencil_mask, back.stencil_mask);
    }
}

void Rasterizer::UpdatePrimitiveState(const bool is_indexed) const {
    const auto& regs = liverpool->regs;
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto is_list_topology = [](const AmdGpu::PrimitiveType type) {
        const auto topology = LiverpoolToVK::PrimitiveType(type);
        return topology == vk::PrimitiveTopology::ePointList ||
               topology == vk::PrimitiveTopology::eLineList ||
               topology == vk::PrimitiveTopology::eTriangleList ||
               topology == vk::PrimitiveTopology::eLineListWithAdjacency ||
               topology == vk::PrimitiveTopology::eTriangleListWithAdjacency;
    };
    const auto is_patch_list_topology = [](const AmdGpu::PrimitiveType type) {
        // Quad and rect lists are emulated using tessellation.
        return type == AmdGpu::PrimitiveType::PatchPrimitive ||
               type == AmdGpu::PrimitiveType::QuadList || type == AmdGpu::PrimitiveType::RectList;
    };

    const auto prim_restart =
        (regs.enable_primitive_restart & 1) != 0 &&
        (instance.IsListRestartSupported() || !is_list_topology(regs.primitive_type)) &&
        (instance.IsPatchListRestartSupported() || !is_patch_list_topology(regs.primitive_type));
    ASSERT_MSG(!is_indexed || !prim_restart || regs.primitive_restart_index == 0xFFFF ||
                   regs.primitive_restart_index == 0xFFFFFFFF,
               "Primitive restart index other than -1 is not supported yet");

    const auto cull_mode = LiverpoolToVK::IsPrimitiveCulled(regs.primitive_type)
                               ? LiverpoolToVK::CullMode(regs.polygon_control.CullingMode())
                               : vk::CullModeFlagBits::eNone;
    const auto front_face = LiverpoolToVK::FrontFace(regs.polygon_control.front_face);

    dynamic_state.SetPrimitiveRestartEnabled(prim_restart);
    dynamic_state.SetRasterizerDiscardEnabled(regs.clipper_control.dx_rasterization_kill);
    dynamic_state.SetCullMode(cull_mode);
    dynamic_state.SetFrontFace(front_face);
}

void Rasterizer::UpdateRasterizationState() const {
    const auto& regs = liverpool->regs;
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetLineWidth(regs.line_control.Width());
}

void Rasterizer::UpdateColorBlendingState(const GraphicsPipeline* pipeline) const {
    const auto& regs = liverpool->regs;
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetBlendConstants(regs.blend_constants);
    dynamic_state.SetColorWriteMasks(pipeline->GetGraphicsKey().write_masks);
    dynamic_state.SetAttachmentFeedbackLoopEnabled(attachment_feedback_loop);
}

void Rasterizer::ScopeMarkerBegin(const std::string_view& str, bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopeMarkerEnd(bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.endDebugUtilsLabelEXT();
}

void Rasterizer::ScopedMarkerInsert(const std::string_view& str, bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                         bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
        .color = std::array<f32, 4>(
            {(f32)((color >> 16) & 0xff) / 255.0f, (f32)((color >> 8) & 0xff) / 255.0f,
             (f32)(color & 0xff) / 255.0f, (f32)((color >> 24) & 0xff) / 255.0f})});
}

std::thread::id Rasterizer::GetGpuCommandProcessorThread() {
    return liverpool->GetGpuCommandProcessorThread();
}

#ifdef __linux__
u32 Rasterizer::GetGpuCommandProcessorThreadId() {
    return liverpool->GetGpuCommandProcessorThreadId();
}
#endif

} // namespace Vulkan
