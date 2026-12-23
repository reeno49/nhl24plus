// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/path_util.h"
#include "common/singleton.h"
#include "common/types.h"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>
#include <queue>

#include "video_core/cache_pack.h"

namespace Storage {

enum class BlobType : u32 {
    ShaderMeta,
    ShaderBinary,
    PipelineKey,
    ShaderProfile,
};

class DataBase {
public:
    static DataBase& Instance() {
        return *Common::Singleton<DataBase>::Instance();
    }

    void Open();
    void Close();
    void Reset();
    [[nodiscard]] bool IsOpened() const {
        return opened;
    }
    void FinishPreload();

    bool Save(BlobType type, const std::string& name, std::vector<u8>&& data);
    bool Save(BlobType type, const std::string& name, std::vector<u32>&& data);

    void Load(BlobType type, const std::string& name, std::vector<u8>& data);
    void Load(BlobType type, const std::string& name, std::vector<u32>& data);

    void ForEachBlob(BlobType type, const std::function<void(std::vector<u8>&& data)>& func);

    /// The graphics driver's own compiled pipelines, kept in the same folder.
    std::vector<u8> LoadDriverCache();
    void SaveDriverCache(std::vector<u8>&& data);

private:
    void OpenPack();
    void StartWorker();
    void ProcessIO(const std::stop_token& stoken);
    bool Submit(std::function<void()>&& request);
    bool SaveBytes(BlobType type, const std::string& name, std::vector<u8>&& data);
    void WriteBlob(BlobType type, const std::string& name, const std::vector<u8>& data);
    std::vector<u8> LoadBytes(BlobType type, const std::string& name);

    std::jthread io_worker{};
    std::jthread cleanup_worker{};
    std::mutex request_mutex{};
    std::condition_variable_any request_cv{};
    std::queue<std::function<void()>> requests{};
    std::filesystem::path cache_path{};
    std::mutex pack_mutex{};
    CachePack pack{};
    std::vector<PackRecord> unsaved_import{};
    bool write_loose_files{};
    std::atomic_bool opened{};
};

} // namespace Storage
