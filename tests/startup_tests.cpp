// 测试进程将 HKCU 重定向到临时子键。真实 Run 项、用户快捷键和贴图偏好始终不参与写入。
#include <picolet/resources/resources.h>
#include <picolet/desktop/settings.h>
#include <picolet/desktop/capture_menu.h>
#include <picolet/desktop/gif_options.h>
#include <picolet/desktop/pin_menu.h>
#include <picolet/desktop/quick_save.h>
#include <picolet/desktop/shortcut_dialog.h>
#include "../app/history.h"

#include <commctrl.h>
#include <objbase.h>
#include <shellapi.h>
#include <sddl.h>

#include <cstring>
#include <cwchar>
#include <exception>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {
using namespace picolet;

void Check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

// 先持有真实 HKCU 的独立句柄，再覆盖预定义句柄；析构先恢复映射，再删除本测试自己的整棵子树。
class RegistrySandbox {
public:
    RegistrySandbox() {
        HKEY raw = nullptr;
        // 空子键会让 RegOpenKeyEx 返回预定义句柄，覆盖 HKCU 后该句柄也会指向沙箱。
        Check(RegOpenCurrentUser(KEY_ALL_ACCESS, &raw) == ERROR_SUCCESS, "无法打开测试注册表根键");
        original_.reset(raw);
        Check(SUCCEEDED(StartupRegistration(original_.get()).Read(realBefore_)), "无法记录真实启动项");
        path_ = L"Software\\Picolet_Test_Startup_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64());
        Check(RegCreateKeyExW(original_.get(), path_.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &raw, nullptr)
              == ERROR_SUCCESS, "无法创建临时注册表子键");
        root_.reset(raw);
        if (RegOverridePredefKey(HKEY_CURRENT_USER, root_.get()) != ERROR_SUCCESS) {
            root_.reset();
            RegDeleteTreeW(original_.get(), path_.c_str());
            throw std::runtime_error("无法隔离测试进程的 HKCU");
        }
        overridden_ = true;
    }

    ~RegistrySandbox() {
        if (overridden_) RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
        root_.reset();
        RegDeleteTreeW(original_.get(), path_.c_str());
    }

    HKEY root() const noexcept { return root_.get(); }
    void CheckRealUnchanged() const {
        StartupValue after;
        Check(SUCCEEDED(StartupRegistration(original_.get()).Read(after)) && after == realBefore_, "测试改变了真实启动项");
    }

private:
    UniqueHandle<HKEY, RegCloseKey> original_;
    UniqueHandle<HKEY, RegCloseKey> root_;
    std::wstring path_;
    StartupValue realBefore_;
    bool overridden_ = false;
};

StartupValue ReadValue(const StartupRegistration& registration) {
    StartupValue value;
    Check(SUCCEEDED(registration.Read(value)), "启动项读取失败");
    return value;
}

std::wstring Command(const StartupValue& value) {
    Check(value.present && value.type == REG_SZ && value.bytes.size() >= sizeof(wchar_t) &&
          value.bytes.size() % sizeof(wchar_t) == 0, "启动命令不是 REG_SZ");
    std::wstring command(value.bytes.size() / sizeof(wchar_t), L'\0');
    std::memcpy(command.data(), value.bytes.data(), value.bytes.size());
    Check(command.back() == L'\0', "启动命令没有终止符");
    command.pop_back();
    return command;
}

void TestCommand() {
    std::wstring command;
    Check(BuildStartupCommand(L"C:\\中文 目录\\Picolet.exe", command) == S_OK &&
          command == L"\"C:\\中文 目录\\Picolet.exe\" --autostart", "中文及空格路径转义错误");
    Check(IsAutostartCommandLine(command.c_str()), "生成的启动命令未识别自启动参数");
    Check(BuildStartupCommand(L"\\\\服务器\\共享目录\\Picolet.exe", command) == S_OK, "UNC 路径被拒绝");
    Check(!IsAutostartCommandLine(L"\"C:\\--autostart\\Picolet.exe\""), "把程序路径当成自启动参数");
    Check(!IsAutostartCommandLine(L"Picolet.exe --autostart-extra --AUTOSTART") &&
          !IsAutostartCommandLine(L"Picolet.exe \"prefix --autostart\""), "自启动参数不是精确匹配");
    Check(IsAutostartCommandLine(L"Picolet.exe \"--autostart\"") && !IsAutostartCommandLine(nullptr), "引号参数或空命令行处理错误");
    const std::wstring unchanged = command;
    for (const auto* invalid : {L"", L"Picolet.exe", L"C:Picolet.exe", L"C:\\bad\"path.exe"})
        Check(BuildStartupCommand(invalid, command) == E_INVALIDARG && command == unchanged, "非法路径改写了输出");
    const std::wstring embedded(L"C:\\bad\0path.exe", 15);
    Check(BuildStartupCommand(embedded, command) == E_INVALIDARG, "未拒绝内嵌零路径");
    std::wstring boundary = L"C:\\";
    boundary.append(260 - std::wstring_view(L"\"\" --autostart").size() - boundary.size(), L'x');
    Check(BuildStartupCommand(boundary, command) == S_OK && command.size() == 260, "260 字符边界被错误拒绝");
    const auto maximum = command;
    boundary.push_back(L'x');
    Check(BuildStartupCommand(boundary, command) == HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE) &&
          command == maximum, "超长命令被截断或未报告错误");
    std::wstring current;
    Check(CurrentExecutablePath(current) == S_OK && !current.empty(), "无法获取实际程序路径");
}

// 只生成不会创建的本地文件名，避免依赖测试工程所在盘符或触碰用户的文件。
std::wstring MissingProgram() {
    wchar_t root[MAX_PATH]{};
    const auto length = GetWindowsDirectoryW(root, MAX_PATH);
    Check(length >= 3 && length < MAX_PATH && root[1] == L':', "无法取得本地系统盘符");
    return std::wstring(root, 3) + L"Picolet_旧版本_" + std::to_wstring(GetCurrentProcessId()) +
           L"_" + std::to_wstring(GetTickCount64()) + L".exe";
}

void TestStartupLocation() {
    const auto stored = [](const std::wstring& command, DWORD type = REG_SZ) {
        StartupValue value{true, type, {}};
        value.bytes.resize((command.size() + 1) * sizeof(wchar_t));
        std::memcpy(value.bytes.data(), command.c_str(), value.bytes.size());
        return value;
    };
    std::wstring current, standard, directory;
    Check(CurrentExecutablePath(current) == S_OK && BuildStartupCommand(current, standard) == S_OK,
          "无法生成当前程序的自启动命令");
    StartupLocation location{true, true, L"过期诊断"};
    const auto inspect = [&](const StartupValue& value, bool changed, std::wstring_view previous, bool missing) {
        Check(InspectStartup(value, current, location) == S_OK && location.changed == changed &&
              location.previous == previous && location.missing == missing, "自启动旧路径、变更或失效状态错误");
    };
    inspect({}, false, {}, false);
    const auto old = MissingProgram();
    inspect(stored(L"\"" + old + L"\" --autostart"), true, old, true);
    inspect(stored(standard), false, {}, false);
    inspect(stored(L"\"" + current + L"\""), true, current, false);
    inspect(stored(standard, REG_EXPAND_SZ), true, current, false);
    inspect(stored(L"\"" + current + L"\" --other \"C:\\秘密 参数\""), true, current, false);
    Check(InspectStartup(stored(standard), old, location) == S_OK && location.changed &&
          !location.missing && location.previous == current, "仍存在的旧程序被误报为失效");
    inspect(stored(old + L" --old"), true, old, true);
    const std::wstring remote = L"\\\\picolet.invalid\\共享\\旧 目录\\版本.exe";
    inspect(stored(L"\"" + remote + L"\" --autostart"), true, remote, false);
    const std::wstring longDir = L"\\\\?\\C:\\" + std::wstring(180, L'中') + L"\\" + std::wstring(150, L'x');
    const std::wstring longExe = longDir + L"\\Picolet.exe";
    inspect(stored(L"\"" + longExe + L"\""), true, longExe, false);
    Check(InspectStartup(stored(standard), longExe, location) == S_OK && location.changed &&
          location.previous == current, "当前路径超出登记限制时丢失了移动提示");
    Check(ProgramDirectory(longExe, directory) == S_OK && directory == longDir &&
          ProgramDirectory(remote, directory) == S_OK && directory == L"\\\\picolet.invalid\\共享\\旧 目录" &&
          ProgramDirectory(L"\\\\?\\UNC\\服务器\\共享\\程序.exe", directory) == S_OK && directory == L"\\\\?\\UNC\\服务器\\共享" &&
          ProgramDirectory(L"C:\\Picolet.exe", directory) == S_OK && directory == L"C:\\", "根目录、长路径或共享目录解析错误");
    for (const auto* invalid : {L"", L"relative.exe", L"C:相对目录\\Picolet.exe", L"C:\\目录\\", L"\\\\服务器\\共享",
                                L"\\\\.\\NUL", L"C:\\..\\错误.exe", L"C:\\a\"b.exe"}) {
        Check(ProgramDirectory(invalid, directory) == E_INVALIDARG && directory == L"C:\\", "非法路径覆盖了已有目录");
        inspect(stored(std::wstring(L"\"") + invalid + L"\" --autostart"), true, {}, false);
    }
    inspect(stored(standard, REG_BINARY), true, {}, false);
    inspect(stored(L"\"%TEMP%\\旧版.exe\" --autostart", REG_EXPAND_SZ), true, {}, false);
    inspect(stored(L"C:\\Program Files\\Picolet.exe --autostart"), true, {}, false);
    inspect(stored(L"\"C:\\旧版.exe\"多余内容"), true, {}, false);
    inspect(stored(std::wstring(L"\"C:\\") + wchar_t{0xd800} + L".exe\""), true, {}, false);
    inspect(stored(standard + L'\0' + standard), true, {}, false);
    inspect(stored(std::wstring(32768, L'a')), true, {}, false);
    auto truncated = stored(standard);
    truncated.bytes.pop_back();
    inspect(truncated, true, {}, false);
    truncated.bytes.pop_back();
    inspect(truncated, true, {}, false);
}

void TestRegistration(HKEY root) {
    const StartupRegistration registration;
    Check(!ReadValue(registration).present, "新环境不应启用自启动");
    Check(registration.SetEnabled(false, L"ignored") == S_FALSE, "关闭不存在的启动项不幂等");
    HKEY raw = nullptr;
    Check(RegOpenKeyExW(root, kStartupKey, 0, KEY_QUERY_VALUE, &raw) == ERROR_FILE_NOT_FOUND, "只读查询创建了 Run 键");
    StartupValue before;
    Check(registration.SetEnabled(true, L"C:\\中文 空格\\Picolet.exe", &before) == S_OK && !before.present,
          "未保存原本不存在的启动项状态");
    const auto enabled = ReadValue(registration);
    Check(Command(enabled) == L"\"C:\\中文 空格\\Picolet.exe\" --autostart", "注册表启动命令错误");
    Check(RegOpenKeyExW(root, kStartupKey, 0, KEY_NOTIFY | KEY_SET_VALUE | KEY_QUERY_VALUE, &raw) == ERROR_SUCCESS,
          "无法打开测试 Run 键");
    const UniqueHandle<HKEY, RegCloseKey> key(raw);
    const DWORD unrelated = 123;
    Check(RegSetValueExW(key.get(), L"其他程序", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&unrelated), sizeof(unrelated))
          == ERROR_SUCCESS, "无法创建无关测试项");
    const KernelHandle notification(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    Check(notification && RegNotifyChangeKeyValue(key.get(), FALSE, REG_NOTIFY_CHANGE_LAST_SET, notification.get(), TRUE)
          == ERROR_SUCCESS, "无法监听重复写入");
    Check(registration.SetEnabled(true, L"C:\\中文 空格\\Picolet.exe") == S_FALSE &&
          WaitForSingleObject(notification.get(), 0) == WAIT_TIMEOUT, "未变化的启动项仍被写入");
    Check(registration.SetEnabled(true, L"D:\\新目录\\Picolet.exe", &before) == S_OK && before == enabled,
          "显式保存没有更新移动后的程序位置");
    Check(registration.Restore(before) == S_OK && ReadValue(registration) == enabled, "没有精确恢复旧路径");
    StartupLocation location;
    Check(InspectStartup(ReadValue(registration), L"C:\\中文 空格\\Picolet.exe", location) == S_OK &&
          !location.changed && !location.missing && location.previous.empty(), "还原原登记后仍提示路径变化");
    Check(registration.SetEnabled(false, {}) == S_OK && !ReadValue(registration).present &&
          registration.SetEnabled(false, {}) == S_FALSE, "关闭启动项失败");
    DWORD queried = 0, size = sizeof(queried);
    Check(RegQueryValueExW(key.get(), L"其他程序", nullptr, nullptr, reinterpret_cast<BYTE*>(&queried), &size)
          == ERROR_SUCCESS && queried == unrelated, "关闭自启动影响了其他程序");
    const StartupValue rawValue{true, REG_EXPAND_SZ, {0x01, 0x03, 0x00, 0x7f, 0xff}};
    Check(registration.Restore(rawValue) == S_OK && ReadValue(registration) == rawValue, "恢复改变了原始类型或字节");
    const StartupRegistration invalid(nullptr, L"Run");
    StartupValue output = rawValue;
    Check(invalid.Read(output) == HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE) && output == rawValue,
          "读取失败丢失错误码或覆盖了输出");
    Check(invalid.Restore(rawValue) == HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE), "写入失败丢失系统错误码");
    Check(registration.Restore({}) == S_OK, "无法清理测试启动项");
}

void TestCommit(HKEY root) {
    const StartupRegistration registration;
    auto current = DefaultShortcuts();
    current[0] = {};
    auto requested = current;
    requested[ShortcutIndex(Shortcut::Copy)] = {};
    int calls = 0;
    const auto success = [&](const ShortcutBindings& bindings) noexcept {
        ++calls;
        return bindings == requested ? ShortcutResult{} : ShortcutResult{ShortcutError::Storage};
    };
    auto result = CommitSettings(registration, false, {}, current, current, success);
    Check(result.succeeded() && calls == 0, "无变更保存仍提交快捷键");
    auto duplicate = requested;
    duplicate[ShortcutIndex(Shortcut::Save)] = duplicate[ShortcutIndex(Shortcut::Pin)];
    result = CommitSettings(registration, true, L"C:\\Picolet.exe", current, duplicate, success);
    Check(result.shortcut.error == ShortcutError::Duplicate && !ReadValue(registration).present && calls == 0,
          "快捷键验证失败前写入了自启动");
    result = CommitSettings(registration, true, L"relative.exe", current, requested, success);
    Check(FAILED(result.startup) && calls == 0, "自启动写入失败后仍提交了快捷键");
    const auto failing = [&](const ShortcutBindings&) noexcept {
        ++calls;
        return ShortcutResult{ShortcutError::Storage};
    };
    result = CommitSettings(registration, true, L"C:\\Picolet.exe", current, requested, failing);
    Check(!result.succeeded() && SUCCEEDED(result.rollback) && !ReadValue(registration).present,
          "快捷键失败后没有恢复原本不存在的启动项");
    const StartupValue original{true, REG_BINARY, {0x31, 0x00, 0x72}};
    Check(registration.Restore(original) == S_OK, "无法准备恢复测试");
    result = CommitSettings(registration, false, {}, current, requested, failing);
    Check(SUCCEEDED(result.rollback) && ReadValue(registration) == original, "回滚没有精确恢复原始字节");
    result = CommitSettings(registration, true, L"C:\\Picolet.exe", current, requested, success);
    Check(result.succeeded() && Command(ReadValue(registration)) == L"\"C:\\Picolet.exe\" --autostart",
          "同时提交两类设置失败");
    result = CommitSettings(StartupRegistration(nullptr, L"Run"), std::nullopt, {}, current, requested, success);
    Check(result.succeeded(), "不可编辑的自启动阻碍了快捷键保存");
    HKEY raw = nullptr;
    Check(RegCreateKeyExW(root, L"回滚失败", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &raw, nullptr) == ERROR_SUCCESS,
          "无法创建回滚失败测试键");
    UniqueHandle<HKEY, RegCloseKey> transient(raw);
    const StartupRegistration broken(transient.get(), L"Run");
    Check(broken.Restore(original) == S_OK, "无法准备回滚失败快照");
    result = CommitSettings(broken, true, L"C:\\Picolet.exe", current, requested,
        [&](const ShortcutBindings&) noexcept {
            // 刻意使借用的测试句柄失效，模拟提交后存储不可用；不用真实键或修改系统 ACL。
            transient.reset();
            return ShortcutResult{ShortcutError::Storage};
        });
    Check(FAILED(result.rollback) && !result.succeeded(), "回滚失败被误报为保存成功");
    Check(registration.Restore({}) == S_OK, "无法清理提交测试");
}

// 仅更改临时键的 DACL，保留查询权限、拒绝新句柄写入；原先借用的管理句柄用于恢复权限。
// 构造阶段只准备描述符，Deny 才改变权限，便于在两类设置提交之间模拟真实 ERROR_ACCESS_DENIED。
class WriteDenial {
public:
    explicit WriteDenial(HKEY key) : key_(key) {
        DWORD size = 0;
        Check(RegGetKeySecurity(key_, DACL_SECURITY_INFORMATION, nullptr, &size) == ERROR_INSUFFICIENT_BUFFER,
              "无法读取测试键权限大小");
        original_.resize(size);
        Check(RegGetKeySecurity(key_, DACL_SECURITY_INFORMATION, original_.data(), &size) == ERROR_SUCCESS,
              "无法记录测试键权限");
        SECURITY_DESCRIPTOR_CONTROL control = 0;
        DWORD revision = 0;
        Check(GetSecurityDescriptorControl(original_.data(), &control, &revision), "无法读取权限继承标志");
        restoreFlags_ = DACL_SECURITY_INFORMATION | ((control & SE_DACL_PROTECTED)
            ? PROTECTED_DACL_SECURITY_INFORMATION : UNPROTECTED_DACL_SECURITY_INFORMATION);
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        Check(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(D;;0x0002;;;WD)(A;;KA;;;WD)",
              SDDL_REVISION_1, &descriptor, nullptr), "无法创建拒绝写入的测试权限");
        denied_.reset(descriptor);
    }
    ~WriteDenial() { Restore(); }
    HRESULT Deny() noexcept {
        const LSTATUS status = RegSetKeySecurity(key_, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                                denied_.get());
        if (status == ERROR_SUCCESS) active_ = true;
        return HRESULT_FROM_WIN32(status);
    }
    HRESULT Restore() noexcept {
        if (!active_) return S_OK;
        const LSTATUS status = RegSetKeySecurity(key_, restoreFlags_, original_.data());
        if (status == ERROR_SUCCESS) active_ = false;
        return HRESULT_FROM_WIN32(status);
    }

private:
    HKEY key_;
    std::vector<BYTE> original_;
    UniqueHandle<HLOCAL, LocalFree> denied_;
    SECURITY_INFORMATION restoreFlags_ = 0;
    bool active_ = false;
};

void TestPermissionFailures(HKEY root) {
    const StartupRegistration registration(root, L"权限拒绝\\Run");
    const StartupValue original{true, REG_BINARY, {0x71, 0x51}};
    Check(registration.Restore(original) == S_OK, "无法准备权限失败测试");
    HKEY raw = nullptr;
    Check(RegOpenKeyExW(root, L"权限拒绝\\Run", 0, KEY_ALL_ACCESS, &raw) == ERROR_SUCCESS, "无法管理临时键权限");
    const UniqueHandle<HKEY, RegCloseKey> key(raw);
    WriteDenial denial(key.get());
    Check(denial.Deny() == S_OK && ReadValue(registration) == original, "拒绝写入时丢失查询权限");
    auto current = DefaultShortcuts(), requested = current;
    requested[ShortcutIndex(Shortcut::Copy)] = {};
    int calls = 0;
    auto result = CommitSettings(registration, true, L"C:\\Picolet.exe", current, requested,
        [&](const ShortcutBindings&) noexcept { ++calls; return ShortcutResult{}; });
    Check(result.startup == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED) && calls == 0 &&
          ReadValue(registration) == original, "启动项写入被拒绝后仍提交快捷键或改变了原值");
    Check(denial.Restore() == S_OK, "无法恢复测试键权限");
    HRESULT denied = E_UNEXPECTED;
    result = CommitSettings(registration, true, L"C:\\Picolet.exe", current, requested,
        [&](const ShortcutBindings&) noexcept {
            denied = denial.Deny();
            return ShortcutResult{ShortcutError::Storage};
        });
    Check(denied == S_OK && result.rollback == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED) &&
          !result.succeeded() && ReadValue(registration).type == REG_SZ,
          "回滚被拒绝后没有交付错误或无法查询实际状态");
    Check(denial.Restore() == S_OK && registration.Restore(original) == S_OK, "无法清理权限测试");
}

// 只在重定向的当前用户下验证真实托盘子菜单的命令、复选状态和异常数据回退。
void TestGifPreference() {
    const auto initial = ReadGifOptions();
    Check(initial.cursor && !initial.preview && initial.countdown == 0 && initial.scale == 100,
          "首次录制改变了原有行为");
    Check(ApplyGifOption(GifThree) == S_OK && ApplyGifOption(GifMedium) == S_OK &&
          ApplyGifOption(GifCursor) == S_OK && ApplyGifOption(GifPreviewFirst) == S_OK &&
          ApplyGifOption(0) == E_INVALIDARG, "录制设置命令异常");
    const auto options = ReadGifOptions();
    Check(!options.cursor && options.preview && options.scale == 75 && options.countdown == 3,
          "不同录制参数相互覆盖");
    MenuHandle parent(CreatePopupMenu());
    Check(AppendGifOptions(parent.get(), options), "无法建立录制设置菜单");
    const auto child = GetSubMenu(parent.get(), 0);
    for (UINT id = GifNow; id <= GifPreviewFirst; ++id) {
        const auto state = GetMenuState(child, id, MF_BYCOMMAND);
        Check(state != UINT(-1) && bool(state & MF_CHECKED) == (id == GifThree || id == GifMedium || id == GifPreviewFirst),
              "录制菜单状态和实际设置不一致");
    }
    Check(ApplyGifOption(GifFive) == S_OK && ApplyGifOption(GifHalf) == S_OK &&
          ReadGifOptions().scale == 50 && ReadGifOptions().countdown == 5 &&
          WritePreference(L"GifOptions", 0xffffffff) == S_OK && ReadGifOptions().scale == 100 &&
          ReadGifOptions().cursor && !ReadPinRightClickClose(), "损坏配置回退或隔离异常");
}

// 原生菜单只在内存中构造，不显示托盘或实际贴图。四种状态都保留已有命令并直接追加可用项。
void TestPinTrayCommands() {
    for (const bool visible : {false, true}) {
        for (const bool restorable : {false, true}) {
            const MenuHandle tray(CreatePopupMenu());
            Check(tray && AppendMenuW(tray.get(), MF_STRING, 1, L"截图") &&
                  AppendPinCommands(tray.get(), visible, restorable), "创建贴图托盘命令失败");
            int position = 0;
            const auto verify = [&](UINT command, const wchar_t* name) {
                wchar_t text[64]{};
                Check(GetMenuItemID(tray.get(), position) == command &&
                      !(GetMenuState(tray.get(), position, MF_BYPOSITION) & (MF_DISABLED | MF_GRAYED | MF_POPUP)) &&
                      GetMenuStringW(tray.get(), position, text, 64, MF_BYPOSITION) > 0 &&
                      std::wstring_view(text) == name, "贴图托盘命令位置、可用性或名称错误");
                ++position;
            };
            verify(1, L"截图");
            if (visible) {
                verify(TrayExcludePins, L"截图时排除贴图");
                verify(TrayHidePins, L"隐藏所有贴图");
            }
            if (restorable) verify(TrayRestorePins, L"恢复贴图并取消穿透");
            Check(GetMenuItemCount(tray.get()) == position, "托盘存在多余的贴图命令或分隔线");
        }
    }
}

void TestCaptureModes() {
    for (const RECT last : {RECT{}, RECT{-80, -20, 300, 180}}) {
        const MenuHandle tray(CreatePopupMenu());
        Check(tray && AppendMenuW(tray.get(), MF_STRING, 1, L"截图") && AppendCaptureModes(tray.get(), last) &&
              GetMenuItemCount(tray.get()) == 2 && GetMenuItemID(tray.get(), 0) == 1, "截图方式没有追加到托盘菜单末尾");
        const auto modes = GetSubMenu(tray.get(), 1);
        Check(modes && GetMenuItemCount(modes) == 5 && GetMenuItemID(modes, 0) == TrayDelayThree &&
              GetMenuItemID(modes, 1) == TrayDelayFive && GetMenuItemID(modes, 2) == TrayRepeatArea &&
              (GetMenuState(modes, 3, MF_BYPOSITION) & MF_SEPARATOR) && GetMenuItemID(modes, 4) == TrayQuickOptions,
              "截图方式菜单的命令或顺序异常");
        const auto state = GetMenuState(modes, 2, MF_BYPOSITION);
        Check(state != UINT(-1) && bool(state & (MF_DISABLED | MF_GRAYED)) == bool(IsRectEmpty(&last)),
              "重复截图入口未按上次选区状态启用");
    }
}

void TestPinPreference(HKEY root) {
    constexpr wchar_t keyPath[] = L"Software\\Picolet\\Preferences\\v1";
    constexpr wchar_t name[] = L"PinRightClickClose";
    HKEY raw = nullptr;
    Check(!ReadPinRightClickClose() &&
          RegOpenKeyExW(root, keyPath, 0, KEY_QUERY_VALUE, &raw) == ERROR_FILE_NOT_FOUND,
          "默认右键应打开菜单，读取不应创建偏好设置");
    Check(WritePinRightClickClose(true) == S_OK && ReadPinRightClickClose(), "无法启用右键直接关闭");
    Check(RegOpenKeyExW(root, keyPath, 0, KEY_ALL_ACCESS, &raw) == ERROR_SUCCESS, "无法打开隔离贴图偏好");
    const UniqueHandle<HKEY, RegCloseKey> key(raw);
    constexpr DWORD invalid = 2;
    Check(RegSetValueExW(key.get(), name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&invalid), sizeof(invalid))
          == ERROR_SUCCESS && !ReadPinRightClickClose(), "损坏的贴图偏好导致右键直接关闭");
    Check(WritePinRightClickClose(false) == S_OK && !ReadPinRightClickClose(), "无法恢复贴图菜单");

    const StartupRegistration registration;
    const auto current = DefaultShortcuts();
    auto requested = current;
    requested[ShortcutIndex(Shortcut::Pin)] = {};
    int calls = 0;
    const auto fail = [&](const ShortcutBindings&) noexcept {
        ++calls;
        return ShortcutResult{ShortcutError::Storage};
    };
    const auto result = CommitSettings(registration, true, L"C:\\Picolet.exe", current, requested, fail, true);
    Check(!result.succeeded() && calls == 1 && SUCCEEDED(result.pinRollback) &&
          !ReadPinRightClickClose() && !ReadValue(registration).present, "快捷键失败后没有恢复贴图偏好和启动项");
    WriteDenial denial(key.get());
    Check(denial.Deny() == S_OK, "无法设置贴图偏好写入拒绝");
    const auto denied = CommitSettings(registration, true, L"C:\\Picolet.exe", current, requested, fail, true);
    Check(denied.pin == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED) && !denied.succeeded() && calls == 1 &&
          !ReadValue(registration).present, "贴图写入失败后仍保存快捷键或未恢复启动项");
    Check(denial.Restore() == S_OK, "无法恢复贴图偏好测试权限");
}

// 只向隔离的 v1 偏好写入开关。用合成成图验证像素所有权和淘汰顺序，不采集桌面。
void TestScreenshotHistory(HKEY root) {
    HKEY raw = nullptr;
    Check(RegOpenKeyExW(root, kUserPreferencePath, 0, KEY_ALL_ACCESS, &raw) == ERROR_SUCCESS,
          "无法读取隔离历史偏好");
    const UniqueHandle<HKEY, RegCloseKey> key(raw);
    const auto valueCount = [&] {
        DWORD count = 0;
        Check(RegQueryInfoKeyW(key.get(), nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &count,
                               nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS, "无法统计隔离偏好");
        return count;
    };
    const auto before = valueCount();
    ScreenshotHistory history;
    const RECT anchor{-360, -40, -358, -38};
    Image final;
    Check(final.Resize(2, 3) == S_OK, "无法创建历史成图");
    final.pixels()[0] = 0xff2468acu;
    final.pixels()[5] = 0xffff0022u;
    const auto* pixels = final.pixels().data();
    Image pending;
    Check(history.PreparePin(final, pending) == S_FALSE && pending.empty() && final.pixels().data() == pixels,
          "历史关闭时仍为贴图复制了像素");
    Check(!ReadHistoryEnabled() && !history.enabled() && history.Remember(std::move(final), anchor) == S_FALSE &&
          !final.empty() && !history.size() && !history.bytes() && !history.Get(0) && valueCount() == before,
          "历史默认开启、关闭时接管了图片或提前写入偏好");
    Check(WriteHistoryEnabled(true) == S_OK && ReadHistoryEnabled(), "无法显式开启历史");
    history.Enable(ReadHistoryEnabled());
    Check(history.Remember(Image{}, anchor) == E_INVALIDARG && history.Remember(std::move(final), anchor) == S_OK &&
          final.empty() && history.size() == 1 && history.bytes() == 24, "空图入列或成图未转移到历史");
    const auto* first = history.Get(0);
    Check(first && first->image && first->image->pixels().data() == pixels && first->image->height() == 3 &&
          first->image->pixels()[0] == 0xff2468acu && first->image->pixels()[5] == 0xffff0022u &&
          EqualRect(&first->anchor, &anchor) && first->time.wYear && first->time.wMonth && first->time.wDay,
          "最终像素被复制或更改，或丢失了负坐标锚点和时间");
    const std::weak_ptr<const Image> oldest = first->image;
    // 模拟贴图接管原图后的两种结果。失败时丢弃临时副本，成功时入列不得再次复制像素。
    const auto pin = [&](HRESULT output) {
        Image copy;
        const auto& source = *history.Get(0)->image;
        Check(history.PreparePin(source, copy) == S_OK && copy.pixels().data() != source.pixels().data() &&
              copy.byte_size() == source.byte_size() && !std::memcmp(copy.pixels().data(), source.pixels().data(),
                                                                   source.byte_size()), "贴图副本未保留最终像素");
        if (output != S_OK) return;
        const auto* transferred = copy.pixels().data();
        Check(history.Remember(std::move(copy), anchor) == S_OK && history.Get(0)->image->pixels().data() == transferred,
              "贴图成功后重复复制或未记录成图");
    };
    pin(E_FAIL);
    Check(history.size() == 1 && history.bytes() == 24 && history.Get(0)->image->pixels().data() == pixels,
          "贴图失败时临时副本进入了历史");
    pin(S_OK);
    Check(history.size() == 2 && history.bytes() == 48, "贴图成功后历史数量或字节数错误");
    const auto add = [&](int width, int height, std::uint32_t color) {
        Image image;
        Check(image.Resize(width, height) == S_OK, "无法分配历史测试图片");
        image.pixels()[0] = color;
        Check(history.Remember(std::move(image), anchor) == S_OK, "记录历史成图失败");
    };
    for (unsigned i = 1; i <= 10; ++i) add(1, 1, 0xff000000u + i);
    history.Enable(true);
    Check(oldest.expired() && history.size() == 10 && history.bytes() == 40 && !history.Get(10),
          "超过十张没有正确释放最早记录，或重复开启清空了历史");
    for (std::size_t i = 0; i < history.size(); ++i)
        Check(history.Get(i)->image->pixels()[0] == 0xff00000au - i, "历史未按最新优先排列");

    // 两张各 64 MiB。第二张入列必须一次释放全部小图，精确达到上限时仍保留第一张大图。
    constexpr std::size_t mib = 1024 * 1024;
    add(8192, 2048, 0xff000011u);
    add(8192, 2048, 0xff000022u);
    Check(history.size() == 2 && history.bytes() == 128 * mib && history.Get(1)->image->pixels()[0] == 0xff000011u,
          "按字节淘汰没有保留恰好达到上限的两张图");
    add(1, 1, 0xff000033u);
    Check(history.size() == 2 && history.bytes() == 64 * mib + 4 && history.Get(1)->image->pixels()[0] == 0xff000022u,
          "超过像素总量时淘汰顺序错误");
    const auto held = history.Get(0)->image;
    const std::weak_ptr<const Image> large = history.Get(1)->image;
    history.Clear();
    Check(history.enabled() && ReadHistoryEnabled() && !history.size() && !history.bytes() && !history.Get(0) &&
          large.expired() && held->pixels()[0] == 0xff000033u, "清空历史改变了开关、残留引用或中断已借出的图像");
    add(1, 1, 0xff000044u);
    Image oversized;
    Check(oversized.Resize(8192, 4097) == S_OK &&
          history.PreparePin(oversized, pending) == HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE) && pending.empty() &&
          history.Remember(std::move(oversized), anchor) == HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE) &&
          !oversized.empty() && history.size() == 1 && history.bytes() == 4 &&
          history.Get(0)->image->pixels()[0] == 0xff000044u, "单图超限时错误接管图像或挤掉既有记录");
    const std::weak_ptr<const Image> last = history.Get(0)->image;
    history.Enable(false);
    Check(!history.enabled() && !history.bytes() && !history.size() && last.expired() &&
          valueCount() == before + 1 && ReadHistoryEnabled(), "关闭未释放历史或记录图片时改写了偏好");
    Check(WriteHistoryEnabled(false) == S_OK && !ReadHistoryEnabled() &&
          WritePreference(L"HistoryEnabled", 2) == S_OK && !ReadHistoryEnabled(), "关闭或损坏的偏好意外启用历史");
    WriteDenial denial(key.get());
    Check(denial.Deny() == S_OK && WriteHistoryEnabled(true) == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED) &&
          !ReadHistoryEnabled() && denial.Restore() == S_OK && WriteHistoryEnabled(false) == S_OK,
          "写入受限时历史开关误报成功或无法恢复");
}

void TestQuickSave(HKEY root) {
    Check(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "无法初始化快速保存测试环境");
    struct Apartment { ~Apartment() { CoUninitialize(); } } apartment;
    QuickSaveOptions options;
    Check(ReadQuickSave(options) == S_FALSE && !options.directory.empty() &&
          options.pattern == QuickSaveOptions{}.pattern, "首次使用没有填入图片目录和默认模板");
    constexpr SYSTEMTIME time{2026, 4, 0, 3, 9, 5, 7, 0};
    constexpr SIZE size{1280, 720};
    std::wstring name;
    Check(QuickSaveName(options, size, time, 1, name) == S_OK && name == L"Picolet_20260403_090507.png" &&
          QuickSaveName(options, size, time, 2, name) == S_OK && name == L"Picolet_20260403_090507_002.png",
          "年月日和时分秒顺序、补零或默认重名后缀错误");
    options.pattern = L"图 {w}×{h}_{n}.PNG";
    Check(QuickSaveName(options, size, time, 1, name) == S_OK && name == L"图 1280×720_001.png" &&
          QuickSaveName(options, size, time, 1234, name) == S_OK && name == L"图 1280×720_1234.png",
          "尺寸、序号或自带扩展名的模板生成错误");
    const auto previous = name;
    Check(QuickSaveName(options, size, time, 0, name) == E_INVALIDARG &&
          QuickSaveName(options, {0, 720}, time, 1, name) == E_INVALIDARG &&
          QuickSaveName(options, size, {}, 1, name) == E_INVALIDARG, "无效编号、尺寸或时间未拒绝");
    for (const auto* invalid : {L"", L" ", L"..", L"..\\越界", L"../越界", L"C:越界", L"数据:流", L"图*",
                                L"图?", L"图.", L"图 .png", L"NUL", L"CoN .txt", L"nul.png", L"PRN",
                                L"aux.TXT", L"COM1", L"LPT²", L"CONOUT$", L"{未知}", L"未闭合{", L"多余}"}) {
        options.pattern = invalid;
        Check(QuickSaveName(options, size, time, 1, name) == E_INVALIDARG && name == previous,
              "非法文件名或设备名未被拒绝，或失败改写了结果");
    }
    options.pattern = std::wstring(L"图\0片", 3);
    Check(QuickSaveName(options, size, time, 1, name) == E_INVALIDARG, "未拒绝内嵌零的文件名");
    options.pattern.assign(252, L'图');
    Check(QuickSaveName(options, size, time, 1, name) == HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE) &&
          name == previous, "过长文件名被截断");

    // 只使用本次独占创建的临时目录。用 Win32 句柄读写哨兵，避免文件流改写中文路径。
    wchar_t temp[MAX_PATH + 1]{};
    const auto length = GetTempPathW(MAX_PATH + 1, temp);
    Check(length && length <= MAX_PATH, "无法获取快速保存测试目录");
    const auto directory = std::wstring(temp) + L"Picolet_快速保存_" + std::to_wstring(GetCurrentProcessId()) +
                           L"_" + std::to_wstring(GetTickCount64());
    const auto first = directory + L"\\样例_001.png", second = directory + L"\\样例_002.png";
    const auto third = directory + L"\\样例_003.png";
    Check(CreateDirectoryW(directory.c_str(), nullptr), "无法创建快速保存临时目录");
    struct Cleanup {
        const std::wstring &directory, &first, &second, &third;
        ~Cleanup() {
            DeleteFileW(first.c_str()); DeleteFileW(second.c_str()); DeleteFileW(third.c_str());
            RemoveDirectoryW(directory.c_str());
        }
    } cleanup{directory, first, second, third};
    options = {directory, L"样例_{n}"};
    QuickSaveOptions restored;
    Check(WriteQuickSave(options) == S_OK && ReadQuickSave(restored) == S_OK &&
          restored.pattern == options.pattern && restored.directory == directory, "快速保存偏好未能完整往返");
    Check(FAILED(WriteQuickSave({directory + L"\\不存在", L"图"})) &&
          FAILED(WriteQuickSave({directory + L"\\..", L"图"})) &&
          FAILED(WriteQuickSave({directory, L"../越界"})) && ReadQuickSave(restored) == S_OK &&
          restored.directory == directory && restored.pattern == options.pattern,
          "非法目录或文件名覆盖了有效配置");

    // 在真实 WIC 编码提交前抢先创建目标文件，验证最终移动拒绝覆盖并改用下一编号。
    // 只替换进度窗外壳，不打开系统窗口、剪贴板或用户图片目录。
    struct Trace {
        const wchar_t* path = nullptr;
        int calls = 0;
        bool cancel = false;
    } trace;
    const PngProgress observer{&trace, [](void* context, UINT rows, bool committing) noexcept {
        auto& state = *static_cast<Trace*>(context);
        if (state.cancel) return !rows;
        if (!committing || state.calls != 1) return true;
        const auto file = CreateFileW(state.path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        DWORD count = 0;
        const bool done = WriteFile(file, "KEEP", 4, &count, nullptr) && count == 4;
        CloseHandle(file);
        return done;
    }};
    const auto writer = [](HWND, const wchar_t* path, const Image& image, bool replace, PngProgress progress) noexcept {
        auto& state = *static_cast<Trace*>(progress.context);
        ++state.calls;
        state.path = path;
        const auto result = replace ? E_UNEXPECTED : SavePngFile(path, image, false, progress);
        state.path = nullptr;
        return result;
    };
    Image image;
    std::wstring saved;
    Check(image.Resize(8, 300) == S_OK &&
          detail::RunQuickSave(nullptr, image, options, saved, writer, observer) == S_OK &&
          trace.calls == 2 && saved == second, "并发创建同名文件时快速保存没有换号");
    const auto prefix = [](const std::wstring& path, const char* expected, DWORD signatureLength) {
        const auto file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        char buffer[8]{};
        DWORD count = 0;
        const bool matches = ReadFile(file, buffer, sizeof(buffer), &count, nullptr) && count == signatureLength &&
                             !std::memcmp(buffer, expected, signatureLength);
        CloseHandle(file);
        return matches;
    };
    Check(prefix(first, "KEEP", 4) && prefix(second, "\x89PNG\r\n\x1a\n", 8), "同名原文件被改写或新文件并非 PNG");
    trace.cancel = true;
    Check(detail::RunQuickSave(nullptr, image, options, saved, writer, observer) == S_FALSE &&
          trace.calls == 3 && saved == second && GetFileAttributesW(third.c_str()) == INVALID_FILE_ATTRIBUTES &&
          prefix(first, "KEEP", 4), "未跳过已有文件、取消后写入目标或破坏上次输出");
    WIN32_FIND_DATAW found{};
    const auto temporary = FindFirstFileW((directory + L"\\.picolet-*.tmp").c_str(), &found);
    if (temporary != INVALID_HANDLE_VALUE) FindClose(temporary);
    Check(temporary == INVALID_HANDLE_VALUE, "取消快速保存后仍留下临时文件");

    HKEY raw = nullptr;
    Check(RegOpenKeyExW(root, kUserPreferencePath, 0, KEY_ALL_ACCESS, &raw) == ERROR_SUCCESS, "无法打开快速保存偏好");
    const UniqueHandle<HKEY, RegCloseKey> key(raw);
    WriteDenial denial(raw);
    Check(denial.Deny() == S_OK && WriteQuickSave({directory, L"其他"}) == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED) &&
          denial.Restore() == S_OK && ReadQuickSave(restored) == S_OK && restored.pattern == options.pattern,
          "写入失败破坏了原快速保存配置");
    const BYTE malformed[]{0, 0, 0, 0, 1};
    Check(RegSetValueExW(raw, L"QuickSave", 0, REG_MULTI_SZ, malformed, sizeof(malformed)) == ERROR_SUCCESS &&
          ReadQuickSave(restored) == HRESULT_FROM_WIN32(ERROR_INVALID_DATA) && restored.directory == directory &&
          RegDeleteValueW(raw, L"QuickSave") == ERROR_SUCCESS && ReadQuickSave(restored) == S_FALSE,
          "损坏的快速保存配置未拒绝，或重置后未返回默认值");
}

HWND TestWindow() {
    return CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"Picolet 设置测试",
                           WS_POPUP, -20000, -20000, 40, 40, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
}

void TestTrayRetry() {
    const HWND window = TestWindow();
    Check(window != nullptr, "无法创建计时器测试窗口");
    {
        TrayStartupRetry retry;
        Check(retry.Begin(nullptr, 0) == E_INVALIDARG && !retry.waiting(), "无效窗口启动了重试");
        Check(retry.Begin(window, 100) == S_OK && retry.waiting(), "无法启动托盘重试");
        Check(!retry.Expired(30099) && retry.Expired(30100), "托盘重试超时边界错误");
        retry.Stop();
        Check(!retry.waiting() && !retry.Expired(100000), "停止后仍处理迟到重试");
        Check(!KillTimer(window, TrayStartupRetry::kTimer), "停止后仍遗留窗口计时器");
        Check(retry.Begin(window, 200) == S_OK, "无法反复启动托盘重试");
        Check(retry.Begin(window, 300) == S_OK && !retry.Expired(30299), "重新启动未重置等待期限");
        int attempts = 0;
        const auto delayedTray = [&]() noexcept { return ++attempts == 3; };
        Check(retry.Attempt(1300, delayedTray) == TrayStartupRetry::Result::Waiting &&
              retry.Attempt(2300, delayedTray) == TrayStartupRetry::Result::Waiting &&
              retry.Attempt(3300, delayedTray) == TrayStartupRetry::Result::Ready && !retry.waiting(),
              "托盘延迟就绪后未停止重试");
        Check(!KillTimer(window, TrayStartupRetry::kTimer), "托盘成功注册后仍遗留计时器");
        Check(retry.Attempt(4300, delayedTray) == TrayStartupRetry::Result::Inactive && attempts == 3,
              "迟到消息重复注册托盘");
        Check(retry.Begin(window, 5000) == S_OK &&
              retry.Attempt(35000, delayedTray) == TrayStartupRetry::Result::TimedOut && attempts == 3 && !retry.waiting(),
              "超时后仍尝试注册托盘");
        Check(!KillTimer(window, TrayStartupRetry::kTimer), "托盘超时后仍遗留计时器");
        Check(retry.Begin(window, 40000) == S_OK, "无法启动析构清理测试");
    }
    Check(!KillTimer(window, TrayStartupRetry::kTimer), "析构没有释放托盘重试计时器");
    DestroyWindow(window);
}

std::function<void(HWND)> dialogAction;
std::exception_ptr dialogFailure;
bool dialogVisited = false;
bool declinedCaptureKey = false;

void CALLBACK DialogTimer(HWND dialog, UINT, UINT_PTR id, DWORD) {
    KillTimer(dialog, id);
    try {
        dialogVisited = true;
        dialogAction(dialog);
    } catch (...) {
        dialogFailure = std::current_exception();
        EndDialog(dialog, IDCANCEL);
    }
}

LRESULT CALLBACK DialogHook(int code, WPARAM wp, LPARAM lp) {
    if (code == HCBT_ACTIVATE) {
        const HWND dialog = reinterpret_cast<HWND>(wp);
        if (GetDlgItem(dialog, IDNO)) {
            wchar_t title[64]{};
            GetWindowTextW(dialog, title, static_cast<int>(std::size(title)));
            if (std::wstring_view(title) == L"确认全局截图单键") {
                // 只拒绝本线程创建的确认框，测试过程中绝不实际注册普通字母为全局键。
                SetWindowPos(dialog, nullptr, -20000, -20000, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                declinedCaptureKey = PostMessageW(dialog, WM_COMMAND, IDNO, 0) != FALSE;
                return 1;
            }
        }
        if (!dialogVisited && GetDlgItem(dialog, IDC_STARTUP_ENABLE)) {
            // 测试通过控件消息验证真实模态对话框；显示前移出桌面，不占用用户鼠标或键盘。
            SetWindowPos(dialog, nullptr, -20000, -20000, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            SetTimer(dialog, 7, 1, DialogTimer);
            return 1;  // 拒绝测试窗口激活，模态消息循环仍通过自己的计时器执行验证。
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

INT_PTR RunDialog(HWND owner, Hotkeys& hotkeys, std::function<void(HWND)> action,
                  const StartupRegistration& registration = StartupRegistration{}) {
    dialogAction = std::move(action);
    dialogFailure = nullptr;
    dialogVisited = false;
    declinedCaptureKey = false;
    const HHOOK hook = SetWindowsHookExW(WH_CBT, DialogHook, nullptr, GetCurrentThreadId());
    Check(hook != nullptr, "无法安装测试线程的对话框观察器");
    const INT_PTR result = ShowSettingsDialog(GetModuleHandleW(nullptr), owner, hotkeys, registration);
    UnhookWindowsHookEx(hook);
    dialogAction = {};
    if (dialogFailure) std::rethrow_exception(dialogFailure);
    Check(dialogVisited, "模态对话框未执行验证");
    return result;
}

void Click(HWND dialog, int control) { SendDlgItemMessageW(dialog, control, BM_CLICK, 0, 0); }

void SeedBindings(const ShortcutBindings& bindings) {
    HKEY raw = nullptr;
    Check(RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Picolet\\Screenshot", 0, nullptr, 0, KEY_SET_VALUE,
                          nullptr, &raw, nullptr) == ERROR_SUCCESS, "无法准备隔离快捷键");
    const UniqueHandle<HKEY, RegCloseKey> key(raw);
    const auto words = EncodeBindings(bindings);
    Check(RegSetValueExW(key.get(), L"Shortcuts", 0, REG_BINARY, reinterpret_cast<const BYTE*>(words.data()),
                        static_cast<DWORD>(sizeof(words))) == ERROR_SUCCESS, "无法写入隔离快捷键");
}

void TestHotkeyRegistration() {
    for (const UINT key : std::array<UINT, 8>{'A', '5', VK_SPACE, VK_RETURN, VK_BACK, VK_TAB, VK_NUMPAD1, VK_OEM_COMMA})
        Check(IsRiskyCaptureKey({0, key}), "未提醒容易打断输入的全局单键");
    for (const Hotkey binding : {Hotkey{}, Hotkey{0, VK_F1}, Hotkey{0, VK_F24}, Hotkey{0, VK_SNAPSHOT},
                                 Hotkey{MOD_CONTROL, 'A'}, Hotkey{MOD_SHIFT, VK_SPACE}, Hotkey{0, VK_SHIFT}})
        Check(!IsRiskyCaptureKey(binding), "对清空项、功能键或组合键发出误报");

    const HWND owner = TestWindow();
    Check(owner != nullptr, "无法创建全局键注册测试窗口");
    auto bindings = DefaultShortcuts();
    bindings[0] = {};
    SeedBindings(bindings);
    Hotkeys hotkeys;
    Check(hotkeys.Start(owner).error == ShortcutError::None && !hotkeys.enabled() && hotkeys.bindings() == bindings,
          "主动清空截图键被误报为注册失败");
    // 旧版允许全局单键，读取时应保留原值；传空窗口以触发注册错误，避免真正在桌面抢占字母。
    bindings[0] = {0, 'A'};
    SeedBindings(bindings);
    Check(hotkeys.Start(nullptr).error == ShortcutError::Registration && !hotkeys.enabled() &&
          hotkeys.bindings() == bindings, "启动时未返回注册错误，或错误重置了原单键配置");

    // 仅在测试窗口间使用罕见组合键，模拟另一个程序先占用以及暂停期间被抢占的两种情况。
    const HWND other = TestWindow();
    Check(other != nullptr, "无法创建快捷键占用窗口");
    constexpr UINT mods = MOD_CONTROL | MOD_ALT | MOD_SHIFT;
    UINT key = VK_F24;
    while (key > VK_F12 && !RegisterHotKey(other, 37, mods | MOD_NOREPEAT, key)) --key;
    Check(key > VK_F12, "无法预留隔离测试组合键");
    bindings[0] = {mods, key};
    SeedBindings(bindings);
    Check(hotkeys.Start(owner).error == ShortcutError::Occupied && !hotkeys.enabled() &&
          hotkeys.bindings() == bindings, "启动时没有报告全局键被占用");
    Check(UnregisterHotKey(other, 37) && hotkeys.Start(owner).error == ShortcutError::None && hotkeys.enabled(),
          "释放冲突后无法重新注册全局键");
    hotkeys.Pause();
    Check(RegisterHotKey(other, 37, mods | MOD_NOREPEAT, key) &&
          hotkeys.Resume().error == ShortcutError::Occupied && !hotkeys.enabled(),
          "暂停期间全局键被占用，恢复时未报告冲突");
    Check(UnregisterHotKey(other, 37) && hotkeys.Resume().error == ShortcutError::None && hotkeys.enabled(),
          "冲突解除后无法恢复全局键");
    hotkeys.Stop();
    DestroyWindow(other);
    DestroyWindow(owner);
}

void TestDialogs(HKEY root) {
    auto initial = DefaultShortcuts();
    initial[0] = {};  // 不注册或暂停用户系统里的任何全局按键。
    SeedBindings(initial);
    const HWND owner = TestWindow();
    Check(owner != nullptr, "无法创建设置窗口所有者");
    Hotkeys hotkeys;
    hotkeys.Start(owner);
    const StartupRegistration registration;
    auto result = RunDialog(owner, hotkeys, [&](HWND dialog) {
        Click(dialog, IDC_SHORTCUT_FIRST);
        const HWND button = GetDlgItem(dialog, IDC_SHORTCUT_FIRST);
        // 显式释放测试录制器缓存的修饰键状态，不向系统和其他程序发送按键。
        for (const WPARAM key : {VK_LSHIFT, VK_RSHIFT, VK_LCONTROL, VK_RCONTROL, VK_LMENU, VK_RMENU, VK_LWIN, VK_RWIN})
            SendMessageW(button, WM_KEYUP, key, 0);
        SendMessageW(button, WM_KEYDOWN, 'A', 0);
        SendMessageW(button, WM_KEYUP, 'A', 0);
        wchar_t status[128]{};
        GetDlgItemTextW(dialog, IDC_SHORTCUT_STATUS, status, static_cast<int>(std::size(status)));
        Check(std::wstring_view(status).find(L"其他程序") != std::wstring_view::npos, "录制全局字母后没有即时提醒");
        Click(dialog, IDC_STARTUP_ENABLE);
        Click(dialog, IDOK);
        Check(declinedCaptureKey && IsWindow(dialog) && !ReadValue(registration).present &&
              hotkeys.bindings() == initial && !hotkeys.enabled(), "拒绝高风险全局键时保存了设置或关闭了对话框");
        Click(dialog, IDCANCEL);
    });
    Check(result == IDCANCEL && !ReadValue(registration).present, "拒绝全局单键后未正常取消");
    result = RunDialog(owner, hotkeys, [&](HWND dialog) {
        Check(IsDlgButtonChecked(dialog, IDC_STARTUP_ENABLE) == BST_UNCHECKED, "首次打开没有默认关闭");
        Check(IsDlgButtonChecked(dialog, IDC_PIN_RIGHT_CLOSE) == BST_UNCHECKED, "贴图右键默认没有显示菜单");
        Click(dialog, IDC_PIN_RIGHT_CLOSE);
        Click(dialog, IDC_STARTUP_ENABLE);
        Click(dialog, IDC_CLEAR_FIRST + static_cast<int>(ShortcutIndex(Shortcut::Copy)));
        Click(dialog, IDC_SHORTCUT_RESTORE);
        Check(IsDlgButtonChecked(dialog, IDC_STARTUP_ENABLE) == BST_CHECKED, "恢复快捷键默认影响了自启动草稿");
        Check(IsDlgButtonChecked(dialog, IDC_PIN_RIGHT_CLOSE) == BST_CHECKED && !ReadPinRightClickClose(),
              "修改贴图草稿提前写入注册表，或恢复快捷键默认改变了贴图草稿");
        Check(!ReadValue(registration).present, "点击复选框立即写入了启动项");
        Click(dialog, IDCANCEL);
    });
    Check(result == IDCANCEL && hotkeys.bindings() == initial && !ReadValue(registration).present &&
          !ReadPinRightClickClose(), "取消未丢弃全部草稿");
    result = RunDialog(owner, hotkeys, [&](HWND dialog) {
        Click(dialog, IDC_STARTUP_ENABLE);
        SendMessageW(dialog, WM_CLOSE, 0, 0);
    });
    Check(result == IDCANCEL && !ReadValue(registration).present, "关闭窗口保存了自启动草稿");
    result = RunDialog(owner, hotkeys, [&](HWND dialog) {
        Click(dialog, IDC_STARTUP_ENABLE);
        Click(dialog, IDC_PIN_RIGHT_CLOSE);
        Click(dialog, IDC_CLEAR_FIRST + static_cast<int>(ShortcutIndex(Shortcut::Copy)));
        Click(dialog, IDOK);
    });
    Check(result == IDOK && ReadValue(registration).present && !hotkeys.bindings()[ShortcutIndex(Shortcut::Copy)].key &&
          ReadPinRightClickClose(), "设置窗口未一起保存启动项、快捷键和贴图偏好");
    auto saved = hotkeys.bindings();
    Hotkeys reloaded;
    reloaded.Start(owner);
    Check(reloaded.bindings() == saved, "快捷键提交只更新内存，没有保存到隔离注册表");
    reloaded.Stop();
    const auto checkHint = [](HWND dialog, const wchar_t* hint) {
        wchar_t status[240]{};
        GetDlgItemTextW(dialog, IDC_STARTUP_STATUS, status, static_cast<int>(std::size(status)));
        const HWND paths = GetDlgItem(dialog, IDC_STARTUP_PATHS);
        Check(paths && bool(GetWindowLongPtrW(paths, GWL_STYLE) & WS_VISIBLE) == (hint != nullptr) &&
              (!hint || (std::wcsstr(status, hint) && std::wcsstr(status, L"保存"))),
              "自启动提示或查看路径入口与注册状态不符");
    };
    const StartupValue malformed{true, REG_BINARY, {0x31, 0x00, 0x72}};
    Check(registration.Restore(malformed) == S_OK, "无法准备异常启动项");
    result = RunDialog(owner, hotkeys, [&](HWND dialog) {
        checkHint(dialog, L"异常");
        Click(dialog, IDCANCEL);
    });
    Check(result == IDCANCEL && ReadValue(registration) == malformed, "取消设置改写了异常登记");
    Check(registration.SetEnabled(true, L"\\\\picolet.invalid\\共享\\旧位置\\Picolet.exe") == S_OK,
          "无法准备网络路径登记");
    const auto remote = ReadValue(registration);
    result = RunDialog(owner, hotkeys, [&](HWND dialog) {
        checkHint(dialog, L"变化");
        Click(dialog, IDCANCEL);
    });
    Check(result == IDCANCEL && ReadValue(registration) == remote, "取消设置改写了旧路径");
    Check(registration.SetEnabled(true, MissingProgram()) == S_OK, "无法准备程序移动测试");
    const auto previous = ReadValue(registration);
    result = RunDialog(owner, hotkeys, [&](HWND dialog) {
        checkHint(dialog, L"失效");
        Click(dialog, IDC_STARTUP_ENABLE);
        Click(dialog, IDCANCEL);
    });
    Check(result == IDCANCEL && ReadValue(registration) == previous, "取消勾选后退出设置删除了原登记");
    result = RunDialog(owner, hotkeys, [&](HWND dialog) {
        checkHint(dialog, L"失效");
        Check(IsDlgButtonChecked(dialog, IDC_STARTUP_ENABLE) == BST_CHECKED, "移动前的登记未显示勾选");
        Check(IsDlgButtonChecked(dialog, IDC_PIN_RIGHT_CLOSE) == BST_CHECKED, "贴图右键行为没有从注册表恢复");
        Click(dialog, IDC_PIN_RIGHT_CLOSE);
        Click(dialog, IDOK);
    });
    Check(result == IDOK && !ReadPinRightClickClose() && hotkeys.bindings() == saved, "恢复右键菜单影响了快捷键");
    std::wstring expected;
    Check(CurrentExecutablePath(expected) == S_OK, "无法取得移动后测试路径");
    std::wstring expectedCommand;
    Check(BuildStartupCommand(expected, expectedCommand) == S_OK && Command(ReadValue(registration)) == expectedCommand,
          "保持勾选保存没有更新已移动的程序路径");
    result = RunDialog(owner, hotkeys, [&](HWND dialog) {
        Check(IsDlgButtonChecked(dialog, IDC_STARTUP_ENABLE) == BST_CHECKED, "重开没有读取实际启动项");
        checkHint(dialog, nullptr);
        Click(dialog, IDOK);
    });
    Check(result == IDOK && hotkeys.bindings() == saved, "无变化的设置保存失败");
    result = RunDialog(owner, hotkeys, [&](HWND dialog) {
        Click(dialog, IDC_STARTUP_ENABLE);
        Click(dialog, IDOK);
    });
    Check(result == IDOK && !ReadValue(registration).present, "设置窗口没有关闭自启动");
    result = RunDialog(owner, hotkeys, [&](HWND dialog) {
        Check(!IsWindowEnabled(GetDlgItem(dialog, IDC_STARTUP_ENABLE)), "读取失败后自启动开关仍可用");
        Click(dialog, IDC_CLEAR_FIRST + static_cast<int>(ShortcutIndex(Shortcut::Save)));
        Click(dialog, IDOK);
    }, StartupRegistration(nullptr, L"Run"));
    Check(result == IDOK && !hotkeys.bindings()[ShortcutIndex(Shortcut::Save)].key, "读取失败阻碍了快捷键保存");
    HKEY unchangedRaw = nullptr;
    Check(RegCreateKeyExW(root, L"未改动启动项", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &unchangedRaw, nullptr)
          == ERROR_SUCCESS, "无法准备跳过未改动启动项测试");
    UniqueHandle<HKEY, RegCloseKey> unchangedRoot(unchangedRaw);
    const StartupRegistration unchanged(unchangedRoot.get(), L"Run");
    result = RunDialog(owner, hotkeys, [&](HWND dialog) {
        unchangedRoot.reset();
        Click(dialog, IDC_CLEAR_FIRST + static_cast<int>(ShortcutIndex(Shortcut::Pin)));
        Click(dialog, IDOK);
    }, unchanged);
    Check(result == IDOK && !hotkeys.bindings()[ShortcutIndex(Shortcut::Pin)].key,
          "没有改动的启动项仍被访问并阻碍快捷键保存");
    saved = hotkeys.bindings();
    HKEY raw = nullptr;
    Check(RegCreateKeyExW(root, L"对话框写入失败", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &raw, nullptr)
          == ERROR_SUCCESS, "无法准备对话框失败测试");
    UniqueHandle<HKEY, RegCloseKey> transient(raw);
    const StartupRegistration broken(transient.get(), L"Run");
    result = RunDialog(owner, hotkeys, [&](HWND dialog) {
        Click(dialog, IDC_STARTUP_ENABLE);
        Click(dialog, IDC_CLEAR_FIRST + static_cast<int>(ShortcutIndex(Shortcut::Undo)));
        transient.reset();
        Click(dialog, IDOK);
        Check(IsWindow(dialog) && IsDlgButtonChecked(dialog, IDC_STARTUP_ENABLE) == BST_CHECKED &&
              hotkeys.bindings() == saved, "保存失败关闭了设置窗口或丢弃了草稿");
        wchar_t status[240]{};
        GetDlgItemTextW(dialog, IDC_STARTUP_STATUS, status, static_cast<int>(std::size(status)));
        Check(std::wstring_view(status).find(L"0x") != std::wstring_view::npos, "保存失败没有显示系统错误");
        Click(dialog, IDCANCEL);
    }, broken);
    Check(result == IDCANCEL && hotkeys.bindings() == saved, "失败后取消改变了快捷键");
    hotkeys.Stop();
    DestroyWindow(owner);
}

void TestInstanceHandoff() {
    // 使用独立名称验证交接。旧实例释放前，新进程只能等待，普通启动仍立即报告重复。
    const std::wstring name = L"Local\\Picolet.Test.Handoff." + std::to_wstring(GetCurrentProcessId());
    KernelHandle previous, next;
    Check(AcquireInstanceLock(name.c_str(), false, previous) == S_OK && previous, "无法取得初始实例句柄");
    Check(AcquireInstanceLock(name.c_str(), false, next) == S_FALSE && !next, "普通启动未拒绝重复实例");

    const KernelHandle started(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    const KernelHandle finished(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    Check(started && finished, "无法创建交接测试事件");
    HRESULT result = E_PENDING;
    std::jthread replacement([&] {
        SetEvent(started.get());
        result = AcquireInstanceLock(name.c_str(), true, next);
        SetEvent(finished.get());
    });
    const auto began = WaitForSingleObject(started.get(), 2000);
    const auto beforeExit = WaitForSingleObject(finished.get(), 100);
    previous.reset();
    const auto afterExit = WaitForSingleObject(finished.get(), 3000);
    replacement.join();
    Check(began == WAIT_OBJECT_0 && beforeExit == WAIT_TIMEOUT, "接手进程未等待旧实例退出");
    Check(afterExit == WAIT_OBJECT_0 && result == S_OK && next, "旧实例退出后未取得实例句柄");
    Check(AcquireInstanceLock(name.c_str(), false, previous) == S_FALSE && !previous, "接手后允许启动第二个实例");
}

void TestDuplicateProcess(const wchar_t* executable) {
    // 即使用户未运行 Picolet，也用现有实例互斥体模拟已运行状态；子进程应在创建任何界面前退出。
    const KernelHandle instance(CreateMutexW(nullptr, FALSE, L"Local\\Picolet.Screenshot.Instance"));
    Check(instance.get() != nullptr, "无法创建重复启动测试互斥体");
    std::wstring command = L"\"" + std::wstring(executable) + L"\" --autostart";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    Check(CreateProcessW(executable, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process),
          "无法创建重复自启动验证进程");
    const KernelHandle child(process.hProcess), thread(process.hThread);
    const DWORD waited = WaitForSingleObject(child.get(), 5000);
    if (waited != WAIT_OBJECT_0) {
        TerminateProcess(child.get(), 1); // 只终止由本测试创建、尚未通过单实例检查的子进程。
        WaitForSingleObject(child.get(), 5000);
        throw std::runtime_error("重复自启动没有静默退出");
    }
    DWORD code = 1;
    Check(GetExitCodeProcess(child.get(), &code) && code == 0, "重复自启动返回失败");
}

}  // namespace

int RunStartupVerification(int argc, wchar_t** argv) {
    const INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES};
    if (!InitCommonControlsEx(&controls)) return 1;
    try {
        RegistrySandbox sandbox;
        auto bindings = DefaultShortcuts();
        bindings[0] = {};
        if (argc == 2 && std::wstring_view(argv[1]) == L"--interactive") {
            SeedBindings(bindings);
            Hotkeys hotkeys;
            const HWND owner = TestWindow();
            hotkeys.Start(owner);
            ShowSettingsDialog(GetModuleHandleW(nullptr), nullptr, hotkeys);
            hotkeys.Stop();
            DestroyWindow(owner);
        } else {
            TestCommand();
            TestStartupLocation();
            TestRegistration(sandbox.root());
            TestCommit(sandbox.root());
            TestPermissionFailures(sandbox.root());
            TestPinPreference(sandbox.root());
            TestPinTrayCommands();
            TestCaptureModes();
            TestGifPreference();
            TestScreenshotHistory(sandbox.root());
            TestQuickSave(sandbox.root());
            TestTrayRetry();
            TestHotkeyRegistration();
            TestDialogs(sandbox.root());
            TestInstanceHandoff();
            if (argc == 2) TestDuplicateProcess(argv[1]);
        }
        sandbox.CheckRealUnchanged();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}

#ifdef PICOLET_SETTINGS_FIXTURE
// 独立手工夹具复用相同的 HKCU 隔离，允许交互保存而不改变真实启动项或用户快捷键。
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    wchar_t program[] = L"picolet_settings_fixture.exe";
    wchar_t option[] = L"--interactive";
    wchar_t* arguments[]{program, option};
    return RunStartupVerification(2, arguments);
}
#else
int wmain(int argc, wchar_t** argv) { return RunStartupVerification(argc, argv); }
#endif
