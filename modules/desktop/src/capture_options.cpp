#include <picolet/desktop/capture_options.h>
#include <picolet/desktop/split_dialog.h>
#include <picolet/resources/resources.h>

#include "settings_layout.h"

#include <cwchar>
#include <iterator>
#include <string>
#include <utility>

namespace picolet {
namespace {

// 窗口的嵌套消息循环也会处理托盘命令和会话通知。每个界面线程只允许一个操作，
// 确保锁屏时能准确取消最内层的文件夹选择器，并在退回外层后继续取消设置。
struct CapturePanel;
thread_local CapturePanel* active = nullptr;

struct CapturePanel {
    explicit CapturePanel(QuickSaveOptions* value = nullptr) noexcept : options(value) { active = this; }
    ~CapturePanel() { active = nullptr; }

    HWND dialog = nullptr;
    QuickSaveOptions* options;
    bool choosing = false;
    bool cancelled = false;
    bool ready = false;
    SettingsLayout layout;

    void Cancel() noexcept {
        if (cancelled) return;
        cancelled = true;
        if (choosing) CancelSplitDialogs();
        else if (dialog && options) EndDialog(dialog, IDCANCEL);
    }

    // 倒计时不使用 DialogBox，避免系统禁用所有者窗口或把焦点从目标应用移走。
    static INT_PTR CALLBACK Countdown(HWND window, UINT message, WPARAM wp, LPARAM) noexcept {
        if (!active) return FALSE;
        if (message == WM_INITDIALOG) {
            active->dialog = window;
            SetWindowTextW(window, L"截图倒计时");
            return FALSE;
        }
        if (message == WM_MOUSEACTIVATE) {
            SetWindowLongPtrW(window, DWLP_MSGRESULT, MA_NOACTIVATE);
            return TRUE;
        }
        if (message == WM_DESTROY) active->dialog = nullptr;
        if (message == WM_CLOSE || (message == WM_COMMAND && LOWORD(wp) == IDCANCEL) ||
            ((message == WM_KEYDOWN || message == WM_SYSKEYDOWN) && wp == VK_ESCAPE)) {
            active->Cancel();
            return TRUE;
        }
        return FALSE;
    }

    bool Remaining(unsigned seconds) const noexcept {
        wchar_t text[32]{};
        std::swprintf(text, std::size(text), L"%u 秒后截图", seconds);
        return SetDlgItemTextW(dialog, IDC_CAPTURE_REMAINING, text) != FALSE;
    }

    // 使用单调时钟计算剩余时间。只在倒计时期间读取 Esc 的按下状态，失焦后仍可取消，
    // 不注册临时全局快捷键，也不向其他应用发送或重放键盘消息。
    HRESULT Wait(unsigned seconds) noexcept {
        POINT point{};
        GetCursorPos(&point);
        MONITORINFO monitor{};
        monitor.cbSize = sizeof(monitor);
        RECT bounds{};
        if (!GetMonitorInfoW(MonitorFromPoint(point, MONITOR_DEFAULTTONEAREST), &monitor) ||
            !GetWindowRect(dialog, &bounds) || !Remaining(seconds)) return LastErrorResult();
        const auto work = monitor.rcWork;
        const auto left = work.left + (work.right - work.left - (bounds.right - bounds.left)) / 2;
        if (!SetWindowPos(dialog, HWND_TOPMOST, left, work.top + Dip(16, GetDpiForWindow(dialog)), 0, 0,
                          SWP_NOACTIVATE | SWP_NOSIZE | SWP_SHOWWINDOW)) return LastErrorResult();
        const ULONGLONG deadline = GetTickCount64() + 1000ULL * seconds;
        while (dialog && !cancelled) {
            // 每批限制消息数，持续移动鼠标时也可及时刷新。退出消息交还主循环。
            MSG msg{};
            for (int i = 0; i < 64 && !cancelled && dialog && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE); ++i) {
                if (msg.message == WM_QUIT) {
                    PostQuitMessage(static_cast<int>(msg.wParam));
                    return S_FALSE;
                }
                if ((msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN) && msg.wParam == VK_ESCAPE)
                    return S_FALSE;
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (!dialog || cancelled || (GetAsyncKeyState(VK_ESCAPE) & 0x8000)) return S_FALSE;
            const auto now = GetTickCount64();
            if (now >= deadline) return S_OK;
            const auto remaining = static_cast<unsigned>((deadline - now + 999) / 1000);
            if (remaining != seconds && !Remaining(remaining)) return LastErrorResult();
            seconds = remaining;
            if (MsgWaitForMultipleObjectsEx(0, nullptr, 15, QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_FAILED)
                return LastErrorResult();
        }
        return S_FALSE;
    }

    // 读取整个编辑框，避免截断较长路径后写入另一个合法但非用户指定的目录。
    bool Read(int id, std::wstring& text) const {
        const HWND edit = GetDlgItem(dialog, id);
        const int length = GetWindowTextLengthW(edit);
        if (length < 0 || length > 32767) return false;
        text.resize(static_cast<std::size_t>(length) + 1);
        if (GetWindowTextW(edit, text.data(), length + 1) != length) return false;
        text.resize(static_cast<std::size_t>(length));
        return true;
    }

    void Status(const wchar_t* text) const noexcept { SetDlgItemTextW(dialog, IDC_QUICK_STATUS, text); }

    // 编辑期间只检查模板。直到用户明确保存才由 WriteQuickSave 访问目录，避免在输入
    // 网络路径时反复访问远程文件系统。写入失败仍保留编辑内容，原配置保持不变。
    void Preview(bool save) {
        QuickSaveOptions candidate;
        std::wstring name;
        SYSTEMTIME time{};
        GetLocalTime(&time);
        if (!Read(IDC_QUICK_PATTERN, candidate.pattern) ||
            FAILED(QuickSaveName(candidate, {1920, 1080}, time, 1, name))) {
            SetDlgItemTextW(dialog, IDC_QUICK_PREVIEW, L"");
            Status(L"文件名模板无效。请检查占位符、文件名长度和特殊字符。");
            return;
        }
        SetDlgItemTextW(dialog, IDC_QUICK_PREVIEW, name.c_str());
        if (!save) {
            Status(L"自动补全 .png。遇到同名文件时递增序号，保留已有文件。");
            return;
        }
        if (!Read(IDC_QUICK_DIRECTORY, candidate.directory) || candidate.directory.empty()) {
            Status(L"请选择一个已存在的文件夹。");
            return;
        }
        if (cancelled) return;
        const auto result = WriteQuickSave(candidate);
        if (result != S_OK) {
            if (result == E_OUTOFMEMORY) Status(L"内存不足，未保存设置。请稍后重试。");
            else if (result == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED))
                Status(L"无法访问文件夹或写入用户设置。请检查权限后重试。");
            else Status(L"保存失败。请确认文件夹存在、路径完整且可以访问。");
            return;
        }
        *options = std::move(candidate);
        EndDialog(dialog, IDOK);
    }

    void Browse() noexcept {
        std::wstring directory;
        choosing = true;
        const auto result = ChooseOutputDirectory(dialog, L"选择快速保存文件夹", directory);
        choosing = false;
        if (!dialog) return;
        if (cancelled) EndDialog(dialog, IDCANCEL);
        else if (FAILED(result)) Status(L"无法打开文件夹选择器，可直接输入文件夹路径。");
        else if (result == S_OK) SetDlgItemTextW(dialog, IDC_QUICK_DIRECTORY, directory.c_str());
    }

    static INT_PTR CALLBACK Settings(HWND window, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        if (!active) return FALSE;
        auto& panel = *active;
        try {
            if (msg == WM_INITDIALOG) {
                panel.dialog = window;
                MONITORINFO info{};
                info.cbSize = sizeof(info);
                if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &info) ||
                    !panel.layout.Initialize(window, info.rcWork, true) ||
                    !SetDlgItemTextW(window, IDC_QUICK_DIRECTORY, panel.options->directory.c_str()) ||
                    !SetDlgItemTextW(window, IDC_QUICK_PATTERN, panel.options->pattern.c_str())) {
                    EndDialog(window, -1);
                    return TRUE;
                }
                panel.ready = true;
                panel.Preview(false);
                if (panel.cancelled) EndDialog(window, IDCANCEL);
                return TRUE;
            }
            if (msg == WM_DESTROY) panel.dialog = nullptr;
            if (msg == WM_DPICHANGED && lp) {
                panel.layout.Fit(*reinterpret_cast<RECT*>(lp), HIWORD(wp));
                return TRUE;
            }
            if (msg == WM_CLOSE || (msg == WM_COMMAND && LOWORD(wp) == IDCANCEL)) {
                panel.Cancel();
                return TRUE;
            }
            if (msg != WM_COMMAND || !panel.ready || panel.cancelled || panel.choosing) return FALSE;
            const WORD id = LOWORD(wp);
            if (HIWORD(wp) == EN_CHANGE && (id == IDC_QUICK_PATTERN || id == IDC_QUICK_DIRECTORY)) {
                panel.Preview(false);
                return TRUE;
            }
            if (HIWORD(wp) != BN_CLICKED) return FALSE;
            switch (id) {
            case IDC_QUICK_BROWSE: panel.Browse(); return TRUE;
            case IDC_QUICK_RESET:
                SetDlgItemTextW(window, IDC_QUICK_PATTERN, QuickSaveOptions{}.pattern.c_str());
                return TRUE;
            case IDOK: panel.Preview(true); return TRUE;
            }
        } catch (...) {
            panel.Status(L"内存不足。请缩短文件名模板或文件夹路径后重试。");
            return TRUE;
        }
        return FALSE;
    }
};

}  // namespace

HRESULT ShowCaptureCountdown(HINSTANCE instance, HWND owner, unsigned seconds) noexcept {
    if (!seconds || seconds > 60) return E_INVALIDARG;
    if (active) return HRESULT_FROM_WIN32(ERROR_BUSY);
    CapturePanel panel;
    if (!CreateDialogParamW(instance, MAKEINTRESOURCEW(IDD_CAPTURE_COUNTDOWN), owner, CapturePanel::Countdown, 0))
        return LastErrorResult();
    FontHandle emphasis;
    LOGFONTW font{};
    const auto normal = reinterpret_cast<HFONT>(SendMessageW(panel.dialog, WM_GETFONT, 0, 0));
    if (normal && GetObjectW(normal, sizeof(font), &font)) {
        font.lfHeight = MulDiv(font.lfHeight, 4, 3);
        font.lfWeight = FW_BOLD;
        emphasis.reset(CreateFontIndirectW(&font));
        if (emphasis) SendDlgItemMessageW(panel.dialog, IDC_CAPTURE_REMAINING, WM_SETFONT,
                                          reinterpret_cast<WPARAM>(emphasis.get()), FALSE);
    }
    const auto result = panel.cancelled ? S_FALSE : panel.Wait(seconds);
    if (panel.dialog && !DestroyWindow(panel.dialog)) return LastErrorResult();
    return panel.cancelled ? S_FALSE : result;
}

HRESULT EditQuickSave(HINSTANCE instance, HWND owner, QuickSaveOptions& options) noexcept {
    if (active) return HRESULT_FROM_WIN32(ERROR_BUSY);
    CapturePanel panel(&options);
    const auto result = DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_QUICK_SAVE), owner, CapturePanel::Settings, 0);
    return result == IDOK ? S_OK : result == -1 ? E_FAIL : S_FALSE;
}

void CancelCaptureOptions() noexcept {
    if (active) active->Cancel();
}

}  // namespace picolet
