#include <picolet/desktop/gif_clipboard.h>
#include <picolet/win32.h>

#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <iterator>
#include <limits>
#include <new>
#include <string_view>
#include <vector>

namespace picolet {
namespace {

constexpr wchar_t kFilePrefix[] = L"Picolet_";
constexpr wchar_t kGifFormat[] = L"image/gif";
constexpr wchar_t kDirectory[] = L"Picolet-GifClipboard";

// 临时目录本身也可能是联接点。打开最后一级时不跟随重解析点，且在本次操作结束前禁止改名。
// 路径不存在只对统计和清理表示空目录，准备复制必须先成功建立并打开目录。
HRESULT OpenDirectory(const std::filesystem::path& path, KernelHandle& guard) noexcept {
    const auto directory = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (directory == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? S_FALSE : LastErrorResult();
    }
    guard.reset(directory);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(directory, &info)) return LastErrorResult();
    if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
        return HRESULT_FROM_WIN32(ERROR_DIRECTORY);
    return S_OK;
}

HRESULT RemoveByHandle(HANDLE file) noexcept {
    FILE_DISPOSITION_INFO disposition{TRUE};
    return SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition))
           ? S_OK : LastErrorResult();
}

// 兼容既有的 Picolet_年-月-日_时-分-秒_{GUID}.gif 格式。时间段逐位验证，
// 避免把带相同前缀、任意等长描述和 GUID 的用户文件当成临时文件。
bool IsClipboardFile(std::wstring_view name) noexcept {
    constexpr std::size_t guidLength = 38;
    constexpr std::size_t suffixLength = 4;
    if (!name.starts_with(kFilePrefix) || !name.ends_with(L".gif") ||
        name.size() != std::size(kFilePrefix) - 1 + 20 + guidLength + suffixLength) return false;
    constexpr std::wstring_view format = L"0000-00-00_00-00-00_";
    const auto timestamp = name.substr(std::size(kFilePrefix) - 1, format.size());
    for (std::size_t i = 0; i < format.size(); ++i) {
        const auto c = timestamp[i];
        if (format[i] == L'0' ? (c < L'0' || c > L'9') : c != format[i]) return false;
    }
    const auto pair = [&](std::size_t i) { return static_cast<WORD>((timestamp[i] - L'0') * 10 + timestamp[i + 1] - L'0'); };
    const SYSTEMTIME date{static_cast<WORD>(pair(0) * 100 + pair(2)), pair(5), 0, pair(8), pair(11), pair(14), pair(17), 0};
    FILETIME time{};
    if (!SystemTimeToFileTime(&date, &time)) return false;
    const auto token = name.substr(name.size() - guidLength - suffixLength, guidLength);
    if (token.front() != L'{' || token.back() != L'}') return false;
    wchar_t value[guidLength + 1]{};
    std::ranges::copy(token, value);
    GUID guid{};
    return SUCCEEDED(CLSIDFromString(value, &guid));
}

struct CloseClipboardOnExit {
    ~CloseClipboardOnExit() { CloseClipboard(); }
};

using FileInfo = BY_HANDLE_FILE_INFORMATION;

std::uint64_t Size(const FileInfo& info) noexcept {
    return (std::uint64_t{info.nFileSizeHigh} << 32) | info.nFileSizeLow;
}

bool SameFile(const FileInfo& a, const FileInfo& b) noexcept {
    return a.dwVolumeSerialNumber == b.dwVolumeSerialNumber &&
           a.nFileIndexHigh == b.nFileIndexHigh && a.nFileIndexLow == b.nFileIndexLow;
}

bool Regular(const FileInfo& info) noexcept {
    return !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) &&
           info.nNumberOfLinks == 1 && Size(info) >= 14 && Size(info) <= MAXDWORD;
}

// 仅读取首尾特征，避免统计占用时解码动画。无法读完与确实不是 GIF 是两种结果。
HRESULT CheckGif(HANDLE file) noexcept {
    char signature[6]{}, end{};
    DWORD length{};
    LARGE_INTEGER last{};
    last.QuadPart = -1;
    if (!ReadFile(file, signature, sizeof(signature), &length, nullptr) || length != sizeof(signature) ||
        !SetFilePointerEx(file, last, nullptr, FILE_END) || !ReadFile(file, &end, 1, &length, nullptr) ||
        length != 1) return HRESULT_FROM_WIN32(ERROR_READ_FAULT);
    return end == 0x3b && (!std::memcmp(signature, "GIF89a", 6) || !std::memcmp(signature, "GIF87a", 6))
           ? S_OK : S_FALSE;
}

struct Candidate {
    std::filesystem::path path;
    FileInfo info;
};

constexpr DWORD kShare = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

// 只遍历专用目录的第一层。被其它程序独占时只能取得元数据，按可能占用计入，但不参与删除。
// 所有候选在打开剪贴板前收集完毕，避免把目录扫描和文件读取时间算进剪贴板独占时间。
HRESULT Collect(const std::filesystem::path& directory, GifStorage& info, std::vector<Candidate>* candidates,
                bool expiredOnly) {
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    constexpr std::uint64_t day = 24ull * 60 * 60 * 10000000;
    const auto ticks = [](FILETIME time) { return (std::uint64_t{time.dwHighDateTime} << 32) | time.dwLowDateTime; };
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        const auto& path = entry.path();
        if (!IsClipboardFile(path.filename().native())) continue;
        const auto attrs = GetFileAttributesW(path.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
            continue;
        auto raw = CreateFileW(path.c_str(), GENERIC_READ, kShare, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        const bool occupied = raw == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION;
        if (occupied) raw = CreateFileW(path.c_str(), 0, kShare, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (raw == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_FILE_NOT_FOUND) continue;
            return LastErrorResult();
        }
        const KernelHandle file(raw);
        FileInfo data{};
        if (!GetFileInformationByHandle(file.get(), &data)) return LastErrorResult();
        if (!Regular(data)) continue;
        const auto valid = occupied ? S_OK : CheckGif(file.get());
        if (FAILED(valid)) return valid;
        if (valid != S_OK) continue;
        if (Size(data) > std::numeric_limits<std::uint64_t>::max() - info.bytes)
            return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
        info.bytes += Size(data);
        ++info.count;
        if (!candidates || occupied || (data.dwFileAttributes & FILE_ATTRIBUTE_READONLY)) continue;
        if (expiredOnly && ticks(data.ftLastWriteTime) >= ticks(now) - day) continue;
        candidates->push_back({path, data});
    }
    return S_OK;
}

// 仅查询剪贴板文件的标识，不读取文件内容。卷与文件编号可以匹配短文件名、大小写差异和本地别名。
// 不跟随不可信的网络或设备路径，无法安全核实引用时放弃整批清理。
HRESULT ProtectReferences(HDROP drop, std::vector<Candidate>& candidates) {
    if (!drop) return S_OK;
    const UINT count = DragQueryFileW(drop, 0xffffffffu, nullptr, 0);
    if (!count) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    for (UINT i = 0; i < count && !candidates.empty(); ++i) {
        const UINT length = DragQueryFileW(drop, i, nullptr, 0);
        if (!length || length >= 32768) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        std::wstring path(static_cast<std::size_t>(length) + 1, L'\0');
        if (DragQueryFileW(drop, i, path.data(), length + 1) != length) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        std::erase_if(candidates, [&](const auto& candidate) {
            return CompareStringOrdinal(candidate.path.c_str(), -1, path.c_str(), -1, TRUE) == CSTR_EQUAL;
        });
        if (candidates.empty()) break;
        std::wstring_view local(path.data(), length);
        if (local.starts_with(L"\\\\?\\")) local.remove_prefix(4);
        if (local.size() < 3 || local[1] != L':' || local[2] != L'\\') return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        const wchar_t root[]{local[0], L':', L'\\', 0};
        if (GetDriveTypeW(root) == DRIVE_REMOTE) return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        const auto raw = CreateFileW(path.c_str(), 0, kShare, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (raw == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND) continue;
            return LastErrorResult();
        }
        const KernelHandle file(raw);
        FileInfo reference{};
        if (!GetFileInformationByHandle(file.get(), &reference)) return LastErrorResult();
        std::erase_if(candidates, [&](const auto& candidate) { return SameFile(candidate.info, reference); });
    }
    return S_OK;
}

// 重新以独占方式打开候选项，核实在扫描和剪贴板检查之间文件没有被替换、改写或链接。
// 按核实后的句柄设置删除标记，不再用可能已改名、重定向或被替换的路径删除。
HRESULT Discard(const Candidate& candidate) noexcept {
    const auto raw = CreateFileW(candidate.path.c_str(), GENERIC_READ | DELETE, 0, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (raw == INVALID_HANDLE_VALUE) {
        const auto error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_SHARING_VIOLATION) return S_FALSE;
        return LastErrorResult();
    }
    const KernelHandle file(raw);
    FileInfo current{};
    if (!GetFileInformationByHandle(file.get(), &current)) return LastErrorResult();
    if (!Regular(current) || (current.dwFileAttributes & FILE_ATTRIBUTE_READONLY) ||
        !SameFile(candidate.info, current) || Size(candidate.info) != Size(current) ||
        CompareFileTime(&candidate.info.ftLastWriteTime, &current.ftLastWriteTime)) return S_FALSE;
    const auto valid = CheckGif(file.get());
    return valid == S_OK ? RemoveByHandle(file.get()) : valid;
}

constexpr detail::GifStorageClipboard kSystemClipboard{
    nullptr,
    [](void*, HANDLE& files) noexcept -> HRESULT {
        if (!OpenClipboard(nullptr)) return HRESULT_FROM_WIN32(ERROR_BUSY);
        if (IsClipboardFormatAvailable(CF_HDROP) && !(files = GetClipboardData(CF_HDROP))) {
            CloseClipboard();
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }
        return S_OK;
    },
    [](void*) noexcept { CloseClipboard(); }
};

HGLOBAL FileDrop(const std::wstring& path) noexcept {
    // DROPFILES 后紧跟以双零结尾的绝对路径列表。预先清零可覆盖列表结束符和结构体填充。
    const auto size = sizeof(DROPFILES) + (path.size() + 2) * sizeof(wchar_t);
    GlobalMemory memory(GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, size));
    if (!memory) return nullptr;
    auto* drop = static_cast<DROPFILES*>(GlobalLock(memory.get()));
    if (!drop) return nullptr;
    drop->pFiles = sizeof(DROPFILES);
    drop->fWide = TRUE;
    std::memcpy(drop + 1, path.c_str(), (path.size() + 1) * sizeof(wchar_t));
    GlobalUnlock(memory.get());
    return memory.release();
}

HGLOBAL ClipboardBytes(const void* bytes, std::size_t size) noexcept {
    GlobalMemory memory(GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, size));
    if (!memory) return nullptr;
    void* destination = GlobalLock(memory.get());
    if (!destination) return nullptr;
    std::memcpy(destination, bytes, size);
    GlobalUnlock(memory.get());
    return memory.release();
}

}  // namespace

GifClipboardFile::~GifClipboardFile() {
    if (pending_) {
        RemoveByHandle(pending_);
        CloseHandle(pending_);
    }
}

HRESULT GifClipboardFile::Prepare(std::span<const std::uint8_t> gif) noexcept {
    if (gif.empty() || gif.size() > MAXDWORD) return E_INVALIDARG;
    if (!path_.empty()) return E_UNEXPECTED;
    try {
        const auto directory = std::filesystem::absolute(std::filesystem::temp_directory_path()) / kDirectory;
        std::filesystem::create_directory(directory);
        KernelHandle guard;
        const auto check = OpenDirectory(directory, guard);
        if (check != S_OK) return FAILED(check) ? check : HRESULT_FROM_WIN32(ERROR_DIRECTORY);

        GUID id{};
        const HRESULT created = CoCreateGuid(&id);
        if (FAILED(created)) return created;
        wchar_t token[39]{};
        if (!StringFromGUID2(id, token, static_cast<int>(std::size(token)))) return E_FAIL;
        SYSTEMTIME now{};
        GetLocalTime(&now);
        wchar_t name[96]{};
        if (std::swprintf(name, std::size(name), L"%ls%04u-%02u-%02u_%02u-%02u-%02u_%ls.gif", kFilePrefix,
                          static_cast<unsigned>(now.wYear), static_cast<unsigned>(now.wMonth),
                          static_cast<unsigned>(now.wDay), static_cast<unsigned>(now.wHour),
                          static_cast<unsigned>(now.wMinute), static_cast<unsigned>(now.wSecond), token) < 0) return E_FAIL;
        std::wstring path = (directory / name).native();
        const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return LastErrorResult();
        const auto size = static_cast<DWORD>(gif.size());
        DWORD written = 0;
        HRESULT status = S_OK;
        if (!WriteFile(file, gif.data(), size, &written, nullptr)) status = LastErrorResult();
        else if (written != size) status = HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
        if (FAILED(status)) {
            RemoveByHandle(file);
            CloseHandle(file);
            return status;
        }
        pending_ = file;
        path_.swap(path);
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }
}

HRESULT GifClipboardFile::Copy(HWND owner, std::span<const std::uint8_t> gif) noexcept {
    if (!owner || path_.empty() || gif.empty()) return E_INVALIDARG;
    GlobalMemory drop(FileDrop(path_));
    if (!drop) return E_OUTOFMEMORY;
    const UINT gifFormat = RegisterClipboardFormatW(kGifFormat);
    GlobalMemory bytes(gifFormat ? ClipboardBytes(gif.data(), gif.size()) : nullptr);
    const UINT effectFormat = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
    const DWORD preferredEffect = DROPEFFECT_COPY;
    GlobalMemory effect(effectFormat ? ClipboardBytes(&preferredEffect, sizeof(preferredEffect)) : nullptr);
    // 文件及内存均在清空剪贴板前就绪。常见的占用失败可安全重试。
    if (!OpenClipboard(owner)) return HRESULT_FROM_WIN32(ERROR_BUSY);
    const CloseClipboardOnExit close;
    if (!EmptyClipboard() || !SetClipboardData(CF_HDROP, drop.get())) return LastErrorResult();
    drop.release();
    // 在剪贴板仍锁定时释放独占句柄，后续接收者可以正常读取原图。
    if (pending_) CloseHandle(std::exchange(pending_, nullptr));
    if (effect && SetClipboardData(effectFormat, effect.get())) effect.release();
    if (bytes && SetClipboardData(gifFormat, bytes.get())) bytes.release();
    return S_OK;
}

HRESULT detail::ScanGifStorage(const wchar_t* root, GifStorage& result, const GifStorageClipboard* clipboard,
                               bool expiredOnly) noexcept {
    try {
        if (!root || !std::filesystem::path(root).is_absolute() ||
            (clipboard && (!clipboard->open || !clipboard->close))) return E_INVALIDARG;
        const auto directory = std::filesystem::path(root) / kDirectory;
        KernelHandle guard;
        const auto opened = OpenDirectory(directory, guard);
        if (FAILED(opened)) return opened;
        if (opened == S_FALSE) {
            result = {};
            return S_OK;
        }
        GifStorage info;
        std::vector<Candidate> candidates;
        const auto collected = Collect(directory, info, clipboard ? &candidates : nullptr, expiredOnly);
        if (FAILED(collected)) return collected;
        if (clipboard && !candidates.empty()) {
            HANDLE files = nullptr;
            const auto acquired = clipboard->open(clipboard->context, files);
            if (acquired != S_OK) return FAILED(acquired) ? acquired : HRESULT_FROM_WIN32(ERROR_BUSY);
            struct Unlock {
                const GifStorageClipboard& clipboard;
                ~Unlock() { clipboard.close(clipboard.context); }
            } unlock{*clipboard};
            const auto protectedFiles = ProtectReferences(static_cast<HDROP>(files), candidates);
            if (FAILED(protectedFiles)) return protectedFiles;
            for (const auto& candidate : candidates) {
                const auto removed = Discard(candidate);
                if (FAILED(removed)) return removed;
            }
        }
        // 主动清理后按实际目录重新计数，包含清理过程中被占用、替换或新生成的文件。
        if (clipboard && !candidates.empty()) {
            info = {};
            const auto refreshed = Collect(directory, info, nullptr, false);
            if (FAILED(refreshed)) return refreshed;
        }
        result = info;
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    catch (...) { return E_FAIL; }
}

static HRESULT ManageStorage(GifStorage& result, const detail::GifStorageClipboard* clipboard, bool expiredOnly) noexcept {
    try {
        const auto root = std::filesystem::absolute(std::filesystem::temp_directory_path());
        return detail::ScanGifStorage(root.c_str(), result, clipboard, expiredOnly);
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    catch (...) { return E_FAIL; }
}

HRESULT InspectGifStorage(GifStorage& info) noexcept {
    return ManageStorage(info, nullptr, false);
}

HRESULT ClearGifStorage(GifStorage& remaining) noexcept {
    return ManageStorage(remaining, &kSystemClipboard, false);
}

void CleanupGifClipboardFiles() noexcept {
    GifStorage unused;
    ManageStorage(unused, &kSystemClipboard, true);
}

}  // namespace picolet
