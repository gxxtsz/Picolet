#include <picolet/desktop/shortcut_dialog.h>

#include <picolet/resources/resources.h>
#include <picolet/desktop/settings.h>
#include <picolet/resources/picolet_version.h>

#include <commctrl.h>
#include "settings_layout.h"

#include <cstring>
#include <cwchar>

namespace picolet {
namespace {

constexpr wchar_t kPreferencesKey[] = L"Software\\Picolet\\Preferences\\v1";
constexpr wchar_t kPinCloseValue[] = L"PinRightClickClose";

constexpr wchar_t kHint[] = L"点击按键开始录制。清除后该操作仍可用鼠标执行。";
constexpr wchar_t kStartupHint[] = L"登录当前用户后驻留托盘。若 Windows 已禁用此项，需在“启动应用”中重新启用。";
constexpr UINT kModifierKeys[]{VK_LCONTROL, VK_RCONTROL, VK_LMENU, VK_RMENU,
                              VK_LSHIFT, VK_RSHIFT, VK_LWIN, VK_RWIN};

class SettingsDialog {
public:
    SettingsDialog(Hotkeys& hotkeys, const StartupRegistration& registration) noexcept
        : hotkeys_(hotkeys), registration_(registration), draft_(hotkeys.bindings()) {}

    static INT_PTR CALLBACK Proc(HWND dialog, UINT msg, WPARAM wparam, LPARAM lparam) noexcept {
        if (msg == WM_INITDIALOG) {
            auto* self = reinterpret_cast<SettingsDialog*>(lparam);
            SetWindowLongPtrW(dialog, DWLP_USER, reinterpret_cast<LONG_PTR>(self));
            self->dialog_ = dialog;
            // 版本是构建时确定的只读信息，不进入设置草稿或注册表，也不参与 Tab 焦点切换。
            SetDlgItemTextW(dialog, IDC_APP_VERSION, L"Picolet 版本：" PICOLET_VERSION_WTEXT);
            for (std::size_t i = 0; i < kShortcutCount; ++i) {
                if (!SetWindowSubclass(GetDlgItem(dialog, IDC_SHORTCUT_FIRST + static_cast<int>(i)),
                                       RecordButton, 1, reinterpret_cast<DWORD_PTR>(self))) {
                    EndDialog(dialog, -1);
                    return TRUE;
                }
            }
            self->Refresh();
            self->LoadStartup();
            self->LoadPinPreference();
            // 由模板重新计算布局。旧系统若不提供此接口，仍通过 WM_DPICHANGED 手动适配。
            if (const auto procedure = GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetDialogDpiChangeBehavior")) {
                using DisableAutomaticLayout = BOOL (WINAPI*)(HWND, DWORD, DWORD);
                DisableAutomaticLayout disable{};
                static_assert(sizeof(disable) == sizeof(procedure));
                std::memcpy(&disable, &procedure, sizeof(disable));
                constexpr DWORD disableAll = 1;
                disable(dialog, disableAll, disableAll);
            }
            if (!self->layout_.Initialize(dialog, self->WorkArea())) {
                EndDialog(dialog, -1);
                return TRUE;
            }
            for (HWND child = GetWindow(dialog, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
                if ((GetWindowLongPtrW(child, GWL_STYLE) & WS_TABSTOP) &&
                    !SetWindowSubclass(child, Navigate, 2, reinterpret_cast<DWORD_PTR>(self))) {
                    EndDialog(dialog, -1);
                    return TRUE;
                }
            }
            return TRUE;
        }
        auto* self = reinterpret_cast<SettingsDialog*>(GetWindowLongPtrW(dialog, DWLP_USER));
        return self ? self->Handle(msg, wparam, lparam) : FALSE;
    }

private:
    // 使用显示器工作区排除任务栏。跨屏移动时优先使用系统建议窗口所在的显示器。
    RECT WorkArea(const RECT* suggested = nullptr) const noexcept {
        const auto monitor = suggested ? MonitorFromRect(suggested, MONITOR_DEFAULTTONEAREST)
                                       : MonitorFromWindow(dialog_, MONITOR_DEFAULTTONEAREST);
        MONITORINFO info{};
        info.cbSize = sizeof(info);
        if (GetMonitorInfoW(monitor, &info)) return info.rcWork;
        RECT work{};
        if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) GetWindowRect(dialog_, &work);
        return work;
    }

    // 先让 Tab、Shift+Tab 沿用对话框默认顺序。焦点进入被裁掉的控件时再把该行滚入视窗。
    // 正在录制快捷键时，翻页键和 Home、End 仍由按键录制控件接收。
    static LRESULT CALLBACK Navigate(HWND window, UINT msg, WPARAM wp, LPARAM lp,
                                     UINT_PTR id, DWORD_PTR data) noexcept {
        auto& self = *reinterpret_cast<SettingsDialog*>(data);
        if (msg == WM_SETFOCUS) self.layout_.Reveal(window);
        if (msg == WM_KEYDOWN && self.recording_ == kShortcutCount && !CurrentModifiers()) {
            switch (wp) {
            case VK_PRIOR: self.layout_.Scroll(SB_PAGEUP); return 0;
            case VK_NEXT: self.layout_.Scroll(SB_PAGEDOWN); return 0;
            case VK_HOME: self.layout_.Scroll(SB_TOP); return 0;
            case VK_END: self.layout_.Scroll(SB_BOTTOM); return 0;
            }
        }
        if (msg == WM_NCDESTROY) RemoveWindowSubclass(window, Navigate, id);
        return DefSubclassProc(window, msg, wp, lp);
    }

    // 前台 Raw Input 是实际录制来源。保留按钮的消息入口，以接收辅助输入设备发来的普通键消息。
    static LRESULT CALLBACK RecordButton(HWND window, UINT msg, WPARAM wp, LPARAM lp,
                                         UINT_PTR id, DWORD_PTR data) noexcept {
        auto& self = *reinterpret_cast<SettingsDialog*>(data);
        if (self.recording_ != kShortcutCount && window == self.Button(self.recording_)) {
            switch (msg) {
            case WM_GETDLGCODE:
                return DLGC_WANTALLKEYS;
            case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP:
                self.ReadKey(static_cast<UINT>(wp), (HIWORD(lp) & 0xff), (HIWORD(lp) & KF_EXTENDED) != 0,
                             msg == WM_KEYUP || msg == WM_SYSKEYUP);
                return 0;
            case WM_CHAR: case WM_SYSCHAR:
                return 0;
            default:
                break;
            }
        }
        if (msg == WM_NCDESTROY) RemoveWindowSubclass(window, RecordButton, id);
        return DefSubclassProc(window, msg, wp, lp);
    }

    HWND Button(std::size_t index) const noexcept { return GetDlgItem(dialog_, IDC_SHORTCUT_FIRST + static_cast<int>(index)); }

    void Status(const wchar_t* text) const noexcept { SetDlgItemTextW(dialog_, IDC_SHORTCUT_STATUS, text); }

    void LoadPinPreference() noexcept {
        pinCloseInitially_ = ReadPinRightClickClose();
        CheckDlgButton(dialog_, IDC_PIN_RIGHT_CLOSE, pinCloseInitially_ ? BST_CHECKED : BST_UNCHECKED);
    }

    void StartupError(const wchar_t* text, HRESULT error) const noexcept {
        wchar_t message[240]{};
        std::swprintf(message, std::size(message), L"%ls（错误 0x%08lX）", text, static_cast<unsigned long>(error));
        SetDlgItemTextW(dialog_, IDC_STARTUP_STATUS, message);
    }

    // 读取只影响草稿；无法读取时禁止修改启动项，快捷键区域仍保持可用。
    void LoadStartup() noexcept {
        startupAvailable_ = false;
        StartupValue value;
        const HRESULT read = registration_.Read(value);
        if (FAILED(read)) {
            EnableWindow(GetDlgItem(dialog_, IDC_STARTUP_ENABLE), FALSE);
            StartupError(L"无法读取自启动状态，仍可修改快捷键。", read);
            return;
        }
        CheckDlgButton(dialog_, IDC_STARTUP_ENABLE, value.present ? BST_CHECKED : BST_UNCHECKED);
        const HRESULT path = CurrentExecutablePath(executable_);
        if (FAILED(path)) {
            EnableWindow(GetDlgItem(dialog_, IDC_STARTUP_ENABLE), FALSE);
            StartupError(L"无法获取程序路径，仍可修改快捷键。", path);
            return;
        }
        startupAvailable_ = true;
        startupInitiallyEnabled_ = value.present;
        startupPathChanged_ = false;
        if (value.present) {
            std::wstring expected;
            const HRESULT built = BuildStartupCommand(executable_, expected);
            const auto byteCount = (expected.size() + 1) * sizeof(wchar_t);
            startupPathChanged_ = FAILED(built) || value.type != REG_SZ || value.bytes.size() != byteCount ||
                std::memcmp(value.bytes.data(), expected.c_str(), byteCount) != 0;
        }
        EnableWindow(GetDlgItem(dialog_, IDC_STARTUP_ENABLE), TRUE);
        SetDlgItemTextW(dialog_, IDC_STARTUP_STATUS, kStartupHint);
    }

    void ShowBinding(std::size_t index, Hotkey binding) const noexcept {
        wchar_t label[96]{};
        wchar_t escaped[192]{};
        FormatHotkey(binding, label);
        std::size_t count = 0;
        for (const wchar_t* p = label; *p && count + 2 < std::size(escaped); ++p) {
            if (*p == L'&') escaped[count++] = L'&';
            escaped[count++] = *p;
        }
        SetWindowTextW(Button(index), escaped);
    }

    void Refresh() const noexcept {
        for (std::size_t i = 0; i < draft_.size(); ++i) {
            ShowBinding(i, draft_[i]);
            EnableWindow(GetDlgItem(dialog_, IDC_CLEAR_FIRST + static_cast<int>(i)), draft_[i].key != 0);
        }
    }

    void BeginRecording(std::size_t index) noexcept {
        if (recording_ == index) {
            StopRecording(false);
            return;
        }
        StopRecording(false);
        // 不使用后台监听或键盘钩子。只在对话框前台录制时接收键盘，并让 Enter、Esc、Tab 也可录制。
        const RAWINPUTDEVICE device{0x01, 0x06, RIDEV_NOLEGACY, dialog_};
        if (!RegisterRawInputDevices(&device, 1, sizeof(device))) {
            Status(L"无法开始按键录制，请重试。");
            return;
        }
        recording_ = index;
        candidate_ = {};
        mainReleased_ = false;
        for (std::size_t i = 0; i < modifiers_.size(); ++i) modifiers_[i] = GetAsyncKeyState(kModifierKeys[i]) < 0;
        SetWindowTextW(Button(index), L"请按键…");
        SetFocus(Button(index));
        EnableWindow(GetDlgItem(dialog_, IDOK), FALSE);
        Status(L"按下并松开所需按键。再次点击该条目可停止录制。");
    }

    void StopRecording(bool keep, bool refresh = true) noexcept {
        if (recording_ == kShortcutCount) return;
        const RAWINPUTDEVICE device{0x01, 0x06, RIDEV_REMOVE, nullptr};
        RegisterRawInputDevices(&device, 1, sizeof(device));
        const bool risky = keep && recording_ == ShortcutIndex(Shortcut::Capture) && IsRiskyCaptureKey(candidate_);
        if (keep && candidate_.key) draft_[recording_] = candidate_;
        recording_ = kShortcutCount;
        if (refresh) {
            EnableWindow(GetDlgItem(dialog_, IDOK), TRUE);
            Refresh();
            Status(risky ? L"这个单键会在其他程序输入时触发截图，建议改用组合键。"
                         : keep ? L"已录制。点击保存后生效。" : kHint);
        }
    }

    UINT Modifiers() const noexcept {
        return ((modifiers_[0] || modifiers_[1]) ? MOD_CONTROL : 0) |
               ((modifiers_[2] || modifiers_[3]) ? MOD_ALT : 0) |
               ((modifiers_[4] || modifiers_[5]) ? MOD_SHIFT : 0) |
               ((modifiers_[6] || modifiers_[7]) ? MOD_WIN : 0);
    }

    void ReadKey(UINT key, UINT scan, bool extended, bool up) noexcept {
        if (recording_ == kShortcutCount) return;
        if (key == VK_CONTROL) key = extended ? VK_RCONTROL : VK_LCONTROL;
        if (key == VK_MENU) key = extended ? VK_RMENU : VK_LMENU;
        if (key == VK_SHIFT) {
            // 部分键盘在扩展按键前发送额外的 Shift 扫描码，它并不表示用户按了 Shift。
            if (extended) return;
            key = MapVirtualKeyW(scan, MAPVK_VSC_TO_VK_EX);
            if (key != VK_LSHIFT && key != VK_RSHIFT) key = VK_LSHIFT;
        }
        for (std::size_t i = 0; i < modifiers_.size(); ++i) {
            if (key == kModifierKeys[i]) {
                modifiers_[i] = !up;
                if (candidate_.key && mainReleased_ && !Modifiers()) StopRecording(true);
                return;
            }
        }
        if (!IsMainKey(key)) return;
        // Print Screen 在部分键盘布局只报告释放；Pause 则可能没有释放事件。
        if (!candidate_.key && (!up || key == VK_SNAPSHOT)) {
            candidate_ = {Modifiers(), key};
            mainReleased_ = up || key == VK_PAUSE;
            ShowBinding(recording_, candidate_);
        }
        if (up && candidate_.key == key) mainReleased_ = true;
        if (candidate_.key && mainReleased_ && !Modifiers()) StopRecording(true);
    }

    void ReadRawInput(HRAWINPUT handle) noexcept {
        if (recording_ == kShortcutCount) return;
        RAWINPUT raw{};
        UINT size = sizeof(raw);
        if (GetRawInputData(handle, RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1) ||
            raw.header.dwType != RIM_TYPEKEYBOARD) return;
        const auto& key = raw.data.keyboard;
        if (key.VKey >= 0xff || key.MakeCode == KEYBOARD_OVERRUN_MAKE_CODE ||
            ((key.Flags & RI_KEY_E1) && key.VKey == VK_CONTROL)) return;
        ReadKey(key.VKey, key.MakeCode, (key.Flags & RI_KEY_E0) != 0, (key.Flags & RI_KEY_BREAK) != 0);
    }

    void Save() noexcept {
        if (recording_ != kShortcutCount) return;
        // 仅确认这次新录制的全局单键。旧配置保持有效，修改其他设置不会重复询问。
        // 在提交任何设置之前确认，选择“否”或对话框失败时保留草稿并返回全局键按钮。
        constexpr auto capture = ShortcutIndex(Shortcut::Capture);
        if (draft_[capture] != hotkeys_.bindings()[capture] && IsRiskyCaptureKey(draft_[capture])) {
            wchar_t key[96]{}, question[256]{};
            FormatHotkey(draft_[capture], key);
            std::swprintf(question, std::size(question),
                          L"在其他程序中按“%ls”也会启动截图，可能影响输入。确定将它设为全局截图键吗？", key);
            if (MessageBoxW(dialog_, question, L"确认全局截图单键", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
                Status(L"设置尚未保存。可重新录制组合键，或清除全局截图键。");
                SetFocus(Button(capture));
                return;
            }
        }
        const bool selected = IsDlgButtonChecked(dialog_, IDC_STARTUP_ENABLE) == BST_CHECKED;
        // 没改开关且路径一致时不再访问启动项，避免它的后续读取故障阻碍独立保存快捷键。
        // 保持勾选但路径变化仍视为待保存，支持用户移动程序后显式更新登记位置。
        const auto enabled = startupAvailable_ && (selected != startupInitiallyEnabled_ || (selected && startupPathChanged_))
            ? std::optional<bool>(selected) : std::nullopt;
        const bool pinClose = IsDlgButtonChecked(dialog_, IDC_PIN_RIGHT_CLOSE) == BST_CHECKED;
        const auto committed = CommitSettings(registration_, enabled, executable_, hotkeys_.bindings(), draft_,
            [this](const ShortcutBindings& bindings) noexcept { return hotkeys_.Apply(bindings); },
            pinClose != pinCloseInitially_ ? std::optional<bool>(pinClose) : std::nullopt);
        if (committed.succeeded()) {
            EndDialog(dialog_, IDOK);
            return;
        }
        if (FAILED(committed.startup)) {
            StartupError(L"自启动保存失败，快捷键未更改，请重试。", committed.startup);
            return;
        }
        if (FAILED(committed.rollback)) {
            LoadStartup();
            StartupError(startupAvailable_ ? L"恢复启动项失败，已读取实际状态，请检查后重试。"
                                          : L"恢复启动项失败，且无法读取实际状态。请重新打开设置。", committed.rollback);
        }
        if (FAILED(committed.pinRollback)) {
            LoadPinPreference();
            Status(L"恢复贴图右键设置失败，请检查上方选项后重试。");
            return;
        }
        if (FAILED(committed.pin)) {
            Status(L"无法保存贴图右键设置，快捷键未更改。请重试。");
            return;
        }
        if (FAILED(committed.rollback)) {
            Status(L"快捷键未保存，请检查上方自启动状态后重试。");
            return;
        }
        const auto& result = committed.shortcut;
        const wchar_t* reason = L"无法使用该按键。";
        switch (result.error) {
        case ShortcutError::Duplicate: reason = L"与另一条截图内快捷键重复。"; break;
        case ShortcutError::Reserved: reason = L"该键由 Windows 保留，请换一个。"; break;
        case ShortcutError::Occupied: reason = L"该键已被占用，请换一个。"; break;
        case ShortcutError::Registration: reason = L"Windows 无法注册该键，请换一个。"; break;
        case ShortcutError::Storage: Status(L"无法保存快捷键设置，原设置已保留。"); return;
        default: break;
        }
        wchar_t message[120]{};
        std::swprintf(message, std::size(message), L"%ls：%ls", ShortcutName(result.slot), reason);
        Status(message);
    }

    INT_PTR Handle(UINT msg, WPARAM wparam, LPARAM lparam) noexcept {
        switch (msg) {
        case WM_MOUSEWHEEL:
            layout_.Wheel(GET_WHEEL_DELTA_WPARAM(wparam));
            return TRUE;
        case WM_VSCROLL:
            layout_.Scroll(LOWORD(wparam));
            return TRUE;
        case WM_DPICHANGED: {
            const auto suggested = reinterpret_cast<const RECT*>(lparam);
            if (!suggested || !HIWORD(wparam)) return FALSE;
            const auto work = WorkArea(suggested);
            // 跨屏时建议矩形可能只有很小一段落在目标屏内，平移而非按交集挤压按钮。
            const LONG width = std::clamp(suggested->right - suggested->left, 1L, work.right - work.left);
            const LONG height = std::clamp(suggested->bottom - suggested->top, 1L, work.bottom - work.top);
            const LONG left = std::clamp(suggested->left, work.left, work.right - width);
            const LONG top = std::clamp(suggested->top, work.top, work.bottom - height);
            const RECT bounds{left, top, left + width, top + height};
            layout_.Fit(bounds, HIWORD(wparam));
            layout_.Reveal(GetFocus());
            return TRUE;
        }
        case WM_DISPLAYCHANGE:
        case WM_SETTINGCHANGE:
            if (msg == WM_DISPLAYCHANGE || wparam == SPI_SETWORKAREA) {
                layout_.Fit(WorkArea(), GetDpiForWindow(dialog_));
                layout_.Reveal(GetFocus());
            }
            return FALSE;
        case WM_INPUT:
            ReadRawInput(reinterpret_cast<HRAWINPUT>(lparam));
            DefWindowProcW(dialog_, msg, wparam, lparam);
            return TRUE;
        case WM_ACTIVATE:
            if (LOWORD(wparam) == WA_INACTIVE) StopRecording(false);
            return FALSE;
        case WM_DESTROY:
            StopRecording(false, false);
            return FALSE;
        case WM_CLOSE:
            StopRecording(false);
            EndDialog(dialog_, IDCANCEL);
            return TRUE;
        case WM_COMMAND: {
            const int id = LOWORD(wparam);
            if (id >= IDC_SHORTCUT_FIRST && id < IDC_SHORTCUT_FIRST + static_cast<int>(kShortcutCount)) {
                BeginRecording(static_cast<std::size_t>(id - IDC_SHORTCUT_FIRST));
            } else if (id >= IDC_CLEAR_FIRST && id < IDC_CLEAR_FIRST + static_cast<int>(kShortcutCount)) {
                StopRecording(false);
                draft_[id - IDC_CLEAR_FIRST] = {};
                Refresh();
                Status(L"已清除。点击保存后生效。");
            } else if (id == IDC_SHORTCUT_RESTORE) {
                StopRecording(false);
                draft_ = DefaultShortcuts();
                Refresh();
                Status(L"已恢复快捷键默认值。点击保存后生效。");
            } else if (id == IDC_STARTUP_ENABLE) {
                StopRecording(false);
                Status(L"已修改自启动选项。点击保存后生效。");
            } else if (id == IDC_PIN_RIGHT_CLOSE) {
                StopRecording(false);
                Status(IsDlgButtonChecked(dialog_, id) == BST_CHECKED
                    ? L"保存后右键将直接关闭贴图，不再显示菜单。" : L"保存后右键将打开贴图菜单。");
            } else if (id == IDOK) {
                Save();
            } else if (id == IDCANCEL) {
                StopRecording(false);
                EndDialog(dialog_, IDCANCEL);
            } else {
                return FALSE;
            }
            return TRUE;
        }
        default:
            return FALSE;
        }
    }

    SettingsLayout layout_;
    Hotkeys& hotkeys_;
    const StartupRegistration& registration_;
    ShortcutBindings draft_;
    std::wstring executable_;
    bool startupAvailable_ = false;
    bool startupInitiallyEnabled_ = false;
    bool startupPathChanged_ = false;
    bool pinCloseInitially_ = false;
    HWND dialog_ = nullptr;
    std::size_t recording_ = kShortcutCount;
    std::array<bool, std::size(kModifierKeys)> modifiers_{};
    Hotkey candidate_{};
    bool mainReleased_ = false;
};

}  // namespace

bool ReadPinRightClickClose() noexcept {
    DWORD value = 0, size = sizeof(value);
    return RegGetValueW(HKEY_CURRENT_USER, kPreferencesKey, kPinCloseValue, RRF_RT_REG_DWORD,
                        nullptr, &value, &size) == ERROR_SUCCESS && size == sizeof(value) && value == 1;
}

HRESULT WritePinRightClickClose(bool enabled) noexcept {
    if (!enabled) {
        const auto removed = RegDeleteKeyValueW(HKEY_CURRENT_USER, kPreferencesKey, kPinCloseValue);
        if (removed == ERROR_FILE_NOT_FOUND || removed == ERROR_PATH_NOT_FOUND) return S_OK;
        return HRESULT_FROM_WIN32(removed);
    }
    constexpr DWORD enabledValue = 1;
    const auto written = RegSetKeyValueW(HKEY_CURRENT_USER, kPreferencesKey, kPinCloseValue, REG_DWORD,
                                         &enabledValue, sizeof(enabledValue));
    return HRESULT_FROM_WIN32(written);
}

INT_PTR ShowSettingsDialog(HINSTANCE instance, HWND owner, Hotkeys& hotkeys, const StartupRegistration& registration) noexcept {
    SettingsDialog settings(hotkeys, registration);
    return DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_HOTKEYS), owner, SettingsDialog::Proc,
                           reinterpret_cast<LPARAM>(&settings));
}

}  // namespace picolet
