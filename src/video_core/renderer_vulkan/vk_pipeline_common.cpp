// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <boost/container/static_vector.hpp>

#include "shader_recompiler/resource.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_pipeline_common.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

Pipeline::Pipeline(const Instance& instance_, Scheduler& scheduler_, DescriptorHeap& desc_heap_,
                   const Shader::Profile& profile_, vk::PipelineCache pipeline_cache,
                   bool is_compute_ /*= false*/)
    : instance{instance_}, scheduler{scheduler_}, desc_heap{desc_heap_}, profile{profile_},
      is_compute{is_compute_} {}

Pipeline::~Pipeline() = default;

void Pipeline::BindResources(DescriptorWrites& set_writes,
                             const Shader::PushData& push_data) const {
    const auto cmdbuf = scheduler.CommandBuffer();
    const auto bind_point =
        IsCompute() ? vk::PipelineBindPoint::eCompute : vk::PipelineBindPoint::eGraphics;

    const auto stage_flags = IsCompute() ? vk::ShaderStageFlagBits::eCompute : AllGraphicsStageBits;
    cmdbuf.pushConstants(*pipeline_layout, stage_flags, 0u, sizeof(push_data), &push_data);

    // Bind descriptor set.
    if (set_writes.empty()) {
        return;
    }

    if (uses_push_descriptors) {
        cmdbuf.pushDescriptorSetKHR(bind_point, *pipeline_layout, 0, set_writes);
        return;
    }

    const auto desc_set = desc_heap.Commit(*desc_layout);
    for (auto& set_write : set_writes) {
        set_write.dstSet = desc_set;
    }
    instance.GetDevice().updateDescriptorSets(set_writes, {});
    cmdbuf.bindDescriptorSets(bind_point, *pipeline_layout, 0, desc_set, {});
}

void Pipeline::FillDrawBinds(DescriptorWrites& set_writes, const Shader::PushData& push_data,
                             RecordedDraw& draw) const {
    static_assert(sizeof(push_data) <= sizeof(draw.push_bytes));
    static_assert(RecordedDraw::MaxBufferInfos == Shader::NUM_BUFFERS);
    static_assert(RecordedDraw::MaxImageInfos == Shader::NUM_IMAGES);
    draw.layout = *pipeline_layout;
    draw.push_stages = AllGraphicsStageBits;
    draw.push_size = sizeof(push_data);
    std::memcpy(draw.push_bytes.data(), &push_data, sizeof(push_data));

    draw.writes.clear();
    draw.buffer_infos.clear();
    draw.image_infos.clear();
    if (set_writes.empty()) {
        draw.desc = RecordedDraw::Desc::None;
        return;
    }
    if (!uses_push_descriptors) {
        // The heap is not thread-safe: allocate and write the set here, the worker only binds.
        const auto desc_set = desc_heap.Commit(*desc_layout);
        for (auto& set_write : set_writes) {
            set_write.dstSet = desc_set;
        }
        instance.GetDevice().updateDescriptorSets(set_writes, {});
        draw.desc = RecordedDraw::Desc::Set;
        draw.desc_set = desc_set;
        return;
    }
    // Push descriptors: copy every write and the infos it points to into the draw.
    draw.desc = RecordedDraw::Desc::Push;
    for (const auto& w : set_writes) {
        ASSERT(w.pTexelBufferView == nullptr);
        auto& copy = draw.writes.emplace_back(w);
        if (w.pBufferInfo) {
            const size_t at = draw.buffer_infos.size();
            draw.buffer_infos.insert(draw.buffer_infos.end(), w.pBufferInfo,
                                     w.pBufferInfo + w.descriptorCount);
            copy.pBufferInfo = draw.buffer_infos.data() + at;
        }
        if (w.pImageInfo) {
            const size_t at = draw.image_infos.size();
            draw.image_infos.insert(draw.image_infos.end(), w.pImageInfo,
                                    w.pImageInfo + w.descriptorCount);
            copy.pImageInfo = draw.image_infos.data() + at;
        }
    }
}

std::string Pipeline::GetDebugString() const {
    std::string stage_desc;
    for (const auto& stage : stages) {
        if (stage) {
            const auto shader_name = PipelineCache::GetShaderName(stage->hw_stage, stage->pgm_hash);
            if (stage_desc.empty()) {
                stage_desc = shader_name;
            } else {
                stage_desc = fmt::format("{},{}", stage_desc, shader_name);
            }
        }
    }
    return stage_desc;
}

} // namespace Vulkan
