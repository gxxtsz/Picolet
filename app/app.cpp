#include "privacy.h"
#include <picolet/capture/capture_edit.h>
#include <picolet/capture/image.h>
#include <picolet/capture/scroll_stitcher.h>
#include <picolet/desktop/capture_menu.h>
#include <picolet/desktop/capture_options.h>
#include <picolet/desktop/quick_save.h>
#include <picolet/desktop/export.h>
#include <picolet/desktop/split_dialog.h>
#include <picolet/desktop/gif_clipboard.h>
#include <picolet/desktop/gif_recording.h>
#include <picolet/desktop/gif_options.h>
#include <picolet/desktop/hotkeys.h>
#include <picolet/desktop/long_capture.h>
#include <picolet/desktop/overlay.h>
#include <picolet/desktop/pins.h>
#include <picolet/desktop/pin_menu.h>
#include <picolet/desktop/preferences.h>
#include <picolet/desktop/shortcut_dialog.h>
#include <picolet/desktop/startup.h>
#include <picolet/resources/resources.h>
#include <picolet/resources/picolet_version.h>
#include <picolet/win32.h>

#include <commctrl.h>
#include <dwmapi.h>
#include <objbase.h>
#include <gdiplus.h>
#include <shellapi.h>
#include <windowsx.h>
#include <wtsapi32.h>

#include <cwchar>
#include <memory>
#include <new>
#include <vector>

namespace picolet {
namespace {

constexpr wchar_t kTitle[] = L"Picolet";
constexpr wchar_t kControllerClass[] = L"Picolet.Tray";
constexpr wchar_t kInstanceName[] = L"Local\\Picolet.Screenshot.Instance";
constexpr wchar_t kElevatedRestartArgument[] = L"--elevated-restart";
constexpr UINT kTrayIcon = 1;
constexpr UINT kTrayMessage = WM_APP + 1;
constexpr UINT kGuideRequest = WM_APP + 17;
constexpr UINT kCaptureRequest = WM_APP + 4;
constexpr UINT_PTR kGifRecordingTimer = 0x5047;
constexpr UINT_PTR kInterruptedTimer = 0x5048;
constexpr UINT kInterruptedLifetime = 5 * 60 * 1000;
enum TrayCommand : UINT { TrayCapture = 2001, TraySettings, TrayExit, TrayRestartElevated, TrayRestore, TrayDiscard, TrayGuide, TrayDirectory, TrayPrivacy };
enum class Operation { Idle, Countdown, PendingCapture, Selecting, Scrolling, RecordingGif, EditingLong, EditingSettings, Output, Restarting, Exiting };

// 遮罩保存指向冻结帧的指针，原生窗口又保存指向遮罩的指针。挂起和恢复仅转移所有权，
// 不移动这两个对象，也不复制桌面像素。释放最后一个所有者时先销毁窗口，再释放冻结画面。
struct CaptureSession {
    DesktopFrame frame;
    SelectionOverlay overlay;
    bool excludePins = false;  // 只属于这次截图。中断时释放隐藏状态，恢复编辑时重新排除当前贴图。

    void Close() noexcept {
        overlay.Close();
        frame = {};
    }
    ~CaptureSession() { if (overlay.window()) overlay.Close(); }
};

// 对照现有登记与本进程的完整路径，不在启动或打开托盘菜单时自动修改设置。
// 旧登记无法读取时交给设置页报告原因，不把“没有读取权限”误报为“文件已删除”。
bool StartupNeedsAttention() noexcept {
    StartupValue value;
    StartupLocation status;
    std::wstring path;
    return SUCCEEDED(StartupRegistration{}.Read(value)) && value.present &&
           SUCCEEDED(CurrentExecutablePath(path)) && SUCCEEDED(InspectStartup(value, path, status)) && status.changed;
}

void ShowError(HWND owner, const wchar_t* message) noexcept {
    MessageBoxW(owner, message, kTitle, MB_OK | MB_ICONERROR);
}

// 只在带标注的截图进入录制前调用。关闭、回车、弹窗失败都回到编辑器。
// 有可转换区域时必须主动选择是否应用，绝不默默丢弃遮挡。
bool ConfirmGif(HWND owner, std::vector<RECT>& masks) noexcept {
    constexpr int protect = 110, unprotected = 111;
    const TASKDIALOG_BUTTON actions[]{
        {IDCANCEL, L"返回检查标注"},
        {protect, L"把实心遮挡、马赛克和实心矩形转为固定黑色遮挡并录制"},
        {unprotected, L"录制原始桌面，不保留遮挡"}
    };
    TASKDIALOGCONFIG dialog{};
    dialog.cbSize = sizeof(dialog);
    dialog.hwndParent = owner;
    dialog.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_USE_COMMAND_LINKS | TDF_POSITION_RELATIVE_TO_WINDOW;
    dialog.pszWindowTitle = L"Picolet · 录制 GIF";
    dialog.pszMainInstruction = L"录制实时桌面，截图标注不会自动保留";
    dialog.pszContent = masks.empty()
        ? L"请确认没有敏感内容。需要保护的区域可先用实心遮挡、马赛克或实心矩形框出。录制结束后会先预览。"
        : L"固定遮挡不会跟随滚动或移动的内容。文字、箭头等其他标注不会录入。录制结束后请在预览中检查。";
    const TASKDIALOG_BUTTON plain[]{actions[0], actions[2]};
    dialog.pButtons = masks.empty() ? plain : actions;
    dialog.cButtons = masks.empty() ? 2 : 3;
    dialog.nDefaultButton = IDCANCEL;
    int choice = IDCANCEL;
    if (FAILED(TaskDialogIndirect(&dialog, &choice, nullptr, nullptr))) return false;
    if (choice == unprotected) masks.clear();
    return choice == protect || choice == unprotected;
}

// 查询当前进程正在使用的令牌，区分管理员账户的普通进程和已获得管理员权限的进程。
bool IsProcessElevated() noexcept {
    HANDLE raw = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)) return false;
    const KernelHandle token(raw);
    TOKEN_ELEVATION elevation{};
    DWORD size = 0;
    return GetTokenInformation(token.get(), TokenElevation, &elevation, sizeof(elevation), &size) && elevation.TokenIsElevated;
}

// 隐藏的顶层窗口统一接收托盘、热键与显示变化。各采集会话在 UI 线程串行切换，后台结果回到此线程发布。
class App {
public:
    explicit App(HINSTANCE instance, bool autostart, bool elevated) noexcept
        : instance_(instance), autostart_(autostart), elevated_(elevated) {}
    ~App() { if (window_) DestroyWindow(window_); }

    bool Initialize() noexcept;
    int Run() noexcept;

private:
    static LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) noexcept;
    LRESULT Handle(UINT message, WPARAM wparam, LPARAM lparam) noexcept;

    NOTIFYICONDATAW TrayData() const noexcept;
    bool AddTrayIcon() noexcept;
    void Notify(const wchar_t* message) noexcept;
    void HandleTrayMessage(WPARAM wparam, LPARAM lparam) noexcept;
    // 构建菜单时读取最近成功的桌面范围。命令返回后再检查锁屏状态，避免延用失效坐标。
    void ShowTrayMenu(POINT anchor) noexcept;
    void ShowSettings() noexcept;
    // 在托盘打开内存历史、临时文件统计与清理。历史输出只读所选成品，不产生重复记录。
    void ManagePrivacy() noexcept;
    // 只定位当前进程所在文件夹。绝不打开启动登记中可能已过期或指向别处的路径。
    void OpenProgramDirectory() noexcept;
    // 托盘就绪后显示引导。开机启动不弹前台窗口，手动打开引导不会重复写首次标记。
    void Guide(bool first) noexcept;
    // 每次从暂停恢复都检查系统是否接受了全局热键。相同错误只通知一次，恢复成功后重置。
    void ResumeHotkeys() noexcept;
    void AlertHotkey() noexcept;
    // 启动时会话服务可能尚未就绪。依赖锁屏清理的操作再次尝试登记，已监听时不重复注册。
    bool EnsureSessionNotifications() noexcept;
    // 由用户从托盘触发。系统确认并启动新进程后退出当前实例，取消或失败时恢复托盘操作和快捷键。
    void RestartElevated() noexcept;

    // excludePins 只对本次冻结帧及从该帧启动的滚动采集或 GIF 录制有效，不写入用户设置。
    // repeat 只复用已验证的坐标，仍须重新采集当前桌面。倒计时取消不进入采集流程。
    void RequestCapture(bool excludePins = false, bool repeat = false) noexcept;
    // 从托盘进入倒计时。退出浮窗后才发出普通截图请求，超时以外的任何返回均不采集。
    void DelayedCapture(unsigned seconds) noexcept;
    // 从托盘修改快速保存偏好，或者在首次快速保存时确认。取消保留原有目录和模板。
    void ShowQuickOptions() noexcept;
    // 仅处理当前可见的最终成图。成功时返回实际文件路径，取消时不结束编辑或改动剪贴板。
    HRESULT SaveQuickImage(const Image& image, std::wstring& path) noexcept;
    // 托盘消息返回后再隐藏贴图并采集。隐藏或刷新失败时放弃本次截图，避免误带入贴图。
    // repeat 为真时在新的冻结帧上自动框选上次范围。若显示配置变化则退回自由框选。
    void StartCapture(bool excludePins, bool repeat) noexcept;
    // 在用户选择退出或重新启动时说明即将关闭的贴图数量，包括已隐藏的贴图。
    bool ConfirmClosingPins() noexcept;
    // 进入本次排除模式后等待桌面合成器刷新并复查可见性，任一环节失败立即还原原先的贴图。
    bool ExcludePins() noexcept;
    // 统一提交当前编辑的输出动作。快速保存与常规保存共用合成、取消处理与可选成品历史。
    void HandleOverlayAction(OverlayAction action) noexcept;
    // 从受管贴图复制原尺寸像素进入独立编辑器。pin 在编辑时暂时隐藏，结束编辑即恢复。
    // image 仅供同步处理该消息时借用，先核对其与窗口的所属关系再读取。
    void EditPin(const Image* image, HWND pin) noexcept;
    // 截图失焦时保存最近一次普通编辑，恢复全局热键。再次按截图键创建独立会话。
    void InterruptCapture() noexcept;
    // 只允许在空闲时从托盘恢复，通过单调时钟复核时限，防止菜单打开期间超时仍能恢复。
    void RestoreCapture() noexcept;
    // 释放中断的冻结帧和窗口。主动丢弃、超时、桌面布局变化与退出共用该清理入口。
    void DiscardInterrupted() noexcept;
    void ExpireInterrupted() noexcept;
    // 登录会话锁定、注销或断开时清除中断记录，同时结束当前编辑和录制。
    void HandleSessionChange(WPARAM event) noexcept;
    // 长截图保留原遮罩直到新编辑器成功打开；取消或创建失败均可恢复原截图。
    void StartLongCapture() noexcept;
    void HandleScrollAction(ScrollAction action) noexcept;
    // 保留原截图供取消或失败时恢复，成功复制或显示配置失效时结束整个截图会话。
    void StartGifRecording() noexcept;
    void UpdateGifRecording() noexcept;
    void StopGifForDisplayChange() noexcept;
    SelectionOverlay& ActiveEditor() noexcept { return longEditing_ ? longEditor_ : active_->overlay; }
    void EndCapture(const wchar_t* error = nullptr) noexcept;

    HINSTANCE instance_;
    HWND window_ = nullptr;
    HICON icon_ = nullptr;
    UINT taskbarCreated_ = 0;
    bool trayAdded_ = false;
    bool trayVersion4_ = false;
    bool autostart_ = false;
    bool elevated_ = false;
    bool hotkeysStarted_ = false;
    ShortcutResult hotkeyState_{};
    bool settingsNotification_ = false;
    TrayStartupRetry trayRetry_;
    bool menuOpen_ = false;
    Operation operation_ = Operation::Idle;
    Hotkeys hotkeys_;
    std::unique_ptr<CaptureSession> active_, interrupted_;
    ULONGLONG interruptDeadline_ = 0;
    bool sessionNotifications_ = false, sessionLocked_ = false;
    SelectionOverlay longEditor_;
    LongCaptureSession scrolling_;
    GifRecordingSession gifRecording_;
    DesktopFrame longFrame_;
    RECT longAnchor_{};
    // 长图可在屏幕重排后继续编辑，但此时原窗口坐标只作贴图定位参考，不能再成为重复截图范围。
    bool longAreaValid_ = false;
    RECT lastArea_{};  // 仅保存成功输出时的桌面区域。显示器变化、锁屏和进程退出即失效。
    bool longEditing_ = false;
    PinWindows pins_;
    ScreenshotHistory history_;
    HWND editingPin_ = nullptr;
};

bool App::Initialize() noexcept {
    icon_ = LoadIconW(instance_, MAKEINTRESOURCEW(IDI_PICOLET));
    if (!icon_) icon_ = LoadIconW(nullptr, IDI_APPLICATION);
    taskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW definition{};
    definition.cbSize = sizeof(definition);
    definition.lpfnWndProc = WindowProc;
    definition.hInstance = instance_;
    definition.hIcon = icon_;
    definition.lpszClassName = kControllerClass;
    if (!RegisterClassExW(&definition) || !SelectionOverlay::Register(instance_, icon_) ||
        !PinWindows::Register(instance_, icon_) || !LongCaptureSession::Register(instance_, icon_) ||
        !GifRecordingSession::Register(instance_, icon_)) return false;
    // 使用隐藏的顶层窗口。消息专用窗口收不到 Explorer 的托盘重建广播。
    if (!CreateWindowExW(WS_EX_TOOLWINDOW, kControllerClass, kTitle, WS_POPUP,
                         0, 0, 0, 0, nullptr, nullptr, instance_, this)) return false;
    EnsureSessionNotifications();
    // 没有可靠的会话变更通知就不能保证锁屏清空，因此本次启动暂不保留图片。
    history_.Enable(sessionNotifications_ && ReadHistoryEnabled());
    CleanupGifClipboardFiles();
    if (AddTrayIcon()) return true;
    // 登录启动时 Explorer 可能仍在初始化：保留消息循环异步等待，不阻塞界面线程。
    return autostart_ && SUCCEEDED(trayRetry_.Begin(window_, GetTickCount64()));
}

int App::Run() noexcept {
    MSG message{};
    BOOL next;
    while ((next = GetMessageW(&message, nullptr, 0, 0)) > 0) {
        if ((operation_ == Operation::Selecting || operation_ == Operation::EditingLong) && ActiveEditor().HandleKey(message)) continue;
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return next == -1 ? 1 : static_cast<int>(message.wParam);
}

LRESULT CALLBACK App::WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) noexcept {
    if (message == WM_NCCREATE) {
        auto* self = static_cast<App*>(reinterpret_cast<const CREATESTRUCTW*>(lparam)->lpCreateParams);
        self->window_ = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    auto* self = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (self && message == WM_NCDESTROY) {
        SetWindowLongPtrW(window, GWLP_USERDATA, 0);
        self->window_ = nullptr;
        self = nullptr;
    }
    return self ? self->Handle(message, wparam, lparam) : DefWindowProcW(window, message, wparam, lparam);
}

LRESULT App::Handle(UINT message, WPARAM wparam, LPARAM lparam) noexcept {
    if (taskbarCreated_ && message == taskbarCreated_) {
        if (trayRetry_.waiting()) {
            if (trayRetry_.Attempt(GetTickCount64(), [this]() noexcept { return AddTrayIcon(); }) ==
                TrayStartupRetry::Result::TimedOut) DestroyWindow(window_);
        } else AddTrayIcon();
        return 0;
    }
    switch (message) {
    case WM_TIMER:
        if (wparam == kInterruptedTimer) {
            ExpireInterrupted();
            return 0;
        }
        if (wparam == kGifRecordingTimer && operation_ == Operation::RecordingGif) {
            UpdateGifRecording();
            return 0;
        }
        if (wparam == TrayStartupRetry::kTimer && trayRetry_.waiting()) {
            if (trayRetry_.Attempt(GetTickCount64(), [this]() noexcept { return AddTrayIcon(); }) ==
                TrayStartupRetry::Result::TimedOut) DestroyWindow(window_);
            return 0;
        }
        break;
    case kTrayMessage:
        HandleTrayMessage(wparam, lparam);
        return 0;
    case WM_HOTKEY:
        if (hotkeys_.Match(wparam, lparam)) RequestCapture();
        return 0;
    case kGuideRequest:
        Guide(wparam != 0);
        return 0;
    case kCaptureRequest:
        if (operation_ == Operation::PendingCapture) StartCapture(wparam != 0, lparam != 0);
        return 0;
    case kPinPassThrough:
        Notify(L"贴图已开启鼠标穿透。右击托盘图标，选择“恢复贴图并取消穿透”即可重新操作。");
        return 0;
    case kEditPin:
        EditPin(reinterpret_cast<const Image*>(wparam), reinterpret_cast<HWND>(lparam));
        return 0;
    case kOverlayAction:
        if ((operation_ == Operation::Selecting || operation_ == Operation::EditingLong) &&
            reinterpret_cast<HWND>(lparam) == ActiveEditor().window()) HandleOverlayAction(static_cast<OverlayAction>(wparam));
        return 0;
    case kScrollAction:
        if (operation_ == Operation::Scrolling && reinterpret_cast<HWND>(lparam) == scrolling_.window())
            HandleScrollAction(static_cast<ScrollAction>(wparam));
        return 0;
    case WM_WTSSESSION_CHANGE:
        HandleSessionChange(wparam);
        return 0;
    case WM_DISPLAYCHANGE:
        lastArea_ = {};
        longAreaValid_ = false;
        if (operation_ == Operation::Countdown) CancelCaptureOptions();
        DiscardInterrupted();
        if (operation_ == Operation::Scrolling) scrolling_.StopForDisplayChange();
        else if (operation_ == Operation::RecordingGif) StopGifForDisplayChange();
        else if (active_ && !longEditing_ && (operation_ == Operation::Selecting || operation_ == Operation::Output))
            active_->overlay.Cancel();
        return 0;
    case WM_ENDSESSION:
        if (wparam) DestroyWindow(window_);
        return 0;
    case WM_DESTROY:
        operation_ = Operation::Exiting;
        CancelCaptureOptions();
        CancelSplitDialogs();
        ClosePrivacyDialog();
        history_.Clear();
        CancelPngExport();
        if (sessionNotifications_) WTSUnRegisterSessionNotification(window_);
        DiscardInterrupted();
        trayRetry_.Stop();
        hotkeys_.Stop();
        KillTimer(window_, kGifRecordingTimer);
        gifRecording_.Close();
        active_.reset();
        longEditor_.Close();
        scrolling_.Close();
        pins_.CloseAll();
        if (trayAdded_) {
            auto data = TrayData();
            Shell_NotifyIconW(NIM_DELETE, &data);
        }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window_, message, wparam, lparam);
}

NOTIFYICONDATAW App::TrayData() const noexcept {
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = window_;
    data.uID = kTrayIcon;
    return data;
}

bool App::AddTrayIcon() noexcept {
    auto data = TrayData();
    data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    data.uCallbackMessage = kTrayMessage;
    data.hIcon = icon_;
    std::swprintf(data.szTip, std::size(data.szTip), L"Picolet %ls 截图工具%ls", PICOLET_VERSION_WTEXT,
                  elevated_ ? L"（管理员）" : L"");
    trayAdded_ = Shell_NotifyIconW(NIM_ADD, &data) != FALSE;
    if (trayAdded_) {
        trayRetry_.Stop();
        data.uVersion = NOTIFYICON_VERSION_4;
        trayVersion4_ = Shell_NotifyIconW(NIM_SETVERSION, &data) != FALSE;
        // 重试成功及 Explorer 重建均走此处，但快捷键配置只加载一次。
        if (!hotkeysStarted_) {
            hotkeyState_ = hotkeys_.Start(window_);
            hotkeysStarted_ = true;
            const bool first = ShouldShowGuide(autostart_);
            if (!autostart_ && (first || hotkeyState_.error != ShortcutError::None)) {
                if (!PostMessageW(window_, kGuideRequest, first, 0)) AlertHotkey();
            } else if (hotkeyState_.error != ShortcutError::None) AlertHotkey();
            else if (!autostart_ && StartupNeedsAttention()) {
                Notify(L"开机自启动登记与当前程序不一致。点击查看路径，保持勾选并保存即可更新。");
                settingsNotification_ = true;
            }
        }
    }
    return trayAdded_;
}

void App::Notify(const wchar_t* message) noexcept {
    settingsNotification_ = false;
    if (!trayAdded_) return;
    auto data = TrayData();
    data.uFlags = NIF_INFO;
    data.dwInfoFlags = NIIF_INFO | NIIF_NOSOUND;
    lstrcpynW(data.szInfoTitle, kTitle, static_cast<int>(std::size(data.szInfoTitle)));
    lstrcpynW(data.szInfo, message, static_cast<int>(std::size(data.szInfo)));
    Shell_NotifyIconW(NIM_MODIFY, &data);
}

void App::HandleTrayMessage(WPARAM wparam, LPARAM lparam) noexcept {
    const UINT event = trayVersion4_ ? LOWORD(lparam) : static_cast<UINT>(lparam);
    if (event == NIN_BALLOONUSERCLICK && settingsNotification_ && !sessionLocked_ &&
        !menuOpen_ && operation_ == Operation::Idle) {
        settingsNotification_ = false;
        ShowSettings();
        return;
    }
    if ((trayVersion4_ && (event == NIN_SELECT || event == NIN_KEYSELECT)) || (!trayVersion4_ && event == WM_LBUTTONUP)) {
        RequestCapture();
        return;
    }
    if ((trayVersion4_ && event == WM_CONTEXTMENU) || (!trayVersion4_ && event == WM_RBUTTONUP)) {
        POINT anchor{GET_X_LPARAM(wparam), GET_Y_LPARAM(wparam)};
        if (!trayVersion4_ || (anchor.x == -1 && anchor.y == -1)) GetCursorPos(&anchor);
        ShowTrayMenu(anchor);
    }
}

void App::ShowTrayMenu(POINT anchor) noexcept {
    if (operation_ != Operation::Idle || menuOpen_ || sessionLocked_) return;
    ExpireInterrupted();
    const MenuHandle menu(CreatePopupMenu());
    if (!menu) return;
    wchar_t key[96]{};
    wchar_t escaped[192]{};
    wchar_t label[220]{};
    const auto binding = hotkeys_.bindings()[ShortcutIndex(Shortcut::Capture)];
    FormatHotkey(binding, key);
    std::size_t n = 0;
    for (const wchar_t* p = key; *p && n + 2 < std::size(escaped); ++p) {
        if (*p == L'&') escaped[n++] = L'&';
        escaped[n++] = *p;
    }
    std::swprintf(label, std::size(label), L"截图\t%ls%ls", escaped,
                  binding.key && !hotkeys_.enabled() ? L"（未启用）" : L"");
    AppendMenuW(menu.get(), MF_STRING, TrayCapture, label);
    if (!AppendCaptureModes(menu.get(), lastArea_)) {
        Notify(L"无法创建截图方式菜单，请重新打开托盘菜单。");
        return;
    }
    if (!AppendPinCommands(menu.get(), pins_.HasVisible(), pins_.CanRestore())) {
        Notify(L"创建贴图菜单失败，请重新打开托盘菜单。");
        return;
    }
    if (interrupted_) {
        AppendMenuW(menu.get(), MF_STRING, TrayRestore, L"恢复上次编辑");
        AppendMenuW(menu.get(), MF_STRING, TrayDiscard, L"丢弃上次编辑…");
    }
    AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
    AppendGifOptions(menu.get(), ReadGifOptions());
    AppendMenuW(menu.get(), MF_STRING, TrayPrivacy, L"隐私与截图历史…");
    AppendMenuW(menu.get(), MF_STRING, TrayGuide, L"截图使用引导…");
    AppendMenuW(menu.get(), MF_STRING, TraySettings, StartupNeedsAttention() ? L"设置…\t启动路径需更新" : L"设置…");
    AppendMenuW(menu.get(), MF_STRING, TrayDirectory, L"打开程序目录\tPicolet " PICOLET_VERSION_WTEXT);
    if (!elevated_) AppendMenuW(menu.get(), MF_STRING, TrayRestartElevated, L"以管理员身份重新启动…");
    AppendMenuW(menu.get(), MF_STRING, TrayExit, L"退出");

    menuOpen_ = true;
    hotkeys_.Pause();
    SetForegroundWindow(window_);
    const UINT alignment = GetSystemMetrics(SM_MENUDROPALIGNMENT) ? TPM_RIGHTALIGN : TPM_LEFTALIGN;
    const UINT command = TrackPopupMenuEx(menu.get(), TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON | alignment,
                                          anchor.x, anchor.y, window_, nullptr);
    PostMessageW(window_, WM_NULL, 0, 0);
    menuOpen_ = false;
    if (operation_ == Operation::Exiting) return;
    if (sessionLocked_) { ResumeHotkeys(); return; }
    if (command >= GifNow && command <= GifPreviewFirst) {
        if (FAILED(ApplyGifOption(command))) Notify(L"无法保存 GIF 录制设置，已保留原配置。");
        ResumeHotkeys();
        return;
    }
    switch (command) {
    case TrayCapture: RequestCapture(); break;
    case TrayDelayThree: DelayedCapture(3); break;
    case TrayDelayFive: DelayedCapture(5); break;
    case TrayRepeatArea: RequestCapture(false, true); break;
    case TrayQuickOptions: ShowQuickOptions(); break;
    case TrayExcludePins: RequestCapture(true); break;
    case TrayHidePins: pins_.HideAll(); ResumeHotkeys(); break;
    case TrayRestorePins:
        pins_.RestoreAll();
        if (pins_.CanRestore()) Notify(L"部分贴图未能恢复，请稍后重试。");
        ResumeHotkeys();
        break;
    case TrayRestore: RestoreCapture(); break;
    case TrayDiscard:
        menuOpen_ = true;
        if (interrupted_ && MessageBoxW(window_, L"丢弃上次中断的截图及全部标注？此操作无法撤销。",
                                        L"Picolet · 丢弃编辑", MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2) == IDYES)
            DiscardInterrupted();
        menuOpen_ = false;
        if (operation_ != Operation::Exiting) ResumeHotkeys();
        break;
    case TrayGuide: Guide(false); break;
    case TraySettings: ShowSettings(); break;
    case TrayDirectory: OpenProgramDirectory(); break;
    case TrayPrivacy: ManagePrivacy(); break;
    case TrayRestartElevated:
    case TrayExit:
        if (ConfirmClosingPins()) {
            if (command == TrayRestartElevated) RestartElevated();
            else DestroyWindow(window_);
        } else if (operation_ != Operation::Exiting) ResumeHotkeys();
        break;
    default: ResumeHotkeys(); break;
    }
}

bool App::ConfirmClosingPins() noexcept {
    const auto count = pins_.Count();
    if (!count) return true;
    wchar_t question[180]{};
    std::swprintf(question, std::size(question), L"继续将关闭 %zu 张贴图，包括隐藏的贴图。请先保存需要的图片。仍要继续吗？", count);
    menuOpen_ = true;
    const int choice = MessageBoxW(window_, question, L"Picolet · 关闭贴图", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
    menuOpen_ = false;
    return choice == IDYES && !sessionLocked_ && operation_ == Operation::Idle;
}

void App::RestartElevated() noexcept {
    operation_ = Operation::Restarting;
    std::wstring executable;
    HRESULT result = CurrentExecutablePath(executable);
    if (SUCCEEDED(result)) {
        SHELLEXECUTEINFOW launch{};
        launch.cbSize = sizeof(launch);
        launch.fMask = SEE_MASK_NOASYNC | SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
        launch.hwnd = window_;
        launch.lpVerb = L"runas";
        launch.lpFile = executable.c_str();
        launch.lpParameters = kElevatedRestartArgument;
        launch.nShow = SW_SHOWNORMAL;
        // Windows 负责用户账户控制确认。只有新进程启动后才销毁当前托盘窗口并释放单实例句柄。
        SetLastError(ERROR_SUCCESS);
        result = ShellExecuteExW(&launch) ? S_OK : LastErrorResult();
        const KernelHandle process(launch.hProcess);
        if (SUCCEEDED(result) && process) {
            if (window_) DestroyWindow(window_);
            return;
        }
    }
    if (operation_ == Operation::Exiting) return;
    if (result != HRESULT_FROM_WIN32(ERROR_CANCELLED)) ShowError(window_, L"无法以管理员身份重新启动 Picolet。");
    if (operation_ == Operation::Exiting) return;
    operation_ = Operation::Idle;
    ResumeHotkeys();
}

void App::AlertHotkey() noexcept {
    wchar_t key[96]{}, message[256]{};
    FormatHotkey(hotkeys_.bindings()[ShortcutIndex(Shortcut::Capture)], key);
    std::swprintf(message, std::size(message), L"截图快捷键 %ls %ls。左键点击托盘图标仍可截图，点击此通知打开设置。",
                  key, hotkeyState_.error == ShortcutError::Occupied ? L"已被占用" : L"未能注册");
    Notify(message);
    settingsNotification_ = true;
}

void App::ResumeHotkeys() noexcept {
    const auto previous = hotkeyState_.error;
    hotkeyState_ = hotkeys_.Resume();
    if (hotkeyState_.error == ShortcutError::None) settingsNotification_ = false;
    else if (previous != hotkeyState_.error) AlertHotkey();
}

void App::Guide(bool first) noexcept {
    if (sessionLocked_ || menuOpen_ || operation_ != Operation::Idle) return;
    operation_ = Operation::EditingSettings;
    hotkeys_.Pause();
    const auto choice = ShowCaptureGuide(window_, hotkeys_.bindings(), hotkeyState_, first);
    if (operation_ == Operation::Exiting) return;
    operation_ = Operation::Idle;
    if (!sessionLocked_ && choice == GuideAction::Capture) RequestCapture();
    else if (!sessionLocked_ && choice == GuideAction::Settings) ShowSettings();
    else ResumeHotkeys();
}

void App::OpenProgramDirectory() noexcept {
    std::wstring path, directory;
    const bool located = SUCCEEDED(CurrentExecutablePath(path)) && SUCCEEDED(ProgramDirectory(path, directory));
    const DWORD attributes = located ? GetFileAttributesW(directory.c_str()) : INVALID_FILE_ATTRIBUTES;
    // 只把已经确认是目录的本进程父路径交给资源管理器，不拼接命令行，也不依赖当前工作目录。
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
        reinterpret_cast<INT_PTR>(ShellExecuteW(window_, L"open", directory.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
        Notify(L"无法打开当前程序目录，请确认文件夹仍然存在且可以访问。");
    if (operation_ == Operation::Idle) ResumeHotkeys();
}

void App::ShowSettings() noexcept {
    operation_ = Operation::EditingSettings;
    hotkeys_.Pause();
    if (ShowSettingsDialog(instance_, window_, hotkeys_) == -1) {
        ShowError(window_, L"无法打开设置。");
    }
    if (operation_ == Operation::Exiting) return;
    operation_ = Operation::Idle;
    ResumeHotkeys();
}

bool App::ExcludePins() noexcept {
    if (SUCCEEDED(pins_.Exclude(true)) && SUCCEEDED(DwmFlush()) && !pins_.HasVisible()) return true;
    pins_.Exclude(false);
    return false;
}

void App::ShowQuickOptions() noexcept {
    operation_ = Operation::EditingSettings;
    HRESULT status = E_OUTOFMEMORY;
    try {
        QuickSaveOptions options;
        // 无配置或配置已损坏时仍允许用户重新选择文件夹，保存之前不改写原值。
        ReadQuickSave(options);
        status = EditQuickSave(instance_, window_, options);
    } catch (...) {}
    if (operation_ == Operation::Exiting) return;
    if (FAILED(status) && !sessionLocked_) Notify(L"无法打开或保存快速保存设置，请稍后重试。");
    operation_ = Operation::Idle;
    ResumeHotkeys();
}

HRESULT App::SaveQuickImage(const Image& image, std::wstring& path) noexcept {
    try {
        QuickSaveOptions options;
        const auto loaded = ReadQuickSave(options);
        const auto attributes = loaded == S_OK ? GetFileAttributesW(options.directory.c_str()) : INVALID_FILE_ATTRIBUTES;
        if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
            // 首次使用、配置无效或原目录已移动时先确认实际去向，不擅自写入其他目录。
            const auto configured = EditQuickSave(instance_, ActiveEditor().window(), options);
            if (configured != S_OK) return configured;
        }
        if (operation_ != Operation::Output || sessionLocked_ || ActiveEditor().invalidated()) return S_FALSE;
        return QuickSavePng(ActiveEditor().window(), image, options, path);
    } catch (...) { return E_OUTOFMEMORY; }
}

bool App::EnsureSessionNotifications() noexcept {
    if (!sessionNotifications_)
        sessionNotifications_ = WTSRegisterSessionNotification(window_, NOTIFY_FOR_THIS_SESSION) != FALSE;
    return sessionNotifications_;
}

void App::DelayedCapture(unsigned seconds) noexcept {
    if (!EnsureSessionNotifications()) {
        Notify(L"暂时无法监听锁屏，已取消倒计时。仍可使用普通截图。");
        ResumeHotkeys();
        return;
    }
    operation_ = Operation::Countdown;
    const auto result = ShowCaptureCountdown(instance_, window_, seconds);
    if (operation_ == Operation::Exiting) return;
    operation_ = Operation::Idle;
    if (result == S_OK && !sessionLocked_) RequestCapture();
    else {
        if (FAILED(result) && !sessionLocked_) Notify(L"无法启动倒计时，本次没有截图。");
        ResumeHotkeys();
    }
}

void App::RequestCapture(bool excludePins, bool repeat) noexcept {
    if (operation_ != Operation::Idle || menuOpen_ || sessionLocked_) return;
    hotkeys_.Pause();
    EnsureSessionNotifications();
    operation_ = Operation::PendingCapture;
    // 托盘菜单先退出自身消息循环，下一条消息再取帧，避免把菜单截进去。
    if (!PostMessageW(window_, kCaptureRequest, excludePins, repeat)) EndCapture(L"无法启动截图，请重试。");
}

void App::StartCapture(bool excludePins, bool repeat) noexcept {
    if (!active_) active_.reset(new (std::nothrow) CaptureSession);
    if (!active_) { EndCapture(L"没有足够内存创建截图，请稍后重试。"); return; }
    POINT origin{};
    GetCursorPos(&origin);
    active_->excludePins = excludePins;
    // 排除状态维持到采集完成。否则从冻结画面转入长截图或录制时，贴图会突然重新进入画面。
    if (excludePins && !ExcludePins()) {
        EndCapture(L"无法确认贴图已隐藏，已停止本次截图。");
        return;
    }
    if (!excludePins) DwmFlush();
    if (operation_ != Operation::PendingCapture || sessionLocked_) return;
    const auto captured = CaptureDesktop(active_->frame);
    if (FAILED(captured)) {
        EndCapture(captured == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED)
            ? L"当前系统或显示设备无法采集 HDR 画面，请检查显示配置后重试。"
            : L"无法读取桌面画面，请重试。");
        return;
    }
    operation_ = Operation::Selecting;
    if (FAILED(active_->overlay.Open(instance_, window_, active_->frame, origin, hotkeys_.bindings(),
                                     ReadPreference(L"SnapWindow", 1) != 0))) {
        EndCapture(L"无法打开截图界面，请重试。");
    } else {
        active_->overlay.SetLastArea(lastArea_);
        if (repeat && !active_->overlay.ReuseLastArea())
            active_->overlay.Retry(L"上次区域已失效，请重新框选。");
    }
}

void App::InterruptCapture() noexcept {
    if (operation_ != Operation::Selecting || !active_) return;
    // 登录启动时远程桌面服务可能还没就绪。缺少锁屏通知或过期计时器时不保留后台截图。
    EnsureSessionNotifications();
    DiscardInterrupted();
    const auto expires = GetTickCount64() + kInterruptedLifetime;
    if (sessionLocked_ || !sessionNotifications_ || !SetTimer(window_, kInterruptedTimer, kInterruptedLifetime, nullptr)) {
        EndCapture();
        if (!sessionLocked_) Notify(L"无法监听锁屏或设置过期时间，本次中断的截图未保留。");
        return;
    }
    interruptDeadline_ = expires;
    active_->overlay.Suspend();
    const bool restoreFailed = active_->excludePins && FAILED(pins_.Exclude(false));
    interrupted_ = std::move(active_);
    operation_ = Operation::Idle;
    ResumeHotkeys();
    Notify(restoreFailed ? L"编辑已暂停，部分贴图未能自动显示。可从托盘恢复贴图，或在 5 分钟内恢复编辑。"
                         : L"编辑已暂停。5 分钟内可右键点击托盘图标，选择“恢复上次编辑”。");
}

void App::RestoreCapture() noexcept {
    if (operation_ != Operation::Idle || menuOpen_) return;
    ExpireInterrupted();
    if (!interrupted_ || sessionLocked_) {
        ResumeHotkeys();
        if (!sessionLocked_) Notify(L"上次中断的编辑已失效，请重新截图。");
        return;
    }
    if (interrupted_->excludePins && !ExcludePins()) {
        Notify(L"无法重新隐藏贴图，上次编辑仍保留，可稍后重试。");
        ResumeHotkeys();
        return;
    }
    if (operation_ != Operation::Idle || !interrupted_ || sessionLocked_) {
        pins_.Exclude(false);
        if (operation_ == Operation::Idle) ResumeHotkeys();
        return;
    }
    hotkeys_.Pause();
    KillTimer(window_, kInterruptedTimer);
    interruptDeadline_ = 0;
    active_ = std::move(interrupted_);
    operation_ = Operation::Selecting;
    active_->overlay.Resume(L"已恢复上次编辑，画面为中断前的截图。");
}

void App::DiscardInterrupted() noexcept {
    if (!interrupted_) return;
    KillTimer(window_, kInterruptedTimer);
    interruptDeadline_ = 0;
    interrupted_.reset();
}

void App::ExpireInterrupted() noexcept {
    // KillTimer 无法撤回已经排队的旧消息，因此再次核对当前会话的过期时刻。
    if (interrupted_ && GetTickCount64() >= interruptDeadline_) DiscardInterrupted();
}

void App::HandleSessionChange(WPARAM event) noexcept {
    switch (event) {
    case WTS_SESSION_UNLOCK:
    case WTS_SESSION_LOGON:
    case WTS_CONSOLE_CONNECT:
    case WTS_REMOTE_CONNECT:
        sessionLocked_ = false;
        return;
    case WTS_SESSION_LOCK:
    case WTS_SESSION_LOGOFF:
    case WTS_CONSOLE_DISCONNECT:
    case WTS_REMOTE_DISCONNECT:
        sessionLocked_ = true;
        break;
    default:
        return;
    }
    lastArea_ = {};
    CancelCaptureOptions();
    CancelSplitDialogs();
    ClosePrivacyDialog();
    history_.Clear();
    CancelPngExport();
    DiscardInterrupted();
    if (operation_ == Operation::Selecting || operation_ == Operation::EditingLong || operation_ == Operation::Output) {
        // 原生对话框有自己的消息循环，不能在嵌套回调中销毁仍在使用的编辑器。
        // Cancel 会使已排队的中断或输出请求失效，待对话框返回再由原调用者统一清理。
        ActiveEditor().Cancel();
    } else if (operation_ == Operation::PendingCapture || operation_ == Operation::Scrolling ||
               operation_ == Operation::RecordingGif) {
        EndCapture();
    }
}

void App::ManagePrivacy() noexcept {
    operation_ = Operation::EditingSettings;
    while (!sessionLocked_ && operation_ != Operation::Exiting) {
        GifStorage usage{};
        const bool available = SUCCEEDED(InspectGifStorage(usage));
        const auto choice = ShowPrivacy(instance_, window_, history_, usage, available);
        if (sessionLocked_ || operation_ == Operation::Exiting || choice.action == PrivacyAction::Close) break;
        if (choice.action == PrivacyAction::Toggle) {
            const bool enable = !history_.enabled();
            if (enable && !EnsureSessionNotifications())
                ShowError(window_, L"无法监听锁屏事件，本次无法开启历史。");
            else if (FAILED(WriteHistoryEnabled(enable)))
                ShowError(window_, L"无法保存历史开关，已保留原设置。");
            else history_.Enable(enable);
            continue;
        }
        if (choice.action == PrivacyAction::Clear) {
            history_.Clear();
            continue;
        }
        if (choice.action == PrivacyAction::ClearGif) {
            GifStorage remaining{};
            if (!available || FAILED(ClearGifStorage(remaining)))
                ShowError(window_, L"未能完成清理。请检查剪贴板和临时目录是否可用。");
            else if (remaining.count)
                Notify(L"已清理可移除的 GIF，其余文件仍由剪贴板引用、被占用或只读。");
            else Notify(L"GIF 临时文件已清理。");
            continue;
        }
        const auto* item = history_.Get(choice.index);
        if (!item) continue;
        // 保存会运行模态消息循环。先取得独立引用，锁屏清空列表时由取消机制停止编码，
        // 操作返回后再释放最后的只读像素，之后不能重新加入历史。
        const auto image = item->image;
        HRESULT result = E_INVALIDARG;
        if (choice.action == PrivacyAction::Copy) result = CopyImageToClipboard(window_, *image);
        else if (choice.action == PrivacyAction::Save) result = SavePngWithDialog(window_, *image);
        else if (choice.action == PrivacyAction::Pin) {
            Image copy;
            result = CopyImageRect(*image, {0, 0, image->width(), image->height()}, copy);
            if (result == S_OK) result = pins_.Open(instance_, window_, std::move(copy), item->anchor);
        }
        if (sessionLocked_ || operation_ == Operation::Exiting) break;
        if (result == S_OK) {
            if (choice.action == PrivacyAction::Copy) Notify(L"已复制历史截图。");
            break;
        }
        if (FAILED(result)) ShowError(window_, L"输出未成功，历史记录仍保留，可以重试。");
    }
    if (operation_ != Operation::Exiting) {
        operation_ = Operation::Idle;
        ResumeHotkeys();
    }
}

void App::EditPin(const Image* image, HWND pin) noexcept {
    if (!pins_.Owns(image, pin) || sessionLocked_ || operation_ == Operation::Exiting) return;
    if (operation_ != Operation::Idle || menuOpen_) {
        Notify(L"请先完成当前操作，再重新编辑贴图。");
        return;
    }
    RECT location{};
    if (!GetWindowRect(pin, &location)) return;
    DesktopFrame copy;
    copy.bounds = {0, 0, image->width(), image->height()};
    if (CopyImageRect(*image, copy.bounds, copy.image) != S_OK) {
        Notify(L"内存不足，原贴图已保留。");
        return;
    }
    hotkeys_.Pause();
    longFrame_ = std::move(copy);
    longAnchor_ = location;
    longEditing_ = true;
    operation_ = Operation::EditingLong;
    editingPin_ = pin;
    ShowWindow(pin, SW_HIDE);
    if (FAILED(longEditor_.OpenEditor(instance_, window_, longFrame_, location, hotkeys_.bindings(), {}))) {
        EndCapture(L"无法打开编辑器，原贴图已保留。");
        return;
    }
    SetWindowTextW(longEditor_.window(), L"Picolet · 编辑贴图副本");
}

void App::HandleOverlayAction(OverlayAction action) noexcept {
    auto& editor = ActiveEditor();
    if (action == OverlayAction::Cancel || editor.invalidated()) {
        EndCapture();
        return;
    }
    if (action == OverlayAction::Interrupt) { if (!longEditing_) InterruptCapture(); return; }
    if (action == OverlayAction::LongCapture) { if (!longEditing_) StartLongCapture(); return; }
    if (action == OverlayAction::RecordGif) {
        if (!longEditing_) StartGifRecording();
        return;
    }
    operation_ = Operation::Output;
    editor.BeginOutput();
    // 合成完整尺寸的图像后再交给桌面输出接口。用户取消保存或输出失败时，
    // 只要当前会话仍有效，就恢复编辑并保留选区和标注，方便重试。
    Image image;
    const auto composed = editor.Render(image);
    if (FAILED(composed)) {
        operation_ = longEditing_ ? Operation::EditingLong : Operation::Selecting;
        editor.Retry(L"无法生成图片，请重试。");
        return;
    }
    HRESULT status = E_UNEXPECTED;
    Image pinHistory;
    std::wstring savedPath;
    std::size_t segments = 0;
    HRESULT retained = S_OK;
    const wchar_t* error = L"无法输出截图，请重试。";
    switch (action) {
    case OverlayAction::Copy:
        status = CopyImageToClipboard(editor.window(), image);
        error = L"无法复制图片，请稍后重试。";
        break;
    case OverlayAction::Save:
    case OverlayAction::SaveAndCopy:
        // 保存对话框取消时返回 S_FALSE。已写入文件后只在同一份图上重试复制。
        status = action == OverlayAction::SaveAndCopy ? SaveAndCopy(editor.window(), image)
                                                       : SavePngWithDialog(editor.window(), image);
        error = L"保存失败，请检查保存位置后重试。";
        break;
    case OverlayAction::QuickSave:
        status = SaveQuickImage(image, savedPath);
        error = L"快速保存失败，请检查目录权限和空间，或选“另存为 PNG”。";
        break;
    case OverlayAction::Split: {
        // 分割线、局部预览及编码统一复用已经裁剪和合成的图片。任何对话框返回后均再次检查会话。
        if (!longEditing_) break;
        std::vector<int> cuts;
        std::wstring directory;
        int overlap = 0;
        status = PlanSplit(instance_, editor.window(), image, cuts, overlap);
        if (status == S_OK && operation_ == Operation::Output && !editor.invalidated())
            status = ChooseOutputDirectory(editor.window(), L"选择分段 PNG 的保存文件夹", directory);
        if (status == S_OK && operation_ == Operation::Output && !editor.invalidated())
            status = SavePartsWithProgress(editor.window(), directory.c_str(), image, cuts, overlap, segments);
        error = L"分段导出失败，请检查文件夹和可用空间。";
        break;
    }
    case OverlayAction::Pin:
        retained = history_.PreparePin(image, pinHistory);
        status = pins_.Open(instance_, window_, std::move(image), longEditing_ ? longAnchor_ : editor.selection());
        error = L"无法打开贴图，请重试。";
        break;
    default:
        break;
    }
    if (operation_ == Operation::Exiting) return;
    if (segments && !sessionLocked_ && !editor.invalidated()) {
        wchar_t text[128]{};
        std::swprintf(text, std::size(text), status == S_OK ? L"已按顺序导出 %zu 张 PNG。" :
                      L"分段导出未完成，已保留前 %zu 张 PNG。可以重新导出，不会覆盖已有文件。", segments);
        Notify(text);
    }
    if (status == S_OK && !sessionLocked_ && !editor.invalidated()) {
        if (action == OverlayAction::QuickSave) {
            wchar_t text[256] = L"已快速保存到 ";
            const auto offset = std::wcslen(text);
            lstrcpynW(text + offset, savedPath.c_str(), static_cast<int>(std::size(text) - offset));
            Notify(text);
        }
        const auto area = longEditing_ ? longAnchor_ : editor.selection();
        if (sessionNotifications_ && !editingPin_ && (!longEditing_ || longAreaValid_)) lastArea_ = area;
        if (history_.enabled() && retained == S_OK)
            retained = history_.Remember(std::move(action == OverlayAction::Pin ? pinHistory : image), area);
        if (FAILED(retained))
            Notify(retained == HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE) ? L"输出成功。单张图片超过 128 MiB，未加入历史。"
                                                                      : L"输出成功。内存不足，未加入历史。");
    }
    if (status == S_OK || editor.invalidated()) {
        EndCapture();
    } else {
        operation_ = longEditing_ ? Operation::EditingLong : Operation::Selecting;
        editor.Retry(FAILED(status) ? error : nullptr);
    }
}

void App::StartLongCapture() noexcept {
    Image seed, annotated;
    if (FAILED(active_->overlay.CaptureSeed(seed)) || FAILED(active_->overlay.Render(annotated))) {
        active_->overlay.Retry(L"无法准备长截图，请重试。");
        return;
    }
    longAnchor_ = active_->overlay.selection();
    longAreaValid_ = true;
    operation_ = Operation::Scrolling;
    active_->overlay.Suspend();
    DwmFlush();
    const auto hr = scrolling_.Open(instance_, window_, longAnchor_, seed, std::move(annotated),
                                    hotkeys_.bindings()[ShortcutIndex(Shortcut::Cancel)], active_->frame.FindDisplay(longAnchor_));
    if (FAILED(hr)) {
        scrolling_.Close();
        operation_ = Operation::Selecting;
        active_->overlay.Resume(L"长截图需至少 32×64 像素，并完整位于同一显示器的同一窗口中；请调整范围后重试。");
    }
}

void App::HandleScrollAction(ScrollAction action) noexcept {
    if (action == ScrollAction::Cancel) {
        scrolling_.Close();
        operation_ = Operation::Selecting;
        active_->overlay.Resume();
        return;
    }
    // 拼接结果同时携带首帧到长图的坐标映射，应用用它迁移普通截图的标注历史。
    // 原遮罩和采集会话都等到长图窗口打开成功后再关闭，前面的任一步失败都可重试。
    DesktopFrame document;
    SeedPlacement placement;
    auto hr = scrolling_.Finish(document.image, placement);
    if (FAILED(hr)) { scrolling_.Retry(L"无法合成长图，已截内容已保留，请重试。"); return; }
    document.bounds = {0, 0, document.image.width(), document.image.height()};
    AnnotationHistory history;
    hr = active_->overlay.MapHistory(placement, document, history);
    if (FAILED(hr)) { scrolling_.Retry(L"无法迁移标注，已截内容已保留，请重试。"); return; }
    longFrame_ = std::move(document);
    hr = longEditor_.OpenEditor(instance_, window_, longFrame_, longAnchor_, hotkeys_.bindings(),
                                std::move(history), scrolling_.partial());
    if (FAILED(hr)) {
        longEditor_.Close();
        longFrame_ = {};
        scrolling_.Retry(L"无法打开长图编辑窗口，请重试。");
        return;
    }
    scrolling_.Close();
    if (active_->excludePins && FAILED(pins_.Exclude(false))) Notify(L"部分贴图未能自动显示，可从托盘恢复。");
    active_->Close();
    longEditing_ = true;
    operation_ = Operation::EditingLong;
}

void App::StartGifRecording() noexcept {
    const RECT area = active_->overlay.selection();
    const auto* display = active_->frame.FindDisplay(area);
    if (!display) {
        active_->overlay.Retry(L"GIF 录制范围须完整位于同一显示器内，请重新框选。");
        return;
    }
    const auto seed = *display;
    const bool preview = active_->overlay.HasAnnotations();
    std::vector<RECT> masks;
    if (preview) {
        // 此时主窗口暂时失焦，不应把它当作用户放弃截图。
        active_->overlay.BeginOutput();
        const HRESULT prepared = active_->overlay.GifMasks(masks);
        const bool accepted = SUCCEEDED(prepared) && ConfirmGif(active_->overlay.window(), masks);
        if (operation_ == Operation::Exiting) return;
        if (active_->overlay.invalidated()) { EndCapture(); return; }
        if (!accepted) {
            active_->overlay.Retry(FAILED(prepared) ? L"无法建立遮挡，已停止录制。" : nullptr);
            return;
        }
    }
    operation_ = Operation::RecordingGif;
    active_->overlay.Suspend();
    const HRESULT flushed = DwmFlush();
    if (operation_ != Operation::RecordingGif) return;
    const HRESULT opened = FAILED(flushed) ? flushed : gifRecording_.Open(instance_, window_, area, seed, preview, masks, ReadGifOptions());
    if (operation_ != Operation::RecordingGif) {
        gifRecording_.Close();
        return;
    }
    if (opened == S_FALSE) {
        StopGifForDisplayChange();
        return;
    }
    if (opened == S_OK && SetTimer(window_, kGifRecordingTimer, 100, nullptr)) return;

    gifRecording_.Close();
    operation_ = Operation::Selecting;
    active_->overlay.Resume(L"无法启动 GIF 录制，请重试。");
}

void App::UpdateGifRecording() noexcept {
    const auto result = gifRecording_.Tick();
    // 另存窗口可能嵌套处理锁屏或显示器切换。旧会话已关闭时丢弃本次返回值。
    if (operation_ != Operation::RecordingGif || result == GifRecordingResult::Pending) return;
    if (result == GifRecordingResult::DisplayChanged) {
        StopGifForDisplayChange();
        return;
    }
    if (result == GifRecordingResult::Copied || result == GifRecordingResult::Saved) {
        if (sessionNotifications_) lastArea_ = active_->overlay.selection();
        const bool copied = result == GifRecordingResult::Copied;
        wchar_t message[220]{};
        std::swprintf(message, std::size(message), L"%ls    %ls", copied ? L"GIF 已复制" : L"GIF 已保存",
                      gifRecording_.Summary());
        EndCapture();
        Notify(message);
        if (copied) CleanupGifClipboardFiles();
        return;
    }
    KillTimer(window_, kGifRecordingTimer);
    gifRecording_.Close();
    operation_ = Operation::Selecting;
    active_->overlay.Resume(result == GifRecordingResult::Failed ? L"GIF 录制失败，请重试。" : nullptr);
}

void App::StopGifForDisplayChange() noexcept {
    operation_ = Operation::Output;
    EndCapture();
    Notify(L"显示配置已变化，GIF 录制已结束，请重新框选。");
}

void App::EndCapture(const wchar_t* error) noexcept {
    KillTimer(window_, kGifRecordingTimer);
    gifRecording_.Close();
    if (active_) active_->Close();
    if (FAILED(pins_.Exclude(false))) Notify(L"部分贴图未能自动显示，可从托盘选择“恢复贴图并取消穿透”。");
    longEditor_.Close();
    scrolling_.Close();
    longFrame_ = {};
    longEditing_ = false;
    if (editingPin_) {
        if (GetWindowThreadProcessId(editingPin_, nullptr) == GetCurrentThreadId())
            ShowWindow(editingPin_, SW_SHOWNOACTIVATE);
        editingPin_ = nullptr;
    }
    if (error) ShowError(window_, error);
    if (operation_ == Operation::Exiting) return;
    operation_ = Operation::Idle;
    ResumeHotkeys();
}

}  // namespace
}  // namespace picolet

// Unicode 图形程序入口。互斥体保持到进程退出，所有 COM 接口都在反初始化前释放。
int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR commandLine, int) {
    using namespace picolet;
    const bool autostart = IsAutostartCommandLine(GetCommandLineW());
    const bool elevated = IsProcessElevated();
    const bool restart = elevated && commandLine && std::wstring_view(commandLine) == kElevatedRestartArgument;
    KernelHandle instanceLock;
    const auto locked = AcquireInstanceLock(kInstanceName, restart, instanceLock);
    if (locked == S_FALSE) {
        if (!autostart) MessageBoxW(nullptr, L"Picolet 已在系统托盘运行。", kTitle, MB_OK | MB_ICONINFORMATION);
        return 0;
    }
    if (FAILED(locked)) {
        ShowError(nullptr, locked == HRESULT_FROM_WIN32(ERROR_TIMEOUT)
            ? L"等待原有 Picolet 退出超时，请从托盘退出原实例后重试。"
            : L"无法启动 Picolet。");
        return 1;
    }
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(initialized)) {
        ShowError(nullptr, L"无法初始化截图工具所需的系统组件。");
        return 1;
    }
    const Gdiplus::GdiplusStartupInput graphicsInput;
    ULONG_PTR graphicsToken = 0;
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES | ICC_BAR_CLASSES};
    if (!InitCommonControlsEx(&controls) ||
        Gdiplus::GdiplusStartup(&graphicsToken, &graphicsInput, nullptr) != Gdiplus::Ok) {
        ShowError(nullptr, L"无法初始化截图工具栏所需的系统组件。");
        CoUninitialize();
        return 1;
    }
    int result = 1;
    {
        App app(instance, autostart, elevated);
        if (app.Initialize()) result = app.Run();
        else if (!autostart) ShowError(nullptr, L"无法创建系统托盘入口。请确认 Windows 任务栏已启动。");
    }
    Gdiplus::GdiplusShutdown(graphicsToken);
    CoUninitialize();
    return result;
}
