// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <cstring>
#include <optional>
#include <thread>

#include <xxhash.h>

#include "video_core/cache_pack.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace Storage {

namespace {

constexpr u64 FileMagic = 0x4B4341504C48534EULL;
constexpr u32 FileVersion = 1;
constexpr u32 RecordMagic = 0x44524353;
constexpr u32 MaxNameSize = 1024;

struct FileHeader {
    u64 magic;
    u32 version;
    u32 reserved;
    s64 created;
    u64 hash;
};
static_assert(sizeof(FileHeader) == 32);

struct RecordHeader {
    u32 magic;
    u32 type;
    u32 name_size;
    u32 reserved;
    u64 data_size;
    u64 data_hash;
    u64 head_hash;
};
static_assert(sizeof(RecordHeader) == 40);

u64 HashBytes(std::span<const u8> data) {
    return XXH3_64bits(data.data(), data.size());
}

u64 HashHeader(const FileHeader& header) {
    return XXH3_64bits(&header, offsetof(FileHeader, hash));
}

u64 HashHeader(const RecordHeader& header, std::string_view name) {
    const u64 seed = XXH3_64bits(&header, offsetof(RecordHeader, head_hash));
    return XXH3_64bits_withSeed(name.data(), name.size(), seed);
}

s64 ToTicks(std::filesystem::file_time_type time) {
    return static_cast<s64>(time.time_since_epoch().count());
}

FileHeader MakeFileHeader() {
    FileHeader header{
        .magic = FileMagic,
        .version = FileVersion,
        .reserved = 0,
        .created = ToTicks(std::filesystem::file_time_type::clock::now()),
        .hash = 0,
    };
    header.hash = HashHeader(header);
    return header;
}

void AppendRecord(std::vector<u8>& out, u32 type, std::string_view name, std::span<const u8> data) {
    RecordHeader header{
        .magic = RecordMagic,
        .type = type,
        .name_size = static_cast<u32>(name.size()),
        .reserved = 0,
        .data_size = data.size(),
        .data_hash = HashBytes(data),
        .head_hash = 0,
    };
    header.head_hash = HashHeader(header, name);
    const auto* raw = reinterpret_cast<const u8*>(&header);
    out.insert(out.end(), raw, raw + sizeof(header));
    out.insert(out.end(), name.begin(), name.end());
    out.insert(out.end(), data.begin(), data.end());
}

struct ParsedRecord {
    RecordHeader header;
    std::string_view name;
    u64 data_offset;
    u64 end;
};

std::optional<ParsedRecord> ParseRecord(std::span<const u8> file, u64 pos) {
    ParsedRecord record{};
    if (file.size() - pos < sizeof(RecordHeader)) {
        return std::nullopt;
    }
    std::memcpy(&record.header, file.data() + pos, sizeof(RecordHeader));
    const auto& header = record.header;
    pos += sizeof(RecordHeader);
    if (header.magic != RecordMagic || header.name_size > MaxNameSize ||
        header.name_size > file.size() - pos) {
        return std::nullopt;
    }
    record.name = {reinterpret_cast<const char*>(file.data() + pos), header.name_size};
    pos += header.name_size;
    if (header.head_hash != HashHeader(header, record.name) ||
        header.data_size > file.size() - pos) {
        return std::nullopt;
    }
    record.data_offset = pos;
    record.end = pos + header.data_size;
    return record;
}

bool IsCompleteSpirv(std::span<const u8> data) {
    constexpr u32 SpirvMagic = 0x07230203;
    constexpr size_t HeaderWords = 5;
    constexpr u32 OpFunctionEnd = 56;
    if (data.size() % sizeof(u32) != 0) {
        return false;
    }
    const size_t num_words = data.size() / sizeof(u32);
    const auto word = [&](size_t i) {
        u32 value;
        std::memcpy(&value, data.data() + i * sizeof(u32), sizeof(u32));
        return value;
    };
    if (num_words <= HeaderWords || word(0) != SpirvMagic) {
        return false;
    }
    u32 last_op{};
    size_t pos = HeaderWords;
    while (pos < num_words) {
        const u32 length = word(pos) >> 16;
        last_op = word(pos) & 0xFFFF;
        if (length == 0) {
            return false;
        }
        pos += length;
    }
    return pos == num_words && last_op == OpFunctionEnd;
}

std::optional<u32> TypeOf(const std::filesystem::path& path, ExtensionMap types) {
    const auto extension = path.extension().string();
    for (const auto& [type, name] : types) {
        if (extension.size() == name.size() + 1 && extension.ends_with(name)) {
            return type;
        }
    }
    return std::nullopt;
}

struct LooseFile {
    std::filesystem::path path;
    u32 type;
    s64 modified;
};

std::vector<LooseFile> ListLooseFiles(const std::filesystem::path& dir, ExtensionMap types) {
    std::vector<LooseFile> files;
    std::error_code ec;
    for (std::filesystem::directory_iterator it{dir, ec}, last; !ec && it != last;
         it.increment(ec)) {
        // driver.bin and similar files of ours share an extension with the loose cache files.
        if (it->path().filename() == "driver.bin") {
            continue;
        }
        std::error_code entry_ec;
        const auto type = TypeOf(it->path(), types);
        if (!type || !it->is_regular_file(entry_ec)) {
            continue;
        }
        const auto time = it->last_write_time(entry_ec);
        if (!entry_ec) {
            files.push_back({it->path(), *type, ToTicks(time)});
        }
    }
    return files;
}

std::optional<std::vector<u8>> ReadWhole(const std::filesystem::path& path) {
    PackFile file;
    if (!file.Open(path, PackFile::Mode::Read)) {
        return std::nullopt;
    }
    std::vector<u8> data(file.Size());
    if (!file.ReadAt(0, data)) {
        return std::nullopt;
    }
    return data;
}

std::filesystem::path WithSuffix(std::filesystem::path path, std::string_view suffix) {
    path += suffix;
    return path;
}

} // namespace

PackFile::~PackFile() {
    Close();
}

#ifdef _WIN32

bool PackFile::Open(const std::filesystem::path& path, Mode mode) {
    Close();
    const bool read_only = mode == Mode::Read;
    const DWORD access = read_only ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE;
    const DWORD share =
        read_only ? FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE : FILE_SHARE_READ;
    const DWORD disposition = mode == Mode::Create ? CREATE_ALWAYS : OPEN_EXISTING;
    const HANDLE result = CreateFileW(path.c_str(), access, share, nullptr, disposition,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
    handle = result == INVALID_HANDLE_VALUE ? nullptr : result;
    return handle != nullptr;
}

void PackFile::Close() {
    if (handle) {
        CloseHandle(handle);
        handle = nullptr;
    }
}

bool PackFile::IsOpen() const {
    return handle != nullptr;
}

u64 PackFile::Size() const {
    LARGE_INTEGER size{};
    return GetFileSizeEx(handle, &size) ? static_cast<u64>(size.QuadPart) : 0;
}

static OVERLAPPED AtOffset(u64 offset) {
    OVERLAPPED position{};
    position.Offset = static_cast<DWORD>(offset);
    position.OffsetHigh = static_cast<DWORD>(offset >> 32);
    return position;
}

constexpr size_t MaxIoSize = 64_MB;

bool PackFile::ReadAt(u64 offset, std::span<u8> out) const {
    while (!out.empty()) {
        auto position = AtOffset(offset);
        DWORD done{};
        const auto size = static_cast<DWORD>(std::min(out.size(), MaxIoSize));
        if (!ReadFile(handle, out.data(), size, &done, &position) || done == 0) {
            return false;
        }
        out = out.subspan(done);
        offset += done;
    }
    return true;
}

bool PackFile::WriteAt(u64 offset, std::span<const u8> data) {
    while (!data.empty()) {
        auto position = AtOffset(offset);
        DWORD done{};
        const auto size = static_cast<DWORD>(std::min(data.size(), MaxIoSize));
        if (!WriteFile(handle, data.data(), size, &done, &position) || done == 0) {
            return false;
        }
        data = data.subspan(done);
        offset += done;
    }
    return true;
}

bool PackFile::Truncate(u64 size) {
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(size);
    return SetFilePointerEx(handle, position, nullptr, FILE_BEGIN) && SetEndOfFile(handle);
}

bool PackFile::Sync() {
    return FlushFileBuffers(handle);
}

#else

bool PackFile::Open(const std::filesystem::path& path, Mode mode) {
    Close();
    const int flags =
        mode == Mode::Read ? O_RDONLY : (mode == Mode::Create ? O_RDWR | O_CREAT : O_RDWR);
    fd = open(path.c_str(), flags | O_CLOEXEC, 0644);
    if (fd >= 0 && mode != Mode::Read && flock(fd, LOCK_EX | LOCK_NB) != 0) {
        Close();
    }
    if (fd >= 0 && mode == Mode::Create && ftruncate(fd, 0) != 0) {
        Close();
    }
    return fd >= 0;
}

void PackFile::Close() {
    if (fd >= 0) {
        close(fd);
        fd = -1;
    }
}

bool PackFile::IsOpen() const {
    return fd >= 0;
}

u64 PackFile::Size() const {
    struct stat info{};
    return fstat(fd, &info) == 0 ? static_cast<u64>(info.st_size) : 0;
}

bool PackFile::ReadAt(u64 offset, std::span<u8> out) const {
    while (!out.empty()) {
        const auto done = pread(fd, out.data(), out.size(), static_cast<off_t>(offset));
        if (done <= 0) {
            return false;
        }
        out = out.subspan(done);
        offset += done;
    }
    return true;
}

bool PackFile::WriteAt(u64 offset, std::span<const u8> data) {
    while (!data.empty()) {
        const auto done = pwrite(fd, data.data(), data.size(), static_cast<off_t>(offset));
        if (done <= 0) {
            return false;
        }
        data = data.subspan(done);
        offset += done;
    }
    return true;
}

bool PackFile::Truncate(u64 size) {
    return ftruncate(fd, static_cast<off_t>(size)) == 0;
}

bool PackFile::Sync() {
    return fsync(fd) == 0;
}

#endif

bool CachePack::Create(const std::filesystem::path& path, std::span<const PackRecord> records) {
    const auto temp_path = WithSuffix(path, ".tmp");
    const auto write = [&] {
        PackFile out;
        if (!out.Open(temp_path, PackFile::Mode::Create)) {
            return false;
        }
        const auto header = MakeFileHeader();
        const auto* raw = reinterpret_cast<const u8*>(&header);
        std::vector<u8> buffer(raw, raw + sizeof(header));
        u64 offset{};
        const auto flush = [&] {
            const bool ok = out.WriteAt(offset, buffer);
            offset += buffer.size();
            buffer.clear();
            return ok;
        };
        for (const auto& record : records) {
            AppendRecord(buffer, record.type, record.name, record.data);
            if (buffer.size() >= 8_MB && !flush()) {
                return false;
            }
        }
        return flush() && out.Sync();
    };
    const auto verify = [&] {
        CachePack check;
        return check.Open(temp_path) == Status::Ok && check.DroppedBytes() == 0 &&
               std::ranges::all_of(records, [&](const PackRecord& record) {
                   const auto stored = check.Find(record.type, record.name);
                   return std::ranges::equal(stored, record.data);
               });
    };

    std::error_code ec;
    if (write() && verify()) {
        std::filesystem::rename(temp_path, path, ec);
        if (!ec) {
            return true;
        }
    }
    std::filesystem::remove(temp_path, ec);
    return false;
}

CachePack::Status CachePack::Open(const std::filesystem::path& path) {
    Close();
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return ec ? Status::Failed : Status::NotFound;
    }
    writable = file.Open(path, PackFile::Mode::Write);
    if (!writable && !file.Open(path, PackFile::Mode::Read)) {
        return Status::Failed;
    }
    contents.resize(file.Size());
    if (!file.ReadAt(0, contents)) {
        Close();
        return Status::Failed;
    }

    FileHeader header{};
    if (contents.size() >= sizeof(header)) {
        std::memcpy(&header, contents.data(), sizeof(header));
    }
    if (header.magic != FileMagic || header.version != FileVersion ||
        header.hash != HashHeader(header)) {
        Close();
        return Status::Invalid;
    }
    created = header.created;
    Scan();
    if (writable && end < contents.size() && !file.Truncate(end)) {
        writable = false;
    }
    return writable ? Status::Ok : Status::ReadOnly;
}

void CachePack::Scan() {
    const std::span<const u8> bytes{contents};
    u64 good_bytes = sizeof(FileHeader);
    u64 pos = sizeof(FileHeader);
    end = pos;
    while (pos < bytes.size()) {
        const auto record = ParseRecord(bytes, pos);
        if (!record) {
            // Resume at the next intact record, if there is one.
            const auto* from = reinterpret_cast<const char*>(bytes.data());
            const std::string_view text{from, bytes.size()};
            const std::string_view magic{reinterpret_cast<const char*>(&RecordMagic),
                                         sizeof(RecordMagic)};
            pos = std::min<u64>(text.find(magic, pos + 1), bytes.size());
            continue;
        }
        const auto data = bytes.subspan(record->data_offset, record->header.data_size);
        if (HashBytes(data) == record->header.data_hash) {
            index.insert_or_assign(
                std::pair{record->header.type, std::string{record->name}},
                Entry{record->data_offset, data.size(), record->header.data_hash});
            good_bytes += record->end - pos;
            end = record->end;
        }
        pos = record->end;
    }
    dropped = bytes.size() - good_bytes;
}

void CachePack::Close() {
    file.Close();
    index.clear();
    ReleaseData();
    end = 0;
    dropped = 0;
    created = 0;
    writable = false;
}

bool CachePack::Clear() {
    if (!writable) {
        return false;
    }
    index.clear();
    ReleaseData();
    const auto header = MakeFileHeader();
    if (!file.Truncate(0) ||
        !file.WriteAt(0, {reinterpret_cast<const u8*>(&header), sizeof(header)})) {
        writable = false;
        return false;
    }
    created = header.created;
    end = sizeof(header);
    dropped = 0;
    return true;
}

bool CachePack::Append(u32 type, std::string_view name, std::span<const u8> data) {
    if (!writable) {
        return false;
    }
    if (Matches(type, name, data)) {
        return true;
    }
    std::vector<u8> buffer;
    buffer.reserve(sizeof(RecordHeader) + name.size() + data.size());
    AppendRecord(buffer, type, name, data);
    if (!file.WriteAt(end, buffer)) {
        writable = file.Truncate(end);
        return false;
    }
    end += buffer.size();
    index.insert_or_assign(std::pair{type, std::string{name}},
                           Entry{end - data.size(), data.size(), HashBytes(data)});
    return true;
}

bool CachePack::Sync() {
    return writable && file.Sync();
}

std::span<const u8> CachePack::Find(u32 type, std::string_view name) const {
    const auto it = index.find(std::pair{type, std::string{name}});
    if (it == index.end() || it->second.offset + it->second.size > contents.size()) {
        return {};
    }
    return std::span{contents}.subspan(it->second.offset, it->second.size);
}

void CachePack::ForEach(
    u32 type, const std::function<void(const std::string&, std::span<const u8>)>& func) const {
    for (const auto& [key, entry] : index) {
        if (key.first == type && entry.offset + entry.size <= contents.size()) {
            func(key.second, std::span{contents}.subspan(entry.offset, entry.size));
        }
    }
}

bool CachePack::Matches(u32 type, std::string_view name, std::span<const u8> data) const {
    const auto it = index.find(std::pair{type, std::string{name}});
    return it != index.end() && it->second.size == data.size() &&
           it->second.hash == HashBytes(data);
}

void CachePack::ReleaseData() {
    std::vector<u8>{}.swap(contents);
}

std::vector<PackRecord> ReadLooseFiles(const std::filesystem::path& dir, ExtensionMap types,
                                       size_t& num_skipped) {
    const auto files = ListLooseFiles(dir, types);
    std::vector<PackRecord> records(files.size());
    std::atomic<size_t> next{};
    const auto worker = [&] {
        for (size_t i = next++; i < files.size(); i = next++) {
            auto data = ReadWhole(files[i].path);
            if (!data || data->empty() ||
                (files[i].path.extension() == ".spv" && !IsCompleteSpirv(*data))) {
                continue;
            }
            records[i] = {files[i].type, files[i].path.stem().string(), std::move(*data)};
        }
    };
    {
        // Mostly waiting on the disk and the virus scanner, so more threads than cores is fine.
        std::vector<std::jthread> threads;
        for (size_t i = 0; i < std::min<size_t>(16, files.size()); ++i) {
            threads.emplace_back(worker);
        }
    }
    std::erase_if(records, [](const PackRecord& record) { return record.data.empty(); });
    num_skipped = files.size() - records.size();
    return records;
}

size_t RemoveImportedFiles(const std::filesystem::path& dir, ExtensionMap types,
                           const CachePack& pack, std::mutex& pack_mutex,
                           const std::stop_token& stoken) {
    size_t num_removed{};
    for (const auto& loose : ListLooseFiles(dir, types)) {
        if (stoken.stop_requested()) {
            break;
        }
        if (loose.modified >= pack.CreationTime()) {
            continue;
        }
        const auto data = ReadWhole(loose.path);
        const auto is_stored = [&] {
            std::scoped_lock lk{pack_mutex};
            return pack.Matches(loose.type, loose.path.stem().string(), *data);
        };
        std::error_code ec;
        if (data && is_stored() && std::filesystem::remove(loose.path, ec)) {
            ++num_removed;
        }
    }
    return num_removed;
}

std::vector<u8> ReadCheckedFile(const std::filesystem::path& path) {
    auto data = ReadWhole(path);
    u64 hash{};
    if (!data || data->size() <= sizeof(hash)) {
        return {};
    }
    const size_t size = data->size() - sizeof(hash);
    std::memcpy(&hash, data->data() + size, sizeof(hash));
    data->resize(size);
    return hash == HashBytes(*data) ? std::move(*data) : std::vector<u8>{};
}

bool WriteCheckedFile(const std::filesystem::path& path, std::span<const u8> data) {
    const auto temp_path = WithSuffix(path, ".tmp");
    const u64 hash = HashBytes(data);
    PackFile out;
    const bool written = out.Open(temp_path, PackFile::Mode::Create) && out.WriteAt(0, data) &&
                         out.WriteAt(data.size(), {reinterpret_cast<const u8*>(&hash), 8});
    out.Close();
    std::error_code ec;
    if (written) {
        std::filesystem::rename(temp_path, path, ec);
        if (!ec) {
            return true;
        }
    }
    std::filesystem::remove(temp_path, ec);
    return false;
}

} // namespace Storage
