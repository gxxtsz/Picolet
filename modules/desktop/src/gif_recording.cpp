#include <picolet/desktop/gif_recording.h>

#include <picolet/capture/gif.h>
#include <picolet/desktop/gif_clipboard.h>
#include <picolet/win32.h>

#include <dwmapi.h>
#include <objbase.h>
#include <shellscalingapi.h>
#include <wincodec.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cwchar>
#include <iterator>
#include <limits>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

namespace picolet {
namespace {

using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;
using namespace std::chrono_literals;

constexpr wchar_t kPanelClass[] = L"Picolet.GifRecording";
constexpr UINT kPrepareFrame = WM_APP + 25;
constexpr UINT kRestorePanel = WM_APP + 26;
constexpr auto kFramePeriod = 100ms;
constexpr auto kDisplayCheckPeriod = 250ms;
constexpr auto kDurationLimit = 30s;
constexpr std::uint64_t kSizeThreshold = 32ull * 1024 * 1024;
constexpr int kClipboardAttempts = 5;
enum Control : int { FinishRecording = 6101, CancelRecording, PreviewTimer, PausePreview, StepPreview };
std::atomic<WPARAM> nextSession{0};

UINT MonitorDpi(HMONITOR monitor) noexcept {
    UINT x = 0, y = 0;
    return SUCCEEDED(GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &x, &y)) && x ? x : USER_DEFAULT_SCREEN_DPI;
}

RECT PanelBounds(const RECT& area, const RECT& work, UINT dpi) noexcept {
    const LONG width = std::min<LONG>(Dip(282, dpi), work.right - work.left);
    const LONG height = std::min<LONG>(Dip(76, dpi), work.bottom - work.top);
    const LONG gap = Dip(8, dpi);
    const LONG x = std::clamp(area.left, work.left, work.right - width);
    const LONG y = std::clamp(area.top, work.top, work.bottom - height);
    const POINT positions[]{{x, area.bottom + gap}, {x, area.top - gap - height},
                            {area.right + gap, y}, {area.left - gap - width, y}};
    for (const auto& position : positions) {
        const RECT bounds{position.x, position.y, position.x + width, position.y + height};
        if (bounds.left >= work.left && bounds.top >= work.top && bounds.right <= work.right &&
            bounds.bottom <= work.bottom) return bounds;
    }
    const LONG right = std::max(work.left + width, work.right - gap);
    const LONG bottom = std::max(work.top + height, work.bottom - gap);
    return {right - width, bottom - height, right, bottom};
}

struct OtherMonitor {
    HMONITOR excluded;
    HMONITOR found = nullptr;
    RECT work{};
};

BOOL CALLBACK FindOtherMonitor(HMONITOR monitor, HDC, LPRECT, LPARAM data) noexcept {
    auto& search = *reinterpret_cast<OtherMonitor*>(data);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (monitor == search.excluded || !GetMonitorInfoW(monitor, &info) || IsRectEmpty(&info.rcWork)) return TRUE;
    search.found = monitor;
    search.work = info.rcWork;
    return FALSE;
}

bool ExcludePanel(HWND panel) noexcept {
    // Windows 10 2004 之前即使返回成功，也可能以黑块代替浮窗，需改用隐藏后取帧。
    OSVERSIONINFOEXW version{};
    version.dwOSVersionInfoSize = sizeof(version);
    version.dwBuildNumber = 19041;
    const DWORDLONG mask = VerSetConditionMask(0, VER_BUILDNUMBER, VER_GREATER_EQUAL);
    constexpr DWORD excludeFromCapture = 0x00000011;
    return VerifyVersionInfoW(&version, VER_BUILDNUMBER, mask) && SetWindowDisplayAffinity(panel, excludeFromCapture);
}

UINT FrameDelay(TimePoint start, TimePoint frame, TimePoint next) noexcept {
    using Centiseconds = std::chrono::duration<int, std::centi>;
    // 从同一时间原点取整，避免逐帧取整导致总时长偏移。
    const auto ticks = std::chrono::round<Centiseconds>(next - start) - std::chrono::round<Centiseconds>(frame - start);
    return static_cast<UINT>(std::max(1, ticks.count()));
}

// 仅解码本程序生成的整幅 GIF 帧。流借用会话的编码字节，检查的内容与最后交给剪贴板的字节一致。
// 一次只保留当前帧，避免长时间或高分辨率录制在预览时展开成数百张完整位图。
class GifPreview {
public:
    HRESULT Open(std::vector<std::uint8_t>& bytes) noexcept {
        if (bytes.empty() || bytes.size() > MAXDWORD) return E_INVALIDARG;
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(factory_.put()));
        if (FAILED(hr)) return hr;
        hr = factory_->CreateStream(stream_.put());
        if (FAILED(hr)) return hr;
        hr = stream_->InitializeFromMemory(bytes.data(), static_cast<DWORD>(bytes.size()));
        if (FAILED(hr)) return hr;
        hr = factory_->CreateDecoderFromStream(stream_.get(), nullptr, WICDecodeMetadataCacheOnDemand, decoder_.put());
        if (FAILED(hr)) return hr;
        GUID container{};
        hr = decoder_->GetContainerFormat(&container);
        if (FAILED(hr) || !IsEqualGUID(container, GUID_ContainerFormatGif)) return WINCODEC_ERR_BADIMAGE;
        hr = decoder_->GetFrameCount(&count);
        if (FAILED(hr) || !count) return WINCODEC_ERR_BADIMAGE;
        return Read(0);
    }

    HRESULT Next() noexcept { return Read((index_ + 1) % count); }
    Image image;
    UINT count = 0, delay = 0;

private:
    HRESULT Read(UINT index) noexcept {
        ComPtr<IWICBitmapFrameDecode> frame;
        HRESULT hr = decoder_->GetFrame(index, frame.put());
        if (FAILED(hr)) return hr;
        UINT width = 0, height = 0;
        hr = frame->GetSize(&width, &height);
        if (FAILED(hr) || !width || !height || width > MAXWORD || height > MAXWORD) return WINCODEC_ERR_BADIMAGE;
        if (image.empty()) {
            hr = image.Resize(static_cast<int>(width), static_cast<int>(height));
            if (FAILED(hr)) return hr;
        } else if (width != static_cast<UINT>(image.width()) || height != static_cast<UINT>(image.height())) {
            return WINCODEC_ERR_BADIMAGE;
        }
        ComPtr<IWICMetadataQueryReader> metadata;
        hr = frame->GetMetadataQueryReader(metadata.put());
        if (FAILED(hr)) return hr;
        PROPVARIANT value{};
        hr = metadata->GetMetadataByName(L"/grctlext/Delay", &value);
        // GIF 帧间隔单位为百分之一秒，相同画面可能已经合并，不能按录制的目标帧率回放。
        delay = SUCCEEDED(hr) && value.vt == VT_UI2 ? 10u * value.uiVal : 0;
        PropVariantClear(&value);
        if (!delay) return WINCODEC_ERR_BADIMAGE;
        ComPtr<IWICFormatConverter> converter;
        hr = factory_->CreateFormatConverter(converter.put());
        if (FAILED(hr)) return hr;
        hr = converter->Initialize(frame.get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                                   nullptr, 0, WICBitmapPaletteTypeCustom);
        if (FAILED(hr)) return hr;
        hr = converter->CopyPixels(nullptr, image.stride(), image.byte_size(),
                                   reinterpret_cast<BYTE*>(image.pixels().data()));
        if (SUCCEEDED(hr)) index_ = index;
        return hr;
    }
    UINT index_ = 0;
    ComPtr<IWICImagingFactory> factory_;
    ComPtr<IWICStream> stream_;
    ComPtr<IWICBitmapDecoder> decoder_;
};

}  // namespace

struct GifRecordingSession::State {
    enum class Phase { Preparing, Recording, Finishing, Preview, Copying, Retry, Cancelling };

    ~State();
    static LRESULT CALLBACK PanelProc(HWND, UINT, WPARAM, LPARAM) noexcept;
    LRESULT Handle(UINT message, WPARAM wparam, LPARAM lparam) noexcept;
    HRESULT Open(HINSTANCE instance, HWND ownerWindow, RECT selection, const DisplayCaptureProfile& seed) noexcept;
    HRESULT CreatePanel(HINSTANCE instance, RECT bounds) noexcept;
    HRESULT ShowPreview() noexcept;
    void PaintPreview(HDC dc) const noexcept;
    void AdvancePreview() noexcept;
    void SetPlayback(bool play) noexcept;
    GifRecordingResult Tick() noexcept;
    void Layout() noexcept;
    void BeginFinishing() noexcept;
    void ShowRetry(const wchar_t* message) noexcept;
    void RequestCancel() noexcept;
    void FinishOrRetry() noexcept;
    void SignalStop() noexcept;

    HRESULT LaunchWorker(bool record) noexcept;
    HRESULT Encode(HWND capturePanel) noexcept;
    HRESULT ReadFrame(HWND capturePanel, RegionCaptureSource& source, Image& frame, TimePoint deadline) noexcept;
    // 调用方须持有 mutex。停止保留既有帧，取消丢弃整个输出。
    bool Interrupted() const noexcept { return cancelled || stopAt != TimePoint{}; }

    HWND owner = nullptr, panel = nullptr;
    HWND label = nullptr, finish = nullptr, cancel = nullptr;
    HWND play = nullptr, step = nullptr;
    FontHandle font;
    RECT area{}, canvas{};
    DisplayCaptureProfile display{};
    const WPARAM session = ++nextSession;
    bool hideForSample = false;
    bool requirePreview = false, playing = false, previewPending = false;
    std::vector<RECT> masks;
    Phase phase = Phase::Preparing;
    bool fileReady = false;
    int attempts = 0, shownSeconds = -1;

    std::mutex mutex;
    std::condition_variable wake;
    KernelHandle stopEvent;
    TimePoint started{}, stopAt{};
    bool cancelled = false, finalizing = false, done = false;
    HRESULT permission = E_PENDING, workerStatus = E_PENDING;
    // 工作线程退出并由 UI 加入后，UI 才读取字节或发布文件。
    std::vector<std::uint8_t> gif;
    GifPreview preview;  // 必须先于 gif 析构，WIC 的内存流在解码器释放前仍借用其字节。
    GifClipboardFile file;
    std::thread worker;
};

GifRecordingSession::State::~State() {
    {
        std::lock_guard lock(mutex);
        cancelled = true;
    }
    SignalStop();
    if (worker.joinable()) worker.join();
    if (panel) DestroyWindow(panel);
}

HRESULT GifRecordingSession::State::Open(HINSTANCE instance, HWND ownerWindow, RECT selection,
                                         const DisplayCaptureProfile& seed) noexcept {
    if (!ownerWindow || IsRectEmpty(&selection) || selection.left < seed.bounds.left || selection.top < seed.bounds.top ||
        selection.right > seed.bounds.right || selection.bottom > seed.bounds.bottom ||
        static_cast<std::int64_t>(selection.right) - selection.left > std::numeric_limits<WORD>::max() ||
        static_cast<std::int64_t>(selection.bottom) - selection.top > std::numeric_limits<WORD>::max()) return E_INVALIDARG;
    const HMONITOR monitor = seed.monitor;
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info) || !EqualRect(&info.rcMonitor, &seed.bounds)) return S_FALSE;
    stopEvent.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!stopEvent) return LastErrorResult();

    owner = ownerWindow;
    area = selection;
    display = seed;
    RECT bounds = PanelBounds(area, IsRectEmpty(&info.rcWork) ? info.rcMonitor : info.rcWork, MonitorDpi(monitor));
    RECT overlap{};
    if (IntersectRect(&overlap, &bounds, &area)) {
        OtherMonitor search{monitor};
        EnumDisplayMonitors(nullptr, nullptr, FindOtherMonitor, reinterpret_cast<LPARAM>(&search));
        if (search.found) bounds = PanelBounds(area, search.work, MonitorDpi(search.found));
    }

    const auto created = CreatePanel(instance, bounds);
    if (FAILED(created)) return created;
    hideForSample = IntersectRect(&overlap, &bounds, &area) && !ExcludePanel(panel);
    ShowWindow(panel, SW_SHOWNOACTIVATE);
    return LaunchWorker(true);
}

HRESULT GifRecordingSession::State::CreatePanel(HINSTANCE instance, RECT bounds) noexcept {
    if (!CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, kPanelClass, L"Picolet GIF 录制",
                         WS_POPUP | WS_BORDER | WS_CLIPCHILDREN, bounds.left, bounds.top,
                         bounds.right - bounds.left, bounds.bottom - bounds.top, owner, nullptr, instance, this))
        return LastErrorResult();
    const auto add = [&](const wchar_t* type, const wchar_t* text, DWORD style, int id) noexcept {
        return CreateWindowExW(0, type, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 1, 1, panel,
                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance, nullptr);
    };
    label = add(L"STATIC", L"正在准备录制…", SS_NOPREFIX, 0);
    finish = add(L"BUTTON", requirePreview ? L"停止并预览" : L"停止并复制", BS_PUSHBUTTON | WS_DISABLED, FinishRecording);
    cancel = add(L"BUTTON", L"取消", BS_PUSHBUTTON, CancelRecording);
    if (!label || !finish || !cancel) return LastErrorResult();
    Layout();
    return S_OK;
}

HRESULT GifRecordingSession::State::ShowPreview() noexcept {
    const HRESULT hr = preview.Open(gif);
    if (FAILED(hr)) return hr;
    const auto monitor = display.monitor ? display.monitor : MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) return LastErrorResult();
    const auto& work = info.rcWork;
    const UINT dpi = MonitorDpi(monitor);
    const LONG width = std::min(work.right - work.left,
        std::clamp<LONG>(preview.image.width() + Dip(24, dpi), Dip(500, dpi), Dip(940, dpi)));
    const LONG height = std::min(work.bottom - work.top,
        std::clamp<LONG>(preview.image.height() + Dip(96, dpi), Dip(234, dpi), Dip(650, dpi)));
    const auto instance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(panel, GWLP_HINSTANCE));
    const auto add = [&](const wchar_t* text, int id) {
        return CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 1, 1, panel,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance, nullptr);
    };
    play = add(L"播放", PausePreview);
    step = add(L"下一帧", StepPreview);
    if (!play || !step) return LastErrorResult();
    // 后台采集已退出，预览可以回到原屏幕，也不再需要从操作系统截图中排除浮窗。
    phase = Phase::Preview;
    SetWindowDisplayAffinity(panel, WDA_NONE);
    SetWindowTextW(panel, L"Picolet GIF 预览");
    const wchar_t* prompt = L"GIF 预览    请检查内容与遮挡范围后再复制。";
    if (!masks.empty()) prompt = L"GIF 预览    遮挡位置固定，请检查移动中的内容是否露出。";
    else if (previewPending) prompt = L"GIF 预览    未保留截图标注，请检查内容后再复制。";
    SetWindowTextW(label, prompt);
    SetWindowTextW(finish, L"确认复制");
    SetWindowTextW(cancel, L"放弃");
    EnableWindow(finish, TRUE);
    EnableWindow(step, preview.count > 1);
    EnableWindow(play, preview.count > 1);
    if (!SetWindowPos(panel, HWND_TOPMOST, work.left + (work.right - work.left - width) / 2,
                      work.top + (work.bottom - work.top - height) / 2, width, height, SWP_NOACTIVATE))
        return LastErrorResult();
    Layout();
    InvalidateRect(panel, nullptr, TRUE);
    ShowWindow(panel, SW_SHOWNOACTIVATE);
    SetPlayback(preview.count > 1);
    return S_OK;
}

void GifRecordingSession::State::SetPlayback(bool enabled) noexcept {
    KillTimer(panel, PreviewTimer);
    const bool active = enabled && SetTimer(panel, PreviewTimer, preview.delay, nullptr) != 0;
    if (active != playing) SetWindowTextW(play, active ? L"暂停" : L"播放");
    playing = active;
}

void GifRecordingSession::State::AdvancePreview() noexcept {
    if (FAILED(preview.Next())) {
        // 无法继续检查时保留放弃入口，禁止把未能预览的动图直接发布出去。
        SetPlayback(false);
        for (const HWND control : {play, step, finish}) EnableWindow(control, FALSE);
        SetWindowTextW(label, L"无法继续预览，请放弃本次录制后重试。");
        return;
    }
    InvalidateRect(panel, &canvas, FALSE);
    if (playing) SetPlayback(true);
}

void GifRecordingSession::State::PaintPreview(HDC dc) const noexcept {
    if (!dc || IsRectEmpty(&canvas) || preview.image.empty()) return;
    const int saved = SaveDC(dc);
    const RECT destination = FitImage(preview.image, canvas);
    SetStretchBltMode(dc, HALFTONE);
    SetBrushOrgEx(dc, 0, 0, nullptr);
    DrawImage(dc, preview.image, destination);
    if (saved) RestoreDC(dc, saved);
}

void GifRecordingSession::State::Layout() noexcept {
    RECT client{};
    if (!label || !finish || !cancel || !GetClientRect(panel, &client)) return;
    const UINT actualDpi = GetDpiForWindow(panel);
    const UINT dpi = actualDpi ? actualDpi : USER_DEFAULT_SCREEN_DPI;
    font.reset(CreateUiFont(dpi));
    for (const HWND control : {label, finish, cancel, play, step})
        if (control) SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(font.get()), TRUE);

    const int gap = Dip(9, dpi);
    const int buttonHeight = Dip(27, dpi);
    const int y = std::max(gap, static_cast<int>(client.bottom) - gap - buttonHeight);
    const int finishWidth = Dip(108, dpi);
    MoveWindow(label, gap, gap, std::max(1, static_cast<int>(client.right) - 2 * gap), Dip(23, dpi), TRUE);
    if (play && step) {
        canvas = {gap, client.bottom - y + gap, client.right - gap, y - gap};
        const int button = std::min<int>(Dip(80, dpi), (client.right - finishWidth - 5 * gap) / 3);
        MoveWindow(play, gap, y, button, buttonHeight, TRUE);
        MoveWindow(step, 2 * gap + button, y, button, buttonHeight, TRUE);
        MoveWindow(cancel, client.right - 2 * gap - finishWidth - button, y, button, buttonHeight, TRUE);
        MoveWindow(finish, client.right - gap - finishWidth, y, finishWidth, buttonHeight, TRUE);
        return;
    }
    MoveWindow(finish, gap, y, finishWidth, buttonHeight, TRUE);
    MoveWindow(cancel, 2 * gap + finishWidth, y, Dip(62, dpi), buttonHeight, TRUE);
}

LRESULT CALLBACK GifRecordingSession::State::PanelProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) noexcept {
    if (message == WM_NCCREATE) {
        auto* self = static_cast<State*>(reinterpret_cast<const CREATESTRUCTW*>(lparam)->lpCreateParams);
        self->panel = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    auto* self = reinterpret_cast<State*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (self && message == WM_NCDESTROY) {
        SetWindowLongPtrW(window, GWLP_USERDATA, 0);
        self->panel = nullptr;
        self = nullptr;
    }
    return self ? self->Handle(message, wparam, lparam) : DefWindowProcW(window, message, wparam, lparam);
}

LRESULT GifRecordingSession::State::Handle(UINT message, WPARAM wparam, LPARAM lparam) noexcept {
    switch (message) {
    case WM_PAINT:
        if (play) {
            PAINTSTRUCT paint{};
            const auto dc = BeginPaint(panel, &paint);
            PaintPreview(dc);
            EndPaint(panel, &paint);
            return 0;
        }
        break;
    case WM_PRINTCLIENT:
        PaintPreview(reinterpret_cast<HDC>(wparam));
        return 0;
    case WM_TIMER:
        if (wparam == PreviewTimer && playing) AdvancePreview();
        return 0;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_DPICHANGED:
        // 保持已计算的物理窗口范围，避免 DPI 更新后浮窗移入采集区域。
        Layout();
        return 0;
    case WM_CLOSE:
        RequestCancel();
        return 0;
    case WM_COMMAND:
        if (HIWORD(wparam) == BN_CLICKED) {
            const auto control = reinterpret_cast<HWND>(lparam);
            if (!control || !IsWindowEnabled(control)) return 0;
            if (control == finish) FinishOrRetry();
            if (control == cancel) RequestCancel();
            if (control == play) SetPlayback(!playing);
            if (control == step) { SetPlayback(false); AdvancePreview(); }
        }
        return 0;
    case kPrepareFrame:
        if (wparam == session && (phase == Phase::Preparing || phase == Phase::Recording)) {
            ShowWindow(panel, SW_HIDE);
            const HRESULT status = DwmFlush();
            {
                std::lock_guard lock(mutex);
                permission = status;
            }
            wake.notify_all();
        }
        return 0;
    case kRestorePanel:
        if (wparam == session && phase != Phase::Cancelling) ShowWindow(panel, SW_SHOWNOACTIVATE);
        return 0;
    }
    return DefWindowProcW(panel, message, wparam, lparam);
}

void GifRecordingSession::State::BeginFinishing() noexcept {
    phase = Phase::Finishing;
    EnableWindow(finish, FALSE);
    SetWindowTextW(label, L"正在生成 GIF…");
}

void GifRecordingSession::State::ShowRetry(const wchar_t* message) noexcept {
    phase = Phase::Retry;
    SetWindowTextW(label, message);
    SetWindowTextW(finish, L"重新复制");
    if (play && preview.count > 1) {
        EnableWindow(play, TRUE);
        EnableWindow(step, TRUE);
    }
    EnableWindow(finish, TRUE);
    ShowWindow(panel, SW_SHOWNOACTIVATE);
}

void GifRecordingSession::State::RequestCancel() noexcept {
    phase = Phase::Cancelling;
    if (playing) SetPlayback(false);
    {
        std::lock_guard lock(mutex);
        cancelled = true;
    }
    SignalStop();
    ShowWindow(panel, SW_HIDE);
}

void GifRecordingSession::State::FinishOrRetry() noexcept {
    if (phase == Phase::Recording) {
        BeginFinishing();
        {
            std::lock_guard lock(mutex);
            stopAt = Clock::now();
        }
        SignalStop();
    } else if (phase == Phase::Preview || phase == Phase::Retry) {
        if (play) {
            SetPlayback(false);
            EnableWindow(play, FALSE);
            EnableWindow(step, FALSE);
        }
        if (fileReady) {
            phase = Phase::Copying;
            attempts = 0;
            EnableWindow(finish, FALSE);
            SetWindowTextW(label, L"正在复制 GIF…");
        } else {
            BeginFinishing();
            if (FAILED(LaunchWorker(false))) ShowRetry(L"无法准备临时 GIF，请重新复制。");
        }
    }
}

void GifRecordingSession::State::SignalStop() noexcept {
    // 条件变量唤醒采样定时及浮窗握手，停止事件同时中断 HDR 后端的取帧等待。
    if (stopEvent) SetEvent(stopEvent.get());
    wake.notify_all();
}

HRESULT GifRecordingSession::State::LaunchWorker(bool record) noexcept {
    done = false;
    previewPending = record && requirePreview;
    try {
        worker = std::thread([this, capturePanel = panel, record] {
            const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            HRESULT status = initialized;
            if (SUCCEEDED(initialized)) {
                status = record ? Encode(capturePanel) : S_OK;
                // 受保护的录制先将成品留在内存，只有在确认复制或重试时才会启动单独的文件准备任务。
                if (status == S_OK && !previewPending) {
                    {
                        std::lock_guard lock(mutex);
                        if (cancelled) status = E_ABORT;
                    }
                    if (SUCCEEDED(status)) status = file.Prepare(gif);
                }
                CoUninitialize();
            }
            const std::lock_guard lock(mutex);
            workerStatus = status;
            done = true;
        });
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }
}

HRESULT GifRecordingSession::State::ReadFrame(HWND capturePanel, RegionCaptureSource& source, Image& frame,
                                               TimePoint deadline) noexcept {
    {
        std::lock_guard lock(mutex);
        if (Interrupted()) return E_ABORT;
        permission = E_PENDING;
    }
    // 两种浮窗处理方式共用同一取帧出口。此时鼠标指针已合成，首帧、末帧和中间帧均先遮挡，
    // 再参与像素比较和编码，保护区内的变化也不会通过 GIF 新增的帧数暴露。
    const auto read = [&](bool freshSession) noexcept {
        const HRESULT captured = source.Read(frame, freshSession);
        return captured == S_OK && !masks.empty() ? ApplyGifMasks(frame, masks) : captured;
    };
    if (!hideForSample) return read(false);

    // 使用可被停止或取消唤醒的等待，关闭窗口时 UI 可以安全加入工作线程。
    if (!PostMessageW(capturePanel, kPrepareFrame, session, 0)) return LastErrorResult();
    HRESULT status = S_FALSE;
    {
        std::unique_lock lock(mutex);
        const bool ready = wake.wait_until(lock, deadline, [this] { return Interrupted() || permission != E_PENDING; });
        if (Interrupted()) status = E_ABORT;
        else if (ready) status = permission;
    }
    // HDR 必须从浮窗隐藏后开启的新帧池取帧，避免复用含浮窗的旧帧。
    if (status == S_OK) status = read(true);
    if (!PostMessageW(capturePanel, kRestorePanel, session, 0)) return LastErrorResult();
    return status;
}

HRESULT GifRecordingSession::State::Encode(HWND capturePanel) noexcept {
    GifEncoder encoder;
    HRESULT status = encoder.Open(area.right - area.left, area.bottom - area.top);
    if (FAILED(status)) return status;
    RegionCaptureSource source;
    status = source.Open(area, &display, stopEvent.get(), true);
    if (status != S_OK) return status;

    Image current, sample;
    status = ReadFrame(capturePanel, source, current, Clock::now() + kDurationLimit);
    if (status != S_OK) return FAILED(status) ? status : HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    const auto first = Clock::now();
    {
        std::lock_guard lock(mutex);
        started = first;
    }
    auto frameTime = first;
    auto end = first + kDurationLimit;
    auto next = first + kFramePeriod;
    auto verifyAt = first + kDisplayCheckPeriod;
    bool reachedSize = false;
    for (;;) {
        {
            std::unique_lock lock(mutex);
            if (wake.wait_until(lock, std::min(next, end), [this] { return Interrupted(); })) break;
        }
        const auto tick = Clock::now();
        if (tick >= end) break;
        if (tick >= verifyAt) {
            // HDR 开关或参考白可在屏幕尺寸不变时调整，定期核对冻结时的显示配置。
            status = source.VerifyDisplay();
            if (status != S_OK) return status;
            verifyAt = tick + kDisplayCheckPeriod;
        }
        status = ReadFrame(capturePanel, source, sample, end);
        const auto sampled = Clock::now();
        {
            std::lock_guard lock(mutex);
            if (Interrupted() || sampled >= end) break;
        }
        if (FAILED(status)) return status;
        // 延后一帧提交，才能把实际间隔和连续相同画面的时间计入当前帧。
        // HDR 后端暂无新帧时继续计时，保留上一帧直到画面变化或停止。
        if (status == S_OK && !std::ranges::equal(current.pixels(), sample.pixels())) {
            status = encoder.AppendFrame(current, FrameDelay(first, frameTime, sampled));
            if (FAILED(status)) return status;
            if (encoder.encoded_size() >= kSizeThreshold) {
                reachedSize = true;
                break;
            }
            std::swap(current, sample);
            frameTime = sampled;
        }
        next = std::max(next + kFramePeriod, Clock::now());
    }

    {
        std::lock_guard lock(mutex);
        if (cancelled) return E_ABORT;
        if (stopAt != TimePoint{}) end = std::min(end, stopAt);
        finalizing = true;
    }
    source.Close();
    if (!reachedSize) {
        status = encoder.AppendFrame(current, FrameDelay(first, frameTime, end));
        if (FAILED(status)) return status;
    }
    return encoder.Finish(gif);
}

GifRecordingResult GifRecordingSession::State::Tick() noexcept {
    if (worker.joinable()) {
        TimePoint start;
        bool finished = false, ending = false;
        HRESULT status = E_PENDING;
        {
            std::lock_guard lock(mutex);
            start = started;
            finished = done;
            ending = finalizing;
            status = workerStatus;
        }
        if (!finished) {
            if (phase == Phase::Preparing && start != TimePoint{}) {
                phase = Phase::Recording;
                EnableWindow(finish, TRUE);
            }
            if (phase == Phase::Recording) {
                if (ending) BeginFinishing();
                else {
                    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - start);
                    const int seconds = static_cast<int>(std::min(elapsed, kDurationLimit).count());
                    if (seconds != shownSeconds) {
                        shownSeconds = seconds;
                        wchar_t text[48]{};
                        std::swprintf(text, std::size(text), L"正在录制 GIF   %02d:%02d", seconds / 60, seconds % 60);
                        SetWindowTextW(label, text);
                    }
                }
            }
            return GifRecordingResult::Pending;
        }

        worker.join();
        if (phase == Phase::Cancelling) return GifRecordingResult::Cancelled;
        if (status == S_FALSE) return GifRecordingResult::DisplayChanged;
        if (previewPending) {
            if (FAILED(status) || FAILED(ShowPreview())) return GifRecordingResult::Failed;
            return GifRecordingResult::Pending;
        }
        if (FAILED(status)) {
            if (gif.empty()) return GifRecordingResult::Failed;
            ShowRetry(L"无法准备临时 GIF，请重新复制。");
            return GifRecordingResult::Pending;
        }
        fileReady = true;
        phase = Phase::Copying;
        attempts = 0;
        EnableWindow(finish, FALSE);
        SetWindowTextW(label, L"正在复制 GIF…");
        ShowWindow(panel, SW_SHOWNOACTIVATE);
    }

    if (phase == Phase::Cancelling) return GifRecordingResult::Cancelled;
    if (phase == Phase::Copying) {
        const HRESULT status = file.Copy(owner, gif);
        if (status == S_OK) return GifRecordingResult::Copied;
        if (status != HRESULT_FROM_WIN32(ERROR_BUSY)) ShowRetry(L"无法复制 GIF，请重新复制。");
        else if (++attempts >= kClipboardAttempts) ShowRetry(L"剪贴板正忙，请重新复制。");
    }
    return GifRecordingResult::Pending;
}

GifRecordingSession::GifRecordingSession() noexcept = default;
GifRecordingSession::~GifRecordingSession() = default;

bool GifRecordingSession::Register(HINSTANCE instance, HICON icon) noexcept {
    WNDCLASSEXW definition{};
    definition.cbSize = sizeof(definition);
    definition.hInstance = instance;
    definition.hIcon = icon;
    definition.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    definition.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    definition.lpfnWndProc = State::PanelProc;
    definition.lpszClassName = kPanelClass;
    return RegisterClassExW(&definition) != 0;
}

HRESULT GifRecordingSession::Open(HINSTANCE instance, HWND owner, RECT area, const DisplayCaptureProfile& seed,
                                  bool requirePreview, std::span<const RECT> masks) noexcept {
    Close();
    // 部分工具链的条件变量构造可能抛异常，窗口创建失败时也由 State 统一清理。
    try {
        auto state = std::make_unique<State>();
        state->requirePreview = requirePreview || !masks.empty();
        if (!masks.empty()) state->masks.assign(masks.begin(), masks.end());
        const auto status = state->Open(instance, owner, area, seed);
        if (status == S_OK) state_ = std::move(state);
        return status;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }
}

HRESULT GifRecordingSession::OpenPreview(HINSTANCE instance, HWND owner, std::span<const std::uint8_t> bytes) noexcept {
    Close();
    if (!owner || bytes.empty() || bytes.size() > MAXDWORD) return E_INVALIDARG;
    try {
        auto state = std::make_unique<State>();
        state->owner = owner;
        state->requirePreview = true;
        state->gif.assign(bytes.begin(), bytes.end());
        HRESULT hr = state->CreatePanel(instance, {0, 0, 1, 1});
        if (SUCCEEDED(hr)) hr = state->ShowPreview();
        if (SUCCEEDED(hr)) state_ = std::move(state);
        return hr;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }
}

HWND GifRecordingSession::window() const noexcept {
    return state_ ? state_->panel : nullptr;
}

GifRecordingResult GifRecordingSession::Tick() noexcept {
    return state_ ? state_->Tick() : GifRecordingResult::Pending;
}

void GifRecordingSession::Close() noexcept {
    state_.reset();
}

}  // namespace picolet
