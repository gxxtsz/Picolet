#include <picolet/capture/capture_edit.h>
#include <picolet/capture/image.h>
#include <picolet/capture/scroll_stitcher.h>
#include <picolet/desktop/export.h>
#include <picolet/desktop/gif_clipboard.h>
#include <picolet/desktop/gif_recording.h>
#include <picolet/desktop/hotkeys.h>
#include <picolet/desktop/long_capture.h>
#include <picolet/desktop/overlay.h>
#include <picolet/desktop/pins.h>
#include <picolet/desktop/shortcut_dialog.h>
#include <picolet/desktop/startup.h>
#include <picolet/resources/resources.h>
#include <picolet/win32.h>

#include <commctrl.h>
#include <dwmapi.h>
#include <objbase.h>
#include <gdiplus.h>
#include <shellapi.h>
#include <windowsx.h>

#include <cwchar>
#include <vector>

namespace picolet {
namespace {

constexpr wchar_t kTitle[] = L"Picolet";
constexpr wchar_t kControllerClass[] = L"Picolet.Tray";
constexpr wchar_t kInstanceName[] = L"Local\\Picolet.Screenshot.Instance";
constexpr wchar_t kElevatedRestartArgument[] = L"--elevated-restart";
constexpr UINT kTrayIcon = 1;
constexpr UINT kTrayMessage = WM_APP + 1;
constexpr UINT kCaptureRequest = WM_APP + 4;
constexpr UINT_PTR kGifRecordingTimer = 0x5047;
enum TrayCommand : UINT { TrayCapture = 2001, TraySettings, TrayExit, TrayRestartElevated };
enum class Operation { Idle, PendingCapture, Selecting, Scrolling, RecordingGif, EditingLong, EditingSettings, Output, Restarting, Exiting };

void ShowError(HWND owner, const wchar_t* message) noexcept {
    MessageBoxW(owner, message, kTitle, MB_OK | MB_ICONERROR);
}

// 只在带标注的截图进入录制前调用。关闭、回车、弹窗失败都回到编辑器。
// 有可转换区域时必须主动选择是否应用，绝不默默丢弃遮挡。
bool ConfirmGif(HWND owner, std::vector<RECT>& masks) noexcept {
    constexpr int protect = 110, unprotected = 111;
    const TASKDIALOG_BUTTON actions[]{
        {IDCANCEL, L"返回检查标注"},
        {protect, L"把马赛克和实心矩形转为固定黑色遮挡并录制"},
        {unprotected, L"录制原始桌面，不保留遮挡"}
    };
    TASKDIALOGCONFIG dialog{};
    dialog.cbSize = sizeof(dialog);
    dialog.hwndParent = owner;
    dialog.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_USE_COMMAND_LINKS | TDF_POSITION_RELATIVE_TO_WINDOW;
    dialog.pszWindowTitle = L"Picolet · 录制 GIF";
    dialog.pszMainInstruction = L"录制实时桌面，截图标注不会自动保留";
    dialog.pszContent = masks.empty()
        ? L"请确认没有敏感内容。需要保护的区域可先用马赛克或实心矩形框出。录制结束后会先预览。"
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
    void ShowTrayMenu(POINT anchor) noexcept;
    void ShowSettings() noexcept;
    // 由用户从托盘触发。系统确认并启动新进程后退出当前实例，取消或失败时恢复托盘操作和快捷键。
    void RestartElevated() noexcept;

    void RequestCapture() noexcept;
    void StartCapture() noexcept;
    void HandleOverlayAction(OverlayAction action) noexcept;
    // 长截图保留原遮罩直到新编辑器成功打开；取消或创建失败均可恢复原截图。
    void StartLongCapture() noexcept;
    void HandleScrollAction(ScrollAction action) noexcept;
    // 保留原截图供取消或失败时恢复，成功复制或显示配置失效时结束整个截图会话。
    void StartGifRecording() noexcept;
    void UpdateGifRecording() noexcept;
    void StopGifForDisplayChange() noexcept;
    SelectionOverlay& ActiveEditor() noexcept { return longEditing_ ? longEditor_ : overlay_; }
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
    TrayStartupRetry trayRetry_;
    bool menuOpen_ = false;
    Operation operation_ = Operation::Idle;
    Hotkeys hotkeys_;
    DesktopFrame frame_;
    SelectionOverlay overlay_;
    SelectionOverlay longEditor_;
    LongCaptureSession scrolling_;
    GifRecordingSession gifRecording_;
    DesktopFrame longFrame_;
    RECT longAnchor_{};
    bool longEditing_ = false;
    PinWindows pins_;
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
    case kCaptureRequest:
        if (operation_ == Operation::PendingCapture) StartCapture();
        return 0;
    case kOverlayAction:
        if ((operation_ == Operation::Selecting || operation_ == Operation::EditingLong) &&
            reinterpret_cast<HWND>(lparam) == ActiveEditor().window()) HandleOverlayAction(static_cast<OverlayAction>(wparam));
        return 0;
    case kScrollAction:
        if (operation_ == Operation::Scrolling && reinterpret_cast<HWND>(lparam) == scrolling_.window())
            HandleScrollAction(static_cast<ScrollAction>(wparam));
        return 0;
    case WM_DISPLAYCHANGE:
        if (operation_ == Operation::Scrolling) scrolling_.StopForDisplayChange();
        else if (operation_ == Operation::RecordingGif) StopGifForDisplayChange();
        else if (!longEditing_ && (operation_ == Operation::Selecting || operation_ == Operation::Output)) overlay_.Cancel();
        return 0;
    case WM_ENDSESSION:
        if (wparam) DestroyWindow(window_);
        return 0;
    case WM_DESTROY:
        operation_ = Operation::Exiting;
        trayRetry_.Stop();
        hotkeys_.Stop();
        KillTimer(window_, kGifRecordingTimer);
        gifRecording_.Close();
        overlay_.Close();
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
    lstrcpynW(data.szTip, elevated_ ? L"Picolet 截图工具（管理员）" : L"Picolet 截图工具",
              static_cast<int>(std::size(data.szTip)));
    trayAdded_ = Shell_NotifyIconW(NIM_ADD, &data) != FALSE;
    if (trayAdded_) {
        trayRetry_.Stop();
        data.uVersion = NOTIFYICON_VERSION_4;
        trayVersion4_ = Shell_NotifyIconW(NIM_SETVERSION, &data) != FALSE;
        // 重试成功及 Explorer 重建均走此处，但快捷键配置只加载一次。
        if (!hotkeysStarted_) { hotkeys_.Start(window_); hotkeysStarted_ = true; }
    }
    return trayAdded_;
}

void App::Notify(const wchar_t* message) noexcept {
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
    if (operation_ != Operation::Idle || menuOpen_) return;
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
    AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu.get(), MF_STRING, TraySettings, L"设置…");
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
    switch (command) {
    case TrayCapture: RequestCapture(); break;
    case TraySettings: ShowSettings(); break;
    case TrayRestartElevated: RestartElevated(); break;
    case TrayExit: DestroyWindow(window_); break;
    default: hotkeys_.Resume(); break;
    }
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
    hotkeys_.Resume();
}

void App::ShowSettings() noexcept {
    operation_ = Operation::EditingSettings;
    hotkeys_.Pause();
    if (ShowSettingsDialog(instance_, window_, hotkeys_) == -1) {
        ShowError(window_, L"无法打开设置。");
    }
    if (operation_ == Operation::Exiting) return;
    operation_ = Operation::Idle;
    hotkeys_.Resume();
}

void App::RequestCapture() noexcept {
    if (operation_ != Operation::Idle || menuOpen_) return;
    hotkeys_.Pause();
    operation_ = Operation::PendingCapture;
    // 托盘菜单先退出自身消息循环，下一条消息再取帧，避免把菜单截进去。
    if (!PostMessageW(window_, kCaptureRequest, 0, 0)) EndCapture(L"无法启动截图，请重试。");
}

void App::StartCapture() noexcept {
    POINT origin{};
    GetCursorPos(&origin);
    // 已有贴图和其他桌面窗口一起取帧；任何新遮罩都在抓取完成后创建。
    DwmFlush();
    const auto captured = CaptureDesktop(frame_);
    if (FAILED(captured)) {
        EndCapture(captured == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED)
            ? L"当前系统或显示设备无法采集 HDR 画面，请检查显示配置后重试。"
            : L"无法读取桌面画面，请重试。");
        return;
    }
    operation_ = Operation::Selecting;
    if (FAILED(overlay_.Open(instance_, window_, frame_, origin, hotkeys_.bindings()))) {
        EndCapture(L"无法打开截图界面，请重试。");
    }
}

void App::HandleOverlayAction(OverlayAction action) noexcept {
    if (action == OverlayAction::LongCapture) { if (!longEditing_) StartLongCapture(); return; }
    auto& editor = ActiveEditor();
    if (action == OverlayAction::Cancel || editor.invalidated()) {
        EndCapture();
        return;
    }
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
    const wchar_t* error = L"无法输出截图，请重试。";
    switch (action) {
    case OverlayAction::Copy:
        status = CopyImageToClipboard(editor.window(), image);
        error = L"无法复制图片，请稍后重试。";
        break;
    case OverlayAction::Save:
        status = SavePngWithDialog(editor.window(), image);
        error = L"保存失败，请检查保存位置后重试。";
        break;
    case OverlayAction::Pin:
        status = pins_.Open(instance_, window_, std::move(image), longEditing_ ? longAnchor_ : editor.selection());
        error = L"无法打开贴图，请重试。";
        break;
    default:
        break;
    }
    if (operation_ == Operation::Exiting) return;
    if (status == S_OK || editor.invalidated()) {
        EndCapture();
    } else {
        operation_ = longEditing_ ? Operation::EditingLong : Operation::Selecting;
        editor.Retry(FAILED(status) ? error : nullptr);
    }
}

void App::StartLongCapture() noexcept {
    Image seed, annotated;
    if (FAILED(overlay_.CaptureSeed(seed)) || FAILED(overlay_.Render(annotated))) {
        overlay_.Retry(L"无法准备长截图，请重试。");
        return;
    }
    longAnchor_ = overlay_.selection();
    operation_ = Operation::Scrolling;
    overlay_.Suspend();
    DwmFlush();
    const auto hr = scrolling_.Open(instance_, window_, longAnchor_, seed, std::move(annotated),
                                    hotkeys_.bindings()[ShortcutIndex(Shortcut::Cancel)], frame_.FindDisplay(longAnchor_));
    if (FAILED(hr)) {
        scrolling_.Close();
        operation_ = Operation::Selecting;
        overlay_.Resume(L"长截图需至少 32×64 像素，并完整位于同一显示器的同一窗口中；请调整范围后重试。");
    }
}

void App::HandleScrollAction(ScrollAction action) noexcept {
    if (action == ScrollAction::Cancel) {
        scrolling_.Close();
        operation_ = Operation::Selecting;
        overlay_.Resume();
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
    hr = overlay_.MapHistory(placement, document, history);
    if (FAILED(hr)) { scrolling_.Retry(L"无法迁移标注，已截内容已保留，请重试。"); return; }
    longFrame_ = std::move(document);
    hr = longEditor_.OpenEditor(instance_, window_, longFrame_, longAnchor_, hotkeys_.bindings(), std::move(history));
    if (FAILED(hr)) {
        longEditor_.Close();
        longFrame_ = {};
        scrolling_.Retry(L"无法打开长图编辑窗口，请重试。");
        return;
    }
    scrolling_.Close();
    overlay_.Close();
    frame_ = {};
    longEditing_ = true;
    operation_ = Operation::EditingLong;
}

void App::StartGifRecording() noexcept {
    const RECT area = overlay_.selection();
    const auto* display = frame_.FindDisplay(area);
    if (!display) {
        overlay_.Retry(L"GIF 录制范围须完整位于同一显示器内，请重新框选。");
        return;
    }
    const auto seed = *display;
    const bool preview = overlay_.HasAnnotations();
    std::vector<RECT> masks;
    if (preview) {
        // 此时主窗口暂时失焦，不应把它当作用户放弃截图。
        overlay_.BeginOutput();
        const HRESULT prepared = overlay_.GifMasks(masks);
        const bool accepted = SUCCEEDED(prepared) && ConfirmGif(overlay_.window(), masks);
        if (operation_ == Operation::Exiting) return;
        if (overlay_.invalidated()) { EndCapture(); return; }
        if (!accepted) {
            overlay_.Retry(FAILED(prepared) ? L"无法建立遮挡，已停止录制。" : nullptr);
            return;
        }
    }
    operation_ = Operation::RecordingGif;
    overlay_.Suspend();
    const HRESULT flushed = DwmFlush();
    if (operation_ != Operation::RecordingGif) return;
    const HRESULT opened = FAILED(flushed) ? flushed : gifRecording_.Open(instance_, window_, area, seed, preview, masks);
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
    overlay_.Resume(L"无法启动 GIF 录制，请重试。");
}

void App::UpdateGifRecording() noexcept {
    const auto result = gifRecording_.Tick();
    if (result == GifRecordingResult::Pending) return;
    if (result == GifRecordingResult::DisplayChanged) {
        StopGifForDisplayChange();
        return;
    }
    if (result == GifRecordingResult::Copied) {
        EndCapture();
        Notify(L"GIF 已复制");
        CleanupGifClipboardFiles();
        return;
    }
    KillTimer(window_, kGifRecordingTimer);
    gifRecording_.Close();
    operation_ = Operation::Selecting;
    overlay_.Resume(result == GifRecordingResult::Failed ? L"GIF 录制失败，请重试。" : nullptr);
}

void App::StopGifForDisplayChange() noexcept {
    operation_ = Operation::Output;
    EndCapture();
    Notify(L"显示配置已变化，GIF 录制已结束，请重新框选。");
}

void App::EndCapture(const wchar_t* error) noexcept {
    KillTimer(window_, kGifRecordingTimer);
    gifRecording_.Close();
    overlay_.Close();
    longEditor_.Close();
    scrolling_.Close();
    frame_ = {};
    longFrame_ = {};
    longEditing_ = false;
    if (error) ShowError(window_, error);
    if (operation_ == Operation::Exiting) return;
    operation_ = Operation::Idle;
    hotkeys_.Resume();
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
