#include <picolet/desktop/startup.h>

#include <shellapi.h>

#include <algorithm>
#include <cstring>
#include <iterator>
#include <limits>
#include <new>

namespace picolet {

namespace {

bool DrivePath(std::wstring_view path) noexcept {
    return path.size() >= 3 &&
        ((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z')) &&
        path[1] == L':' && (path[2] == L'\\' || path[2] == L'/');
}

// 仅接受有文件名的绝对路径。网络路径必须同时有服务器名和共享名；
// 扩展路径仅识别盘符及 UNC 两类，不把设备名、相对段或备用数据流当成目录。
std::wstring_view DirectoryPart(std::wstring_view path) noexcept {
    if (path.empty() || path.size() > 32767) return {};
    const bool extended = path.starts_with(L"\\\\?\\");
    const auto body = path.substr(extended ? 4 : 0);
    const bool drive = DrivePath(body);
    std::size_t start = 0;
    if (drive) start = extended ? 7 : 3;
    else if (extended && body.starts_with(L"UNC\\")) start = 8;
    else if (!extended && path.starts_with(L"\\\\")) start = 2;
    else return {};
    std::size_t parts = 0;
    for (;;) {
        const auto end = path.find_first_of(L"\\/", start);
        const auto part = path.substr(start, end - start);
        if (part.empty() || part.back() == L'.' || part.back() == L' ' ||
            part.find_first_of(L"\"<>:|?*") != part.npos ||
            std::ranges::any_of(part, [](wchar_t ch) { return ch < L' '; })) return {};
        ++parts;
        if (end == path.npos) break;
        start = end + 1;
    }
    if (!drive && parts < 3) return {};
    return path.substr(0, drive && parts == 1 ? start : start - 1);
}

// 先查本机会话的盘符映射，避免向网络盘、映射盘或设备路径发起文件查询。
// 再逐层检查目录，遇到联接、符号链接等重解析点立即停止，避免跟随到远程位置。
// 无法确认时不把“无法访问”解释为“已删除”。检查仅用于提示，不据此修改登记。
bool MissingLocalProgram(std::wstring_view path) {
    if (!DrivePath(path) || path.size() >= MAX_PATH) return false;
    const wchar_t drive[]{path[0], L':', L'\0'};
    wchar_t target[512]{};
    if (!QueryDosDeviceW(drive, target, static_cast<DWORD>(std::size(target))) ||
        !std::wstring_view(target).starts_with(L"\\Device\\HarddiskVolume")) return false;
    const wchar_t root[]{path[0], L':', L'\\', L'\0'};
    if (GetDriveTypeW(root) != DRIVE_FIXED) return false;
    std::wstring prefix(drive);
    for (std::size_t start = 3; ; ) {
        const auto end = path.find_first_of(L"\\/", start);
        prefix += L'\\';
        prefix.append(path.substr(start, end - start));
        const DWORD attributes = GetFileAttributesW(prefix.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            const DWORD error = GetLastError();
            return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
        }
        if (end == path.npos || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            !(attributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
        start = end + 1;
    }
}

// REG_SZ 的原始字节不保证对齐、以零结尾或只包含一条字符串。只截取独立的程序名，
// 兼容旧登记缺少参数或附带其他参数；不解析、显示或运行其余命令行内容。
std::wstring PreviousProgram(const StartupValue& value) {
    if ((value.type != REG_SZ && value.type != REG_EXPAND_SZ) || value.bytes.size() % sizeof(wchar_t)) return {};
    const auto count = value.bytes.size() / sizeof(wchar_t);
    if (count < 2 || count > 32768) return {};
    std::wstring buffer(count, L'\0');
    std::memcpy(buffer.data(), value.bytes.data(), value.bytes.size());
    if (buffer.find(L'\0') != count - 1) return {};
    buffer.pop_back();
    std::wstring_view line(buffer);
    const auto first = line.find_first_not_of(L" \t");
    if (first == line.npos) return {};
    line.remove_prefix(first);
    if (line.front() == L'"') {
        const auto end = line.find(L'"', 1);
        if (end == line.npos || (end + 1 < line.size() && line[end + 1] != L' ' && line[end + 1] != L'\t')) return {};
        line = line.substr(1, end - 1);
    } else {
        // 含空格却未引用的旧命令可能有多种解释，不能把目录前半段误报为丢失的文件。
        line = line.substr(0, line.find_first_of(L" \t"));
        if (line.size() < 4 || CompareStringOrdinal(line.data() + line.size() - 4, 4, L".exe", 4, TRUE) != CSTR_EQUAL)
            return {};
    }
    // 拒绝无法配对的 UTF-16 代理项，避免显示成替代字符后与真正的磁盘名称混淆。
    if ((value.type == REG_EXPAND_SZ && line.find(L'%') != line.npos) || DirectoryPart(line).empty() ||
        !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, line.data(), static_cast<int>(line.size()),
                             nullptr, 0, nullptr, nullptr)) return {};
    return std::wstring(line);
}

}  // namespace

HRESULT ProgramDirectory(std::wstring_view executable, std::wstring& directory) noexcept {
    const auto part = DirectoryPart(executable);
    if (part.empty()) return E_INVALIDARG;
    try {
        directory = std::wstring(part);
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

HRESULT InspectStartup(const StartupValue& value, std::wstring_view current, StartupLocation& out) noexcept {
    StartupLocation result;
    if (value.present) {
        std::wstring expected;
        const HRESULT built = BuildStartupCommand(current, expected);
        if (built == E_OUTOFMEMORY) return built;
        const auto size = (expected.size() + 1) * sizeof(wchar_t);
        result.changed = FAILED(built) || value.type != REG_SZ || value.bytes.size() != size ||
                         std::memcmp(value.bytes.data(), expected.c_str(), size) != 0;
        if (result.changed) {
            try {
                result.previous = PreviousProgram(value);
                result.missing = result.previous != current && MissingLocalProgram(result.previous);
            } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
        }
    }
    out = std::move(result);
    return S_OK;
}

HRESULT CurrentExecutablePath(std::wstring& path) noexcept {
    try {
        std::wstring buffer(256, L'\0');
        for (;;) {
            const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
            if (!length) return LastErrorResult();
            if (length < buffer.size()) {
                buffer.resize(length);
                path = std::move(buffer);
                return S_OK;
            }
            if (buffer.size() >= 32768) return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);
            buffer.resize((std::min)(buffer.size() * 2, std::size_t{32768}));
        }
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

HRESULT BuildStartupCommand(std::wstring_view executable, std::wstring& command) noexcept {
    const bool drive = DrivePath(executable);
    const bool unc = executable.size() > 2 && executable[0] == L'\\' && executable[1] == L'\\';
    if ((!drive && !unc) || executable.find(L'"') != executable.npos || executable.find(L'\0') != executable.npos)
        return E_INVALIDARG;
    constexpr std::wstring_view suffix = L"\" --autostart";
    if (executable.size() > 260 - 1 - suffix.size()) return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);
    try {
        std::wstring built = L"\"";
        built.append(executable);
        built.append(suffix);
        command = std::move(built);
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

bool IsAutostartCommandLine(const wchar_t* commandLine) noexcept {
    if (!commandLine) return false;
    int count = 0;
    auto** arguments = CommandLineToArgvW(commandLine, &count);
    if (!arguments) return false;
    bool found = false;
    for (int i = 1; i < count; ++i) {
        if (std::wstring_view(arguments[i]) == L"--autostart") { found = true; break; }
    }
    LocalFree(arguments);
    return found;
}

HRESULT AcquireInstanceLock(const wchar_t* name, bool waitForPrevious, KernelHandle& lock) noexcept {
    constexpr ULONGLONG waitLimit = 8000;
    const auto started = GetTickCount64();
    for (;;) {
        SetLastError(ERROR_SUCCESS);
        KernelHandle candidate(CreateMutexExW(nullptr, name, 0, SYNCHRONIZE));
        const DWORD error = GetLastError();
        if (candidate && error != ERROR_ALREADY_EXISTS) {
            lock.reset(candidate.release());
            return S_OK;
        }
        // 使用另一个管理员账户接手时，旧互斥体可能拒绝访问。等旧进程退出后即可重新创建。
        if (!candidate && error != ERROR_ACCESS_DENIED) return LastErrorResult();
        if (!waitForPrevious) return S_FALSE;
        // 每次先释放本次打开的句柄，旧实例关闭最后一个句柄时，名称才能从系统中移除。
        candidate.reset();
        if (GetTickCount64() - started >= waitLimit) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        Sleep(50);
    }
}

HRESULT StartupRegistration::Read(StartupValue& value) const noexcept {
    HKEY raw = nullptr;
    LSTATUS status = RegOpenKeyExW(root_, subkey_, 0, KEY_QUERY_VALUE, &raw);
    if (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) { value = {}; return S_OK; }
    if (status != ERROR_SUCCESS) return HRESULT_FROM_WIN32(status);
    const UniqueHandle<HKEY, RegCloseKey> key(raw);
    try {
        StartupValue read;
        DWORD size = 0;
        status = RegQueryValueExW(key.get(), kStartupValue, nullptr, &read.type, nullptr, &size);
        if (status == ERROR_FILE_NOT_FOUND) { value = {}; return S_OK; }
        if (status != ERROR_SUCCESS) return HRESULT_FROM_WIN32(status);
        // 两次查询之间允许外部更新值；限制重试次数，避免设置窗口被持续写入者阻塞。
        for (int attempt = 0; attempt < 3; ++attempt) {
            read.bytes.resize(size);
            BYTE dummy = 0;
            status = RegQueryValueExW(key.get(), kStartupValue, nullptr, &read.type,
                                     size ? read.bytes.data() : &dummy, &size);
            if (status == ERROR_FILE_NOT_FOUND) { value = {}; return S_OK; }
            if (status == ERROR_MORE_DATA) continue;
            if (status != ERROR_SUCCESS) return HRESULT_FROM_WIN32(status);
            read.present = true;
            read.bytes.resize(size);
            value = std::move(read);
            return S_OK;
        }
        return HRESULT_FROM_WIN32(ERROR_RETRY);
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

HRESULT StartupRegistration::Restore(const StartupValue& value) const noexcept {
    if (value.bytes.size() > (std::numeric_limits<DWORD>::max)()) return E_INVALIDARG;
    HKEY raw = nullptr;
    const LSTATUS opened = value.present
        ? RegCreateKeyExW(root_, subkey_, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &raw, nullptr)
        : RegOpenKeyExW(root_, subkey_, 0, KEY_SET_VALUE, &raw);
    if (!value.present && (opened == ERROR_FILE_NOT_FOUND || opened == ERROR_PATH_NOT_FOUND)) return S_OK;
    if (opened != ERROR_SUCCESS) return HRESULT_FROM_WIN32(opened);
    const UniqueHandle<HKEY, RegCloseKey> key(raw);
    const LSTATUS status = value.present
        ? RegSetValueExW(key.get(), kStartupValue, 0, value.type, value.bytes.data(), static_cast<DWORD>(value.bytes.size()))
        : RegDeleteValueW(key.get(), kStartupValue);
    return !value.present && status == ERROR_FILE_NOT_FOUND ? S_OK : HRESULT_FROM_WIN32(status);
}

HRESULT StartupRegistration::SetEnabled(bool enabled, std::wstring_view executable, StartupValue* previous) const noexcept {
    try {
        StartupValue desired;
        if (enabled) {
            std::wstring command;
            const HRESULT built = BuildStartupCommand(executable, command);
            if (FAILED(built)) return built;
            desired.present = true;
            desired.type = REG_SZ;
            desired.bytes.resize((command.size() + 1) * sizeof(wchar_t));
            std::memcpy(desired.bytes.data(), command.c_str(), desired.bytes.size());
        }
        StartupValue before;
        const HRESULT read = Read(before);
        if (FAILED(read)) return read;
        const bool unchanged = before == desired;
        if (previous) *previous = std::move(before);
        return unchanged ? S_FALSE : Restore(desired);
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

HRESULT TrayStartupRetry::Begin(HWND window, ULONGLONG now) noexcept {
    Stop();
    if (!window || !IsWindow(window)) return E_INVALIDARG;
    SetLastError(ERROR_SUCCESS);
    const UINT_PTR timer = SetTimer(window, kTimer, 1000, nullptr);
    if (!timer) return LastErrorResult();
    window_ = window;
    timer_ = timer;
    started_ = now;
    return S_OK;
}

void TrayStartupRetry::Stop() noexcept {
    if (timer_) KillTimer(window_, timer_);
    timer_ = 0;
    window_ = nullptr;
}

}  // namespace picolet
