#include <picolet/desktop/quick_save.h>

#include <picolet/desktop/export.h>
#include <picolet/desktop/preferences.h>
#include <picolet/desktop/startup.h>
#include <picolet/win32.h>

#include <shlobj.h>

#include <algorithm>
#include <string_view>

namespace picolet {
namespace {

constexpr wchar_t kQuickSave[] = L"QuickSave";
const HRESULT kTooLong = HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);
const HRESULT kInvalidData = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);

bool EqualIgnoreCase(std::wstring_view value, std::wstring_view expected) noexcept {
    return value.size() == expected.size() &&
           CompareStringOrdinal(value.data(), static_cast<int>(value.size()), expected.data(),
                                static_cast<int>(expected.size()), TRUE) == CSTR_EQUAL;
}

// Windows 对带扩展名的设备名也按设备处理，COM、LPT 还接受上标 1、2、3。
// 先截取首个点之前的部分并移除尾部空格，防止 NUL.txt、CON .png 等变体绕过判断。
bool DeviceName(std::wstring_view name) noexcept {
    auto base = name.substr(0, name.find(L'.'));
    while (!base.empty() && base.back() == L' ') base.remove_suffix(1);
    for (const auto* reserved : {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$", L"CLOCK$"})
        if (EqualIgnoreCase(base, reserved)) return true;
    return base.size() == 4 && std::wstring_view(L"0123456789¹²³").find(base[3]) != base.npos &&
           (EqualIgnoreCase(base.substr(0, 3), L"COM") || EqualIgnoreCase(base.substr(0, 3), L"LPT"));
}

// 模板只能生成单个文件名。目录由文件夹选择器提供，校验时复用绝对路径解析，
// 不允许相对段、特殊设备路径、内嵌零或备用数据流。在设置读取阶段不访问可能离线的目录。
HRESULT ValidateOptions(const QuickSaveOptions& options, bool checkDirectory) {
    if (options.directory.empty()) return E_INVALIDARG;
    if (options.directory.size() >= 32767) return kTooLong;
    std::wstring sample;
    const auto named = QuickSaveName(options, {1, 1}, {2000, 1, 0, 1, 0, 0, 0, 0}, 1, sample);
    if (FAILED(named)) return named;
    auto path = options.directory;
    if (path.back() != L'\\' && path.back() != L'/') path += L'\\';
    if (path.size() + sample.size() > 32767) return kTooLong;
    std::wstring directory;
    const auto parsed = ProgramDirectory(path + sample, directory);
    if (FAILED(parsed) || !checkDirectory) return parsed;
    const auto attributes = GetFileAttributesW(directory.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) return LastErrorResult();
    return attributes & FILE_ATTRIBUTE_DIRECTORY ? S_OK : HRESULT_FROM_WIN32(ERROR_DIRECTORY);
}

HRESULT Defaults(QuickSaveOptions& options) {
    PWSTR path = nullptr;
    const auto status = SHGetKnownFolderPath(FOLDERID_Pictures, KF_FLAG_DONT_VERIFY, nullptr, &path);
    const UniqueHandle<PWSTR, CoTaskMemFree> owned(path);
    if (FAILED(status)) return status;
    QuickSaveOptions defaults;
    defaults.directory = path;
    options = std::move(defaults);
    return S_FALSE;
}

}  // namespace

HRESULT ReadQuickSave(QuickSaveOptions& options) noexcept {
    try {
        HKEY raw = nullptr;
        auto status = RegOpenKeyExW(HKEY_CURRENT_USER, kUserPreferencePath, 0, KEY_QUERY_VALUE, &raw);
        if (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) return Defaults(options);
        if (status != ERROR_SUCCESS) return HRESULT_FROM_WIN32(status);
        const UniqueHandle<HKEY, RegCloseKey> key(raw);
        DWORD type = 0, bytes = 0;
        status = RegQueryValueExW(raw, kQuickSave, nullptr, &type, nullptr, &bytes);
        if (status == ERROR_FILE_NOT_FOUND) return Defaults(options);
        if (status != ERROR_SUCCESS) return HRESULT_FROM_WIN32(status);
        // 按原始长度读取，不能让系统为错误配置补零。合法布局严格为“目录\0模板\0\0”。
        if (type != REG_MULTI_SZ || bytes < 5 * sizeof(wchar_t) || bytes % sizeof(wchar_t) ||
            bytes > (32767 + 1024 + 3) * sizeof(wchar_t)) return kInvalidData;
        std::wstring data(bytes / sizeof(wchar_t), L'\0');
        status = RegQueryValueExW(raw, kQuickSave, nullptr, &type, reinterpret_cast<BYTE*>(data.data()), &bytes);
        if (status != ERROR_SUCCESS) return HRESULT_FROM_WIN32(status);
        if (type != REG_MULTI_SZ || bytes != data.size() * sizeof(wchar_t) || data.back()) return kInvalidData;
        const auto split = data.find(L'\0');
        if (!split || split >= data.size() - 3 || data.find(L'\0', split + 1) != data.size() - 2) return kInvalidData;
        QuickSaveOptions result{data.substr(0, split), data.substr(split + 1, data.size() - split - 3)};
        const auto valid = ValidateOptions(result, false);
        if (FAILED(valid)) return valid == E_OUTOFMEMORY ? valid : kInvalidData;
        options = std::move(result);
        return S_OK;
    } catch (...) { return E_OUTOFMEMORY; }
}

HRESULT WriteQuickSave(const QuickSaveOptions& options) noexcept {
    try {
        const auto valid = ValidateOptions(options, true);
        if (FAILED(valid)) return valid;
        std::wstring data = options.directory;
        data.push_back(L'\0');
        data += options.pattern;
        data.push_back(L'\0'); // c_str 另带一个结束零，构成 REG_MULTI_SZ 所需的双零。
        return HRESULT_FROM_WIN32(RegSetKeyValueW(HKEY_CURRENT_USER, kUserPreferencePath, kQuickSave, REG_MULTI_SZ,
            data.c_str(), static_cast<DWORD>((data.size() + 1) * sizeof(wchar_t))));
    } catch (...) { return E_OUTOFMEMORY; }
}

HRESULT QuickSaveName(const QuickSaveOptions& options, SIZE size, const SYSTEMTIME& time,
                      unsigned sequence, std::wstring& name) noexcept {
    FILETIME checked{};
    if (size.cx <= 0 || size.cy <= 0 || !sequence || !SystemTimeToFileTime(&time, &checked)) return E_INVALIDARG;
    std::wstring_view pattern(options.pattern);
    if (pattern.size() > 1024) return kTooLong;
    if (pattern.size() >= 4 && EqualIgnoreCase(pattern.substr(pattern.size() - 4), L".png")) pattern.remove_suffix(4);
    if (pattern.empty() || pattern.front() == L' ' || pattern.back() == L'.' || pattern.back() == L' ' ||
        pattern.find_first_of(L"\\/:*?\"<>|") != pattern.npos ||
        std::ranges::any_of(pattern, [](wchar_t c) { return c < 32; }) ||
        !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, pattern.data(), static_cast<int>(pattern.size()),
                             nullptr, 0, nullptr, nullptr)) return E_INVALIDARG;
    try {
        std::wstring result;
        const auto append = [&](unsigned value, std::size_t width) {
            const auto digits = std::to_wstring(value);
            if (digits.size() < width) result.append(width - digits.size(), L'0');
            result += digits;
        };
        bool numbered = false;
        for (std::size_t i = 0; i < pattern.size(); ++i) {
            if (pattern[i] == L'}') return E_INVALIDARG;
            if (pattern[i] != L'{') { result += pattern[i]; continue; }
            const auto end = pattern.find(L'}', i + 1);
            if (end == pattern.npos) return E_INVALIDARG;
            const auto token = pattern.substr(i + 1, end - i - 1);
            if (token == L"yyyy") append(time.wYear, 4);
            else if (token == L"MM") append(time.wMonth, 2);
            else if (token == L"dd") append(time.wDay, 2);
            else if (token == L"HH") append(time.wHour, 2);
            else if (token == L"mm") append(time.wMinute, 2);
            else if (token == L"ss") append(time.wSecond, 2);
            else if (token == L"w") append(size.cx, 1);
            else if (token == L"h") append(size.cy, 1);
            else if (token == L"n") { append(sequence, 3); numbered = true; }
            else return E_INVALIDARG;
            i = end;
        }
        if (DeviceName(result)) return E_INVALIDARG;
        if (!numbered && sequence > 1) { result += L'_'; append(sequence, 3); }
        result += L".png";
        if (result.size() > 255) return kTooLong;
        name.swap(result);
        return S_OK;
    } catch (...) { return E_OUTOFMEMORY; }
}

HRESULT detail::RunQuickSave(HWND owner, const Image& image, const QuickSaveOptions& options,
                             std::wstring& savedPath, QuickSaveWriter writer, PngProgress observer) noexcept {
    if (image.empty() || !writer) return E_INVALIDARG;
    try {
        const auto valid = ValidateOptions(options, true);
        if (FAILED(valid)) return valid;
        std::wstring prefix = options.directory;
        if (prefix.back() != L'\\' && prefix.back() != L'/') prefix += L'\\';
        SYSTEMTIME time{};
        GetLocalTime(&time);
        for (unsigned n = 1; n != 0; ++n) {
            std::wstring path;
            const auto named = QuickSaveName(options, {image.width(), image.height()}, time, n, path);
            if (FAILED(named)) return named;
            if (prefix.size() + path.size() > 32767) return kTooLong;
            path.insert(0, prefix);
            if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) continue;
            const auto error = GetLastError();
            if (error != ERROR_FILE_NOT_FOUND) return HRESULT_FROM_WIN32(error);
            // 查询只用于跳过已有名称。真正的互斥由 PNG 编码器禁止覆盖的最终移动保证。
            const auto status = writer(owner, path.c_str(), image, false, observer);
            if (status == HRESULT_FROM_WIN32(ERROR_FILE_EXISTS) || status == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS) ||
                ((status == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED) || status == HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION)) &&
                 GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES))
                continue;
            if (status == S_OK) savedPath.swap(path);
            return status;
        }
        return HRESULT_FROM_WIN32(ERROR_FILE_EXISTS);
    } catch (...) { return E_OUTOFMEMORY; }
}

HRESULT QuickSavePng(HWND owner, const Image& image, const QuickSaveOptions& options, std::wstring& savedPath) noexcept {
    return detail::RunQuickSave(owner, image, options, savedPath, detail::SavePngWithProgress);
}

}  // namespace picolet
