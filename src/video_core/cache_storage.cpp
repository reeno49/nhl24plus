// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/elf_info.h"
#include "common/io_file.h"
#include "common/logging/log.h"
#include "common/polyfill_thread.h"
#include "common/thread.h"
#include "core/emulator_settings.h"

#include "video_core/cache_storage.h"

#include <miniz.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>

namespace {

mz_zip_archive zip_ar{};
bool ar_is_read_only{true};

constexpr std::string_view PackName = "shaders.pack";
constexpr std::string_view DriverCacheName = "driver.bin";

constexpr std::array<std::pair<u32, std::string_view>, 4> LooseTypes{{
    {static_cast<u32>(Storage::BlobType::ShaderMeta), "meta"},
    {static_cast<u32>(Storage::BlobType::ShaderBinary), "spv"},
    {static_cast<u32>(Storage::BlobType::PipelineKey), "key"},
    {static_cast<u32>(Storage::BlobType::ShaderProfile), "bin"},
}};

s64 ElapsedMs(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                 start)
        .count();
}

} // namespace

namespace Storage {

void DataBase::ProcessIO(const std::stop_token& stoken) {
    Common::SetCurrentThreadName("shadPS4:PipelineCacheIO");

    while (true) {
        std::function<void()> request;
        {
            std::unique_lock lk{request_mutex};
            Common::CondvarWait(request_cv, lk, stoken, [&] { return !requests.empty(); });
            if (requests.empty()) {
                return;
            }
            request = std::move(requests.front());
            requests.pop();
        }
        request();
    }
}

bool DataBase::Submit(std::function<void()>&& request) {
    {
        std::scoped_lock lk{request_mutex};
        if (!opened) {
            return false;
        }
        requests.push(std::move(request));
    }
    request_cv.notify_one();
    return true;
}

static std::string GetBlobFileExtension(BlobType type) {
    const auto it = std::ranges::find(LooseTypes, static_cast<u32>(type),
                                      &std::pair<u32, std::string_view>::first);
    ASSERT(it != LooseTypes.end());
    return std::string{it->second};
}

void DataBase::OpenPack() {
    const auto start = std::chrono::steady_clock::now();
    const auto pack_path = cache_path / PackName;
    write_loose_files = false;

    auto status = pack.Open(pack_path);
    if (status == CachePack::Status::Invalid) {
        LOG_WARNING(Render, "The shader cache file is damaged or from another version, setting it "
                            "aside");
        std::error_code ec;
        std::filesystem::rename(pack_path, cache_path / "shaders.pack.bad", ec);
        status = ec ? CachePack::Status::Failed : CachePack::Status::NotFound;
    }
    if (status == CachePack::Status::NotFound) {
        size_t num_skipped{};
        auto records = ReadLooseFiles(cache_path, LooseTypes, num_skipped);
        const auto read_ms = ElapsedMs(start);
        if (CachePack::Create(pack_path, records)) {
            status = pack.Open(pack_path);
        }
        if (!records.empty() || num_skipped) {
            LOG_INFO(Render,
                     "Imported {} loose shader cache files ({} damaged ones skipped): read {} ms, "
                     "total {} ms",
                     records.size(), num_skipped, read_ms, ElapsedMs(start));
        }
        if (status != CachePack::Status::Ok && status != CachePack::Status::ReadOnly) {
            unsaved_import = std::move(records);
        }
    }

    switch (status) {
    case CachePack::Status::Ok:
        break;
    case CachePack::Status::ReadOnly:
        LOG_WARNING(Render, "Another copy is using the shader cache, new shaders are not saved");
        break;
    default:
        LOG_ERROR(Render, "Failed to set up the shader cache file, using loose files");
        write_loose_files = true;
        break;
    }
    LOG_INFO(Render, "Shader cache: {} records, {} KB, opened in {} ms", pack.NumRecords(),
             pack.SizeBytes() / 1024, ElapsedMs(start));
    if (pack.DroppedBytes()) {
        LOG_WARNING(Render, "Shader cache: {} damaged bytes were left out", pack.DroppedBytes());
    }
}

void DataBase::Open() {
    if (opened) {
        return;
    }

    const auto& game_info = Common::ElfInfo::Instance();

    using namespace Common::FS;
    if (EmulatorSettings.IsPipelineCacheArchived()) {
        mz_zip_zero_struct(&zip_ar);

        cache_path = GetUserPath(PathType::CacheDir) /
                     std::filesystem::path{game_info.GameSerial()}.replace_extension(".zip");

        if (!mz_zip_reader_init_file(&zip_ar, cache_path.string().c_str(),
                                     MZ_ZIP_FLAG_READ_ALLOW_WRITING) ||
            !mz_zip_validate_archive(&zip_ar, 0)) {
            LOG_INFO(Render, "Cache archive {} is not found or archive is corrupted",
                     cache_path.string().c_str());
            mz_zip_reader_end(&zip_ar);
            mz_zip_writer_init_file(&zip_ar, cache_path.string().c_str(), 0);
        }
    } else {
        cache_path = GetUserPath(PathType::CacheDir) / game_info.GameSerial();
        std::error_code ec;
        std::filesystem::create_directories(cache_path, ec);
        OpenPack();
    }

    StartWorker();
}

void DataBase::StartWorker() {
    opened = true;
    io_worker = std::jthread{[this](std::stop_token stoken) { ProcessIO(stoken); }};
}

void DataBase::Close() {
    {
        std::scoped_lock lk{request_mutex};
        if (!opened) {
            return;
        }
        opened = false;
    }

    if (cleanup_worker.joinable()) {
        cleanup_worker.request_stop();
        cleanup_worker.join();
    }
    // The worker finishes everything still queued before it stops.
    io_worker.request_stop();
    io_worker.join();

    if (EmulatorSettings.IsPipelineCacheArchived()) {
        mz_zip_writer_finalize_archive(&zip_ar);
        mz_zip_writer_end(&zip_ar);
    } else {
        pack.Sync();
        pack.Close();
        unsaved_import.clear();
    }

    LOG_INFO(Render, "Cache dumped");
}

void DataBase::Reset() {
    const bool archived = EmulatorSettings.IsPipelineCacheArchived();
    if (!archived && !pack.IsWritable() && !write_loose_files) {
        // Another copy owns the folder: forget the contents, leave the files alone.
        std::scoped_lock lk{pack_mutex};
        pack.Close();
        return;
    }
    Close();
    std::error_code ec;
    std::filesystem::remove_all(cache_path, ec);
    if (ec) {
        LOG_WARNING(Render, "Failed to remove cache {}: {}", cache_path.string(), ec.message());
    }
    Open();
}

void DataBase::WriteBlob(BlobType type, const std::string& name, const std::vector<u8>& data) {
    if (EmulatorSettings.IsPipelineCacheArchived()) {
        ASSERT_MSG(!ar_is_read_only,
                   "The archive is read-only. Did you forget to call `FinishPreload`?");
        const auto file_name = name + "." + GetBlobFileExtension(type);
        if (!mz_zip_writer_add_mem(&zip_ar, file_name.c_str(), data.data(), data.size(),
                                   MZ_BEST_COMPRESSION)) {
            LOG_ERROR(Render, "Failed to add {} to the archive", file_name);
        }
        return;
    }
    if (write_loose_files) {
        using namespace Common::FS;
        const auto file =
            IOFile{cache_path / (name + "." + GetBlobFileExtension(type)), FileAccessMode::Create};
        file.Write(data);
        return;
    }
    std::scoped_lock lk{pack_mutex};
    if (pack.IsWritable() && !pack.Append(static_cast<u32>(type), name, data)) {
        LOG_ERROR(Render, "Failed to save {} to the shader cache, is the disk full?", name);
    }
}

bool DataBase::SaveBytes(BlobType type, const std::string& name, std::vector<u8>&& data) {
    return Submit([this, type, name, data = std::move(data)] { WriteBlob(type, name, data); });
}

bool DataBase::Save(BlobType type, const std::string& name, std::vector<u8>&& data) {
    return SaveBytes(type, name, std::move(data));
}

bool DataBase::Save(BlobType type, const std::string& name, std::vector<u32>&& data) {
    std::vector<u8> bytes(data.size() * sizeof(u32));
    std::memcpy(bytes.data(), data.data(), bytes.size());
    return SaveBytes(type, name, std::move(bytes));
}

std::vector<u8> DataBase::LoadBytes(BlobType type, const std::string& name) {
    if (EmulatorSettings.IsPipelineCacheArchived()) {
        const auto file_name = name + "." + GetBlobFileExtension(type);
        const int index = mz_zip_reader_locate_file(&zip_ar, file_name.c_str(), nullptr, 0);
        if (index < 0) {
            LOG_WARNING(Render, "File {} is not found in the archive", file_name);
            return {};
        }
        mz_zip_archive_file_stat stat{};
        mz_zip_reader_file_stat(&zip_ar, index, &stat);
        std::vector<u8> data(stat.m_uncomp_size);
        mz_zip_reader_extract_to_mem(&zip_ar, index, data.data(), data.size(), 0);
        return data;
    }
    const auto it = std::ranges::find_if(unsaved_import, [&](const PackRecord& record) {
        return record.type == static_cast<u32>(type) && record.name == name;
    });
    if (it != unsaved_import.end()) {
        return it->data;
    }
    std::scoped_lock lk{pack_mutex};
    const auto found = pack.Find(static_cast<u32>(type), name);
    return {found.begin(), found.end()};
}

void DataBase::Load(BlobType type, const std::string& name, std::vector<u8>& data) {
    if (opened) {
        data = LoadBytes(type, name);
    }
}

void DataBase::Load(BlobType type, const std::string& name, std::vector<u32>& data) {
    if (opened) {
        const auto bytes = LoadBytes(type, name);
        data.resize(bytes.size() / sizeof(u32));
        std::memcpy(data.data(), bytes.data(), data.size() * sizeof(u32));
    }
}

std::vector<u8> DataBase::LoadDriverCache() {
    if (!opened || EmulatorSettings.IsPipelineCacheArchived()) {
        return {};
    }
    return ReadCheckedFile(cache_path / DriverCacheName);
}

void DataBase::SaveDriverCache(std::vector<u8>&& data) {
    if (EmulatorSettings.IsPipelineCacheArchived() || !pack.IsWritable()) {
        return;
    }
    Submit([this, data = std::move(data)] {
        if (!WriteCheckedFile(cache_path / DriverCacheName, data)) {
            LOG_WARNING(Render, "Failed to save the driver pipeline cache");
        }
    });
}

void DataBase::ForEachBlob(BlobType type, const std::function<void(std::vector<u8>&& data)>& func) {
    const auto& ext = GetBlobFileExtension(type);
    if (EmulatorSettings.IsPipelineCacheArchived()) {
        const auto num_files = mz_zip_reader_get_num_files(&zip_ar);
        for (int index = 0; index < num_files; ++index) {
            std::array<char, MZ_ZIP_MAX_ARCHIVE_FILENAME_SIZE> file_name{};
            file_name.fill(0);
            mz_zip_reader_get_filename(&zip_ar, index, file_name.data(), file_name.size());
            if (std::string{file_name.data()}.ends_with(ext)) {
                mz_zip_archive_file_stat stat{};
                mz_zip_reader_file_stat(&zip_ar, index, &stat);
                std::vector<u8> data(stat.m_uncomp_size);
                mz_zip_reader_extract_to_mem(&zip_ar, index, data.data(), data.size(), 0);
                func(std::move(data));
            }
        }
    } else {
        for (const auto& record : unsaved_import) {
            if (record.type == static_cast<u32>(type)) {
                func(std::vector<u8>{record.data});
            }
        }
        pack.ForEach(static_cast<u32>(type), [&](const std::string&, std::span<const u8> data) {
            func({data.begin(), data.end()});
        });
    }
}

void DataBase::FinishPreload() {
    if (EmulatorSettings.IsPipelineCacheArchived()) {
        mz_zip_writer_init_from_reader(&zip_ar, cache_path.string().c_str());
        ar_is_read_only = false;
        return;
    }
    std::vector<PackRecord>{}.swap(unsaved_import);
    std::scoped_lock lk{pack_mutex};
    pack.ReleaseData();
    if (pack.IsWritable() && !cleanup_worker.joinable()) {
        cleanup_worker = std::jthread{[this](std::stop_token stoken) {
            Common::SetCurrentThreadName("shadPS4:PipelineCacheCleanup");
            const auto num_removed =
                RemoveImportedFiles(cache_path, LooseTypes, pack, pack_mutex, stoken);
            if (num_removed) {
                LOG_INFO(Render, "Removed {} loose cache files, now in {}", num_removed, PackName);
            }
        }};
    }
}

} // namespace Storage
