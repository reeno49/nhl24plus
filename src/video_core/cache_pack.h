// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/types.h"

namespace Storage {

/// Small file wrapper: one writer at a time, any number of readers.
class PackFile {
public:
    PackFile() = default;
    ~PackFile();
    PackFile(const PackFile&) = delete;
    PackFile& operator=(const PackFile&) = delete;

    enum class Mode { Read, Write, Create };

    bool Open(const std::filesystem::path& path, Mode mode);
    void Close();
    [[nodiscard]] bool IsOpen() const;
    [[nodiscard]] u64 Size() const;
    bool ReadAt(u64 offset, std::span<u8> out) const;
    bool WriteAt(u64 offset, std::span<const u8> data);
    bool Truncate(u64 size);
    bool Sync();

private:
#ifdef _WIN32
    void* handle{};
#else
    int fd{-1};
#endif
};

struct PackRecord {
    u32 type{};
    std::string name;
    std::vector<u8> data;
};

/// Append-only file holding every saved shader blob. Each record carries its own checksums, so a
/// write cut short by a crash only costs that record. The last record with a given name wins.
class CachePack {
public:
    enum class Status {
        Ok,
        ReadOnly, ///< Another process is writing to it
        NotFound,
        Invalid, ///< Not a pack, or an unknown version
        Failed,
    };

    /// Writes a complete pack next to `path`, reads it back, then moves it into place.
    static bool Create(const std::filesystem::path& path, std::span<const PackRecord> records);

    Status Open(const std::filesystem::path& path);
    void Close();
    /// Drops every record.
    bool Clear();

    bool Append(u32 type, std::string_view name, std::span<const u8> data);
    bool Sync();

    /// Contents are only available until ReleaseData().
    [[nodiscard]] std::span<const u8> Find(u32 type, std::string_view name) const;
    /// Visits records of one type ordered by name.
    void ForEach(u32 type,
                 const std::function<void(const std::string&, std::span<const u8>)>& func) const;
    [[nodiscard]] bool Matches(u32 type, std::string_view name, std::span<const u8> data) const;
    void ReleaseData();

    [[nodiscard]] bool IsWritable() const {
        return writable;
    }
    [[nodiscard]] size_t NumRecords() const {
        return index.size();
    }
    [[nodiscard]] u64 SizeBytes() const {
        return end;
    }
    [[nodiscard]] u64 DroppedBytes() const {
        return dropped;
    }
    [[nodiscard]] s64 CreationTime() const {
        return created;
    }

private:
    struct Entry {
        u64 offset;
        u64 size;
        u64 hash;
    };
    void Scan();

    PackFile file;
    std::vector<u8> contents;
    std::map<std::pair<u32, std::string>, Entry, std::less<>> index;
    u64 end{};
    u64 dropped{};
    s64 created{};
    bool writable{};
};

using ExtensionMap = std::span<const std::pair<u32, std::string_view>>;

/// Reads a folder of loose cache files on several threads, leaving out visibly damaged ones.
std::vector<PackRecord> ReadLooseFiles(const std::filesystem::path& dir, ExtensionMap types,
                                       size_t& num_skipped);
/// Deletes loose files that predate the pack and are stored in it. The mutex guards
/// the pack against a writer on another thread. Returns how many were removed.
size_t RemoveImportedFiles(const std::filesystem::path& dir, ExtensionMap types,
                           const CachePack& pack, std::mutex& pack_mutex,
                           const std::stop_token& stoken);

/// Reads/writes a single checksummed file. An unreadable or damaged file yields an empty vector.
std::vector<u8> ReadCheckedFile(const std::filesystem::path& path);
bool WriteCheckedFile(const std::filesystem::path& path, std::span<const u8> data);

} // namespace Storage
