// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <variant>
#include <tsl/robin_map.h>
#include "shader_recompiler/profile.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/specialization.h"
#include "video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_resource_pool.h"
#include "vulkan/vulkan.hpp"

template <>
struct std::hash<vk::ShaderModule> {
    std::size_t operator()(const vk::ShaderModule& module) const noexcept {
        return std::hash<size_t>{}(reinterpret_cast<size_t>((VkShaderModule)module));
    }
};

namespace AmdGpu {
class Liverpool;
}

namespace Serialization {
struct Archive;
}

namespace Shader {
struct Info;
}

namespace Vulkan {

// nhlport perf statistics: pipelines/shaders compiled so far (read by the flip statistics log).
u64 NumPipelinesCompiled();
u64 NumShadersCompiled();

class Instance;
class Scheduler;
class ShaderCache;

struct Program {
    struct Module {
        vk::ShaderModule module;
        Shader::StageSpecialization spec;
    };
    static constexpr size_t MaxPermutations = 8;
    using ModuleList = boost::container::small_vector<Module, MaxPermutations>;

    Shader::Info info;
    ModuleList modules{};

    // nhlport stage 10b: last matched permutation (NHLPORT_SPEC_FAST) and a small input memo
    // (NHLPORT_SPEC_MEMO, allocated on first use). Entries hold permutation indices, which stay
    // valid: permutations are only appended at runtime (ReplaceShader swaps modules in place).
    static constexpr u32 SpecMemoMaxDw = 64;
    static constexpr u32 SpecMemoWays = 4;
    struct SpecMemoEntry {
        Shader::RuntimeInfo runtime_info{};
        Shader::Backend::Bindings start{};
        VAddr pgm_base{};
        u32 perm_idx{};
        u32 size_dw{};
        std::array<u32, SpecMemoMaxDw> ud{};
    };
    struct SpecMemo {
        std::array<SpecMemoEntry, SpecMemoWays> e{};
        u32 count = 0;
        u32 next = 0; ///< round-robin replacement slot
    };
    std::unique_ptr<SpecMemo> spec_memo;
    u32 last_hit_perm = 0;

    /// Returns the stored permutation index when every input matches an entry.
    std::optional<u32> FindSpecMemo(const Shader::RuntimeInfo& rt, Shader::Backend::Bindings start,
                                    VAddr base, const std::vector<u32>& ud) const {
        if (!spec_memo) {
            return std::nullopt;
        }
        const u32 n = static_cast<u32>(ud.size());
        for (u32 i = 0; i < spec_memo->count; ++i) {
            const auto& m = spec_memo->e[i];
            if (m.size_dw == n && m.start == start && m.pgm_base == base &&
                std::memcmp(m.ud.data(), ud.data(), n * sizeof(u32)) == 0 && m.runtime_info == rt &&
                m.perm_idx < modules.size()) {
                return m.perm_idx;
            }
        }
        return std::nullopt;
    }
    void RecordSpecMemo(const Shader::RuntimeInfo& rt, Shader::Backend::Bindings start, VAddr base,
                        const std::vector<u32>& ud, u32 perm_idx) {
        if (!spec_memo) {
            spec_memo = std::make_unique<SpecMemo>();
        }
        auto& memo = *spec_memo;
        const u32 slot = memo.count < SpecMemoWays ? memo.count++ : memo.next;
        memo.next = (slot + 1) % SpecMemoWays;
        auto& m = memo.e[slot];
        m.runtime_info = rt;
        m.start = start;
        m.pgm_base = base;
        m.perm_idx = perm_idx;
        m.size_dw = static_cast<u32>(ud.size());
        std::memcpy(m.ud.data(), ud.data(), ud.size() * sizeof(u32));
    }

    Program() = default;
    Program(Shader::HwStage stage, Shader::SwStage l_stage, Shader::ShaderParams params)
        : info{stage, l_stage, params} {}

    void AddPermut(vk::ShaderModule module, Shader::StageSpecialization&& spec) {
        modules.emplace_back(module, std::move(spec));
    }

    void InsertPermut(vk::ShaderModule module, Shader::StageSpecialization&& spec,
                      size_t perm_idx) {
        modules.resize(std::max(modules.size(), perm_idx + 1)); // <-- beware of realloc
        modules[perm_idx] = {module, std::move(spec)};
    }
};

struct DrawIndirectParams {
    u16 vertex_sgpr_offset;
    u32 instance_sgpr_offset;
};

class PipelineCache {
public:
    explicit PipelineCache(const Instance& instance, Scheduler& scheduler,
                           AmdGpu::Liverpool* liverpool, u32 sparse_page_shift);
    ~PipelineCache();

    void WarmUp();
    void Sync();

    const GraphicsPipeline* GetGraphicsPipeline(const DrawIndirectParams params = {});

    const ComputePipeline* GetComputePipeline();

    using Result = std::tuple<const Shader::Info*, vk::ShaderModule, u64>;
    Result GetProgram(Shader::HwStage hw_stage, Shader::SwStage sw_stage,
                      const Shader::ShaderParams& params, Shader::Backend::Bindings& binding);

    std::optional<vk::ShaderModule> ReplaceShader(vk::ShaderModule module,
                                                  std::span<const u32> spv_code);

    static std::string GetShaderName(Shader::HwStage stage, u64 hash,
                                     std::optional<size_t> perm = {});

    auto& GetProfile() const {
        return profile;
    }

private:
    struct PreloadedStage {
        const Shader::Info* info{};
        vk::ShaderModule module{};
        Shader::Gcn::FetchShaderData fetch_shader{};
    };
    using PreloadedStages = std::unordered_map<u64, std::optional<PreloadedStage>>;
    struct PreloadJob;

    void CreateDriverCache(std::span<const u8> data);
    bool PrepareComputePipeline(Serialization::Archive& ar, PreloadedStages& stages,
                                PreloadJob& job);
    bool PrepareGraphicsPipeline(Serialization::Archive& ar, PreloadedStages& stages,
                                 PreloadJob& job);
    const PreloadedStage* LoadPipelineStage(PreloadedStages& stages, u64 perm_hash);
    void BuildPreloadJob(PreloadJob& job);

    bool RefreshGraphicsKey();
    bool RefreshGraphicsStages();
    bool RefreshComputeKey();

    void DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage, size_t perm_idx,
                    std::string_view ext);
    std::optional<std::vector<u32>> GetShaderPatch(u64 hash, Shader::HwStage stage, size_t perm_idx,
                                                   std::string_view ext);
    vk::ShaderModule CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                   const std::span<const u32>& code, size_t perm_idx,
                                   Shader::Backend::Bindings& binding);
    const Shader::RuntimeInfo& BuildRuntimeInfo(Shader::HwStage stage, Shader::SwStage l_stage);

    [[nodiscard]] bool IsPipelineCacheDirty() const {
        return num_new_pipelines > 0;
    }

private:
    const Instance& instance;
    Scheduler& scheduler;
    AmdGpu::Liverpool* liverpool;
    DescriptorHeap desc_heap;
    vk::UniquePipelineCache pipeline_cache;
    vk::UniquePipelineLayout pipeline_layout;
    Shader::Profile profile{};
    Shader::Pools pools;
    DrawIndirectParams draw_indirect_params{};
    tsl::robin_map<size_t, std::unique_ptr<Program>> program_cache;
    tsl::robin_map<ComputePipelineKey, std::unique_ptr<ComputePipeline>> compute_pipelines;
    tsl::robin_map<GraphicsPipelineKey, std::unique_ptr<GraphicsPipeline>> graphics_pipelines;
    std::array<Shader::RuntimeInfo, MaxShaderStages> runtime_infos{};
    std::array<const Shader::Info*, MaxShaderStages> infos{};
    std::array<vk::ShaderModule, MaxShaderStages> modules{};
    Shader::Gcn::FetchShaderData* fetch_shader{};
    GraphicsPipelineKey graphics_key{};
    // nhlport stage 10a (NHLPORT_PIPE_MEMO=1): the last key looked up and its pipeline, so an
    // unchanged key skips the hash + map lookup. Cleared when pipelines are erased.
    GraphicsPipelineKey last_graphics_key{};
    const GraphicsPipeline* last_graphics_pipeline{};
    ComputePipelineKey compute_key{};
    u32 num_new_pipelines{}; // new pipelines added to the cache since the game start

    // Only if Config::collectShadersForDebug()
    tsl::robin_map<vk::ShaderModule,
                   std::vector<std::variant<GraphicsPipelineKey, ComputePipelineKey>>>
        module_related_pipelines;
};

} // namespace Vulkan
