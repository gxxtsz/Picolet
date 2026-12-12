#include <picolet/desktop/pins.h>

#include "pin_reader.h"
#include "pin_shadow.h"
#include <picolet/desktop/export.h>
#include <picolet/desktop/settings.h>
#include <picolet/win32.h>

#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <iterator>
#include <limits>

namespace picolet {
namespace {

constexpr wchar_t kPinClass[] = L"Picolet.Pin";
constexpr UINT kRefreshReader = WM_APP + 73;

RECT WorkArea(HMONITOR monitor) noexcept {
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(monitor, &info)) return info.rcWork;
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    return work;
}

// 把图片主体的一部分留在目标工作区，确保移到屏幕边缘后仍能抓取。
// imageBounds 使用桌面物理坐标，四周的阴影不计入可抓取的尺寸。
RECT KeepReachable(RECT imageBounds, const RECT& work, HWND window) noexcept {
    if (IsRectEmpty(&work)) return imageBounds;
    const LONG width = imageBounds.right - imageBounds.left;
    const LONG height = imageBounds.bottom - imageBounds.top;
    const UINT dpi = GetDpiForWindow(window);
    const LONG grip = Dip(36, dpi ? dpi : USER_DEFAULT_SCREEN_DPI);
    const LONG gripX = std::min({width, work.right - work.left, grip});
    const LONG gripY = std::min({height, work.bottom - work.top, grip});
    const LONG left = std::clamp(imageBounds.left, work.left + gripX - width, work.right - gripX);
    const LONG top = std::clamp(imageBounds.top, work.top + gripY - height, work.bottom - gripY);
    return {left, top, left + width, top + height};
}

}  // namespace

struct PinWindows::Pin {
    HWND window = nullptr;
    // 保存对话框会处理嵌套窗口消息。输出期间只增加只读引用，贴图关闭时也能安全完成本次输出。
    std::shared_ptr<const Image> image;
    RECT dragRect{};
    POINT dragStart{};
    double scale = 1.0;
    double minScale = 0.1;
    bool dragging = false;
    ImageViewport reader{};  // 阅读坐标使用客户区物理像素，包含左上角的阴影留白。

    bool Reading() const noexcept { return !IsRectEmpty(&reader.canvas); }

    static LRESULT CALLBACK Proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) noexcept {
        if (message == WM_NCCREATE) {
            auto* self = static_cast<Pin*>(reinterpret_cast<const CREATESTRUCTW*>(lparam)->lpCreateParams);
            self->window = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        auto* self = reinterpret_cast<Pin*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self && message == WM_NCDESTROY) {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            self->window = nullptr;
            self->image = {};
            self = nullptr;
        }
        return self ? self->Handle(message, wparam, lparam) : DefWindowProcW(hwnd, message, wparam, lparam);
    }

    // 只传输可见的原图行。缩放或滚到末尾时将绘制范围裁到正文，状态条始终在图像外面。
    // 文字描述当前原图行数，底部轨道标出这段内容在整幅图中的比例和位置。
    bool PaintReader(HDC dc, RECT body, const ImageViewport& view) const noexcept {
        const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
        SetDCBrushColor(dc, RGB(239, 242, 246));
        FillRect(dc, &body, brush);
        const int saved = SaveDC(dc);
        if (!saved) return false;
        const auto& canvas = view.canvas;
        const auto visible = view.Visible();
        const bool drawn = IntersectClipRect(dc, canvas.left, canvas.top, canvas.right, canvas.bottom) != ERROR &&
                           DrawImageSection(dc, *image, visible, view.ToClient(visible));
        RestoreDC(dc, saved);
        if (!drawn) return false;

        const auto dpi = GetDpiForWindow(window);
        RECT bar{body.left, canvas.bottom, body.right, body.bottom};
        SetDCBrushColor(dc, RGB(29, 36, 48));
        FillRect(dc, &bar, brush);
        const auto width = bar.right - bar.left;
        const LONG first = visible.top + 1;
        const LONG last = std::min<LONG>(image->height(), static_cast<LONG>(std::ceil(
            (canvas.bottom - view.Origin().y) / view.zoom)));
        const LONG thumb = std::min(width, std::max<LONG>(Dip(8, dpi), MulDiv(last - first + 1, width, image->height())));
        const LONG offset = MulDiv(first - 1, width - thumb, std::max<LONG>(1, image->height() - (last - first + 1)));
        RECT track{bar.left + offset, bar.bottom - Dip(3, dpi), bar.left + offset + thumb, bar.bottom};
        SetDCBrushColor(dc, RGB(62, 230, 193));
        FillRect(dc, &track, brush);

        const FontHandle font(CreateUiFont(dpi));
        const auto old = font ? SelectObject(dc, font.get()) : nullptr;
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(246, 249, 255));
        wchar_t label[96]{};
        std::swprintf(label, std::size(label), L"%.0f%%   ·   %ld–%ld / %d 行", view.zoom * 100, first, last, image->height());
        InflateRect(&bar, -Dip(10, dpi), 0);
        bar.bottom = track.top;
        constexpr UINT flags = DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX;
        DrawTextW(dc, label, -1, &bar, flags | DT_LEFT | DT_END_ELLIPSIS);
        constexpr wchar_t hint[] = L"滚轮上下   Shift + 滚轮左右   Ctrl + 滚轮缩放";
        RECT measured{}, hints{};
        DrawTextW(dc, label, -1, &measured, flags | DT_CALCRECT);
        DrawTextW(dc, hint, -1, &hints, flags | DT_CALCRECT);
        if (measured.right + hints.right + Dip(12, dpi) <= bar.right - bar.left) {
            SetTextColor(dc, RGB(189, 203, 222));
            DrawTextW(dc, hint, -1, &bar, flags | DT_RIGHT);
        }
        if (old) SelectObject(dc, old);
        return true;
    }

    // 按新的主体矩形合成窗口。imageBounds 是桌面物理坐标，四周另加固定宽度的阴影。
    // 阅读时 view 指定滚动和缩放后的候选视口。提交失败时调用方保留原有显示状态。
    // WM_PRINTCLIENT 也走这条离屏路径，只向指定 DC 输出同一份像素，不移动现有窗口。
    HRESULT Present(const RECT& imageBounds, const ImageViewport* view = nullptr, HDC print = nullptr) const noexcept {
        const LONG width = imageBounds.right - imageBounds.left;
        const LONG height = imageBounds.bottom - imageBounds.top;
        SIZE size{width + 2 * kPinShadowInset, height + 2 * kPinShadowInset};
        const auto count = static_cast<std::uint64_t>(size.cx) * size.cy;
        if (count > std::numeric_limits<DWORD>::max() / sizeof(std::uint32_t)) {
            return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
        }

        const MemoryDc dc(CreateCompatibleDC(nullptr));
        if (!dc) return E_FAIL;
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = size.cx;
        info.bmiHeader.biHeight = -size.cy;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        info.bmiHeader.biSizeImage = static_cast<DWORD>(count * sizeof(std::uint32_t));
        void* bits = nullptr;
        SetLastError(ERROR_SUCCESS);
        const BitmapHandle bitmap(CreateDIBSection(dc.get(), &info, DIB_RGB_COLORS, &bits, nullptr, 0));
        if (!bitmap || !bits) return LastErrorResult();
        const HGDIOBJ original = SelectObject(dc.get(), bitmap.get());
        if (!original || original == HGDI_ERROR) return E_FAIL;

        const RECT destination{kPinShadowInset, kPinShadowInset, kPinShadowInset + width, kPinShadowInset + height};
        HRESULT result = E_FAIL;
        if (SetStretchBltMode(dc.get(), HALFTONE) && SetBrushOrgEx(dc.get(), 0, 0, nullptr) &&
            (view ? PaintReader(dc.get(), destination, *view) : DrawImage(dc.get(), *image, destination)) && GdiFlush()) {
            ApplyPinShadow({static_cast<std::uint32_t*>(bits), static_cast<std::size_t>(count)}, size);
            POINT position{imageBounds.left - kPinShadowInset, imageBounds.top - kPinShadowInset};
            POINT source{};
            BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
            SetLastError(ERROR_SUCCESS);
            const BOOL shown = print ? BitBlt(print, 0, 0, size.cx, size.cy, dc.get(), 0, 0, SRCCOPY)
                : UpdateLayeredWindow(window, nullptr, &position, &size, dc.get(), &source, 0, &blend, ULW_ALPHA);
            result = shown ? S_OK : LastErrorResult();
        }
        SelectObject(dc.get(), original);
        return result;
    }

    // bounds 含阴影，移动时只修改窗口位置，复用系统保存的分层位图。
    void Move(RECT bounds, HMONITOR monitor) const noexcept {
        InflateRect(&bounds, -kPinShadowInset, -kPinShadowInset);
        const RECT visible = KeepReachable(bounds, WorkArea(monitor), window);
        SetWindowPos(window, HWND_TOPMOST, visible.left - kPinShadowInset, visible.top - kPinShadowInset,
                     0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
    }

    enum class Mode { Ordinary, Reader, Actual, Refresh };

    // 切换模式时以原主体左上角为锚，先把新窗口放在可用工作区内，再提交模式和倍率。
    // 刷新显示器配置时尽量保留当前原图行与缩放，避免从一台屏幕拖到另一台后跳回首行。
    HRESULT SetMode(Mode mode, POINT anchor, RECT available) noexcept {
        const auto dpi = GetDpiForWindow(window);
        ImageViewport next{};
        SIZE body{};
        if (mode == Mode::Ordinary) {
            const auto fitted = FitImage(*image, available);
            body = {fitted.right - fitted.left, fitted.bottom - fitted.top};
        } else {
            next = MakePinReader({image->width(), image->height()}, available, dpi);
            if (IsRectEmpty(&next.canvas)) return E_FAIL;
            body = {next.canvas.right - next.canvas.left, next.canvas.bottom - next.canvas.top + Dip(34, dpi)};
            if (mode == Mode::Actual) next.zoom = 1.0;
            if (mode == Mode::Refresh && Reading()) {
                auto fit = reader;
                fit.FitWidth();
                if (reader.zoom != fit.zoom) next.zoom = reader.zoom;
                next.scrollX = reader.scrollX * next.zoom / reader.zoom;
                next.scrollY = reader.scrollY * next.zoom / reader.zoom;
                next.Clamp();
            }
        }
        if (body.cx <= 0 || body.cy <= 0) return E_FAIL;
        const LONG x = std::clamp(anchor.x, available.left, available.right - body.cx);
        const LONG y = std::clamp(anchor.y, available.top, available.bottom - body.cy);
        const auto status = Present({x, y, x + body.cx, y + body.cy}, mode == Mode::Ordinary ? nullptr : &next);
        if (FAILED(status)) return status;
        reader = next;
        if (!Reading()) {
            scale = std::min(double(body.cx) / image->width(), double(body.cy) / image->height());
            minScale = std::min(0.1, scale);
        }
        SetWindowTextW(window, Reading() ? L"Picolet 贴图 · 阅读模式" : L"Picolet 贴图");
        return S_OK;
    }

    // 阅读视口仅改变内容，不改变窗口大小和位置。分层位图提交失败时继续使用旧视口。
    HRESULT ShowPage(const ImageViewport& next) noexcept {
        if (next.zoom == reader.zoom && next.scrollX == reader.scrollX && next.scrollY == reader.scrollY) return S_OK;
        RECT body{};
        if (!GetWindowRect(window, &body)) return LastErrorResult();
        InflateRect(&body, -kPinShadowInset, -kPinShadowInset);
        const auto status = Present(body, &next);
        if (SUCCEEDED(status)) reader = next;
        return status;
    }

    // 直接使用消息中的屏幕坐标，防止处理高频滚轮期间指针已移动。原生水平滚轮正值向右，
    // 与按住 Shift 向下滚轮方向一致。正在拖动贴图时不改变阅读位置。
    void Wheel(UINT message, WPARAM wparam, LPARAM lparam) noexcept {
        if (!Reading()) {
            if (message == WM_MOUSEWHEEL) Zoom(GET_WHEEL_DELTA_WPARAM(wparam));
            return;
        }
        POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        RECT client{};
        if (dragging || !ScreenToClient(window, &point) || !GetClientRect(window, &client) || !PtInRect(&client, point))
            return;
        const bool horizontal = message == WM_MOUSEHWHEEL;
        const int delta = GET_WHEEL_DELTA_WPARAM(wparam);
        auto next = reader;
        ReadPinWheel(next, point, horizontal ? -delta : delta,
                     horizontal ? MK_SHIFT : GET_KEYSTATE_WPARAM(wparam), GetDpiForWindow(window));
        ShowPage(next);
    }

    // 调整图片显示倍率，以光标下的图像位置为锚。指向可见阴影时，取最近的图片边缘。
    // 分层窗口的全透明像素不命中，滚轮消息即使由焦点窗口收到也不会触发缩放。
    void Zoom(int wheel) noexcept {
        if (dragging || !wheel) return;
        RECT previous{};
        POINT cursor{};
        if (!GetWindowRect(window, &previous) || !GetCursorPos(&cursor) || WindowFromPoint(cursor) != window) return;
        const HMONITOR monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
        const RECT work = WorkArea(monitor);
        // 限制离屏位图尺寸，保留小图的最小显示倍率。
        const double ceiling = std::max(scale, std::min({4.0,
            static_cast<double>(work.right - work.left) * 4.0 / image->width(),
            static_cast<double>(work.bottom - work.top) * 4.0 / image->height()}));
        const double next = std::clamp(scale * std::pow(1.2, static_cast<double>(wheel) / WHEEL_DELTA), minScale, ceiling);
        if (scale != next) ResizeAt(previous, cursor, work, next);
    }

    // 滚轮以指针为中心，恢复原始大小以当前窗口中心为基准。只在位图成功提交后更新倍率。
    HRESULT ResizeAt(RECT previous, POINT cursor, const RECT& work, double next) noexcept {
        const LONG width = std::max(1L, std::lround(image->width() * next));
        const LONG height = std::max(1L, std::lround(image->height() * next));
        InflateRect(&previous, -kPinShadowInset, -kPinShadowInset);
        const LONG previousWidth = previous.right - previous.left;
        const LONG previousHeight = previous.bottom - previous.top;
        if (width == previousWidth && height == previousHeight) {
            scale = next;
            return S_OK;
        }
        const POINT anchor{std::clamp(cursor.x, previous.left, previous.right),
                           std::clamp(cursor.y, previous.top, previous.bottom)};
        const LONG x = anchor.x - std::lround(static_cast<double>(anchor.x - previous.left) * width / previousWidth);
        const LONG y = anchor.y - std::lround(static_cast<double>(anchor.y - previous.top) * height / previousHeight);
        const RECT target = KeepReachable({x, y, x + width, y + height}, work, window);
        const HRESULT status = Present(target);
        if (SUCCEEDED(status)) {
            scale = next;
            SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        return status;
    }

    // 菜单使用桌面物理坐标。让系统发送 WM_COMMAND，按 Esc 或单击菜单外只结束菜单循环。
    void ShowMenu(POINT point) const noexcept {
        const MenuHandle menu(CreatePopupMenu());
        if (!menu) return;
        const auto add = [&](PinCommand command, const wchar_t* text) {
            AppendMenuW(menu.get(), MF_STRING, static_cast<UINT>(command), text);
        };
        add(PinCommand::Copy, L"复制原图");
        add(PinCommand::Save, L"另存为 PNG…");
        add(PinCommand::Edit, L"重新编辑");
        AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
        add(PinCommand::ToggleReading, Reading() ? L"切换为普通贴图" : L"切换为阅读模式");
        if (Reading()) add(PinCommand::FitWidth, L"适应宽度");
        add(PinCommand::ActualSize, L"恢复 100%");
        AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
        add(PinCommand::Close, L"关闭");
        SetForegroundWindow(window);
        TrackPopupMenuEx(menu.get(), TPM_RIGHTBUTTON, point.x, point.y, window, nullptr);
    }

    // 菜单只作用于当前贴图。发送重新编辑请求时图像和窗口一并交给所属控制窗口核实。
    // 复制失败、另存失败或用户关闭文件对话框时均保留贴图，允许在原位置重试。
    void Command(PinCommand command) noexcept {
        const HWND target = window;
        const auto original = image;
        if (!target || !original || dragging) return;
        HRESULT status = S_OK;
        const wchar_t* error = L"无法恢复原始大小，已保留当前倍率。";
        switch (command) {
        case PinCommand::Copy:
            status = CopyImageToClipboard(target, *original);
            error = L"无法复制贴图，请稍后重试。";
            break;
        case PinCommand::Save:
            status = SavePngWithDialog(target, *original);
            error = L"无法保存贴图，请检查保存位置后重试。";
            break;
        case PinCommand::Edit:
            if (const HWND owner = GetWindow(target, GW_OWNER))
                SendMessageW(owner, kEditPin, reinterpret_cast<WPARAM>(original.get()), reinterpret_cast<LPARAM>(target));
            return;
        case PinCommand::ToggleReading:
        case PinCommand::FitWidth:
        case PinCommand::ActualSize: {
            RECT rect{};
            if (!GetWindowRect(target, &rect)) return;
            const RECT work = WorkArea(MonitorFromWindow(target, MONITOR_DEFAULTTONEAREST));
            RECT available = work;
            InflateRect(&available, -kPinShadowInset, -kPinShadowInset);
            const POINT anchor{rect.left + kPinShadowInset, rect.top + kPinShadowInset};
            if (command == PinCommand::ToggleReading || (command == PinCommand::FitWidth && !Reading())) {
                error = L"无法切换显示方式，已保留当前贴图。";
                status = SetMode(Reading() ? Mode::Ordinary : Mode::Reader, anchor, available);
                break;
            }
            if (Reading()) {
                auto next = reader;
                const auto& area = next.canvas;
                if (command == PinCommand::FitWidth) next.FitWidth();
                else next.ZoomAt(1.0, {(area.left + area.right) / 2, (area.top + area.bottom) / 2});
                status = ShowPage(next);
                break;
            }
            // 超长图即使主动切回普通贴图，也不能为 100% 分配一张可能高达数万行的窗口位图。
            if (PreferPinReader({original->width(), original->height()}, available)) {
                status = SetMode(Mode::Actual, anchor, available);
                break;
            }
            const POINT center{rect.left + (rect.right - rect.left) / 2, rect.top + (rect.bottom - rect.top) / 2};
            status = ResizeAt(rect, center, work, 1.0);
            break;
        }
        case PinCommand::Close:
            DestroyWindow(target);
            return;
        }
        if (FAILED(status) && IsWindow(target)) MessageBoxW(target, error, L"Picolet · 贴图", MB_OK | MB_ICONWARNING);
    }

    LRESULT Handle(UINT message, WPARAM wparam, LPARAM lparam) noexcept {
        switch (message) {
        case WM_LBUTTONDOWN:
            if (GetWindowRect(window, &dragRect) && GetCursorPos(&dragStart)) {
                SetCapture(window);
                dragging = GetCapture() == window;
            }
            return 0;
        case WM_MOUSEMOVE:
            if (dragging) {
                POINT cursor{};
                if (GetCursorPos(&cursor)) {
                    RECT rect = dragRect;
                    OffsetRect(&rect, cursor.x - dragStart.x, cursor.y - dragStart.y);
                    Move(rect, MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST));
                }
            }
            return 0;
        case WM_LBUTTONUP:
        case WM_CANCELMODE:
            dragging = false;
            if (GetCapture() == window) ReleaseCapture();
            return 0;
        case WM_CAPTURECHANGED:
            dragging = false;
            return 0;
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
            Wheel(message, wparam, lparam);
            return 0;
        case WM_DPICHANGED:
            // 普通贴图按原始物理像素显示。阅读视窗在系统完成 DPI 切换后再计算状态条与工作区。
            if (Reading()) PostMessageW(window, kRefreshReader, 0, 0);
            return 0;
        case kRefreshReader:
        case WM_DISPLAYCHANGE: {
            RECT rect{};
            if (!image || !GetWindowRect(window, &rect)) return 0;
            const auto monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
            if (Reading()) {
                RECT available = WorkArea(monitor);
                InflateRect(&available, -kPinShadowInset, -kPinShadowInset);
                if (SUCCEEDED(SetMode(Mode::Refresh, {rect.left + kPinShadowInset, rect.top + kPinShadowInset}, available)))
                    return 0;
            }
            Move(rect, monitor);
            return 0;
        }
        case WM_PRINTCLIENT: {
            RECT body{};
            if (wparam && image && GetWindowRect(window, &body)) {
                InflateRect(&body, -kPinShadowInset, -kPinShadowInset);
                Present(body, Reading() ? &reader : nullptr, reinterpret_cast<HDC>(wparam));
            }
            return 0;
        }
        case WM_RBUTTONUP: {
            if (dragging) return 0;
            // 兼容旧习惯时保留 Shift + 右键入口，用户无需往返设置即可另存或重新编辑。
            if (!(wparam & MK_SHIFT) && ReadPinRightClickClose()) {
                Command(PinCommand::Close);
                return 0;
            }
            POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            if (ClientToScreen(window, &point)) ShowMenu(point);
            return 0;
        }
        case WM_CONTEXTMENU: {
            POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            if (point.x == -1 && point.y == -1) {
                RECT rect{};
                if (!GetWindowRect(window, &rect)) return 0;
                point = {rect.left + kPinShadowInset, rect.top + kPinShadowInset};
            }
            if (!dragging) ShowMenu(point);
            return 0;
        }
        case WM_COMMAND:
            if (!lparam) Command(static_cast<PinCommand>(LOWORD(wparam)));
            return 0;
        case WM_CLOSE:
            DestroyWindow(window);
            return 0;
        }
        return DefWindowProcW(window, message, wparam, lparam);
    }
};

PinWindows::PinWindows() noexcept = default;
PinWindows::~PinWindows() { CloseAll(); }

bool PinWindows::Register(HINSTANCE instance, HICON icon) noexcept {
    WNDCLASSEXW definition{};
    definition.cbSize = sizeof(definition);
    definition.lpfnWndProc = Pin::Proc;
    definition.hInstance = instance;
    definition.hIcon = icon;
    definition.hCursor = LoadCursorW(nullptr, IDC_SIZEALL);
    definition.lpszClassName = kPinClass;
    return RegisterClassExW(&definition) != 0;
}

HRESULT PinWindows::Open(HINSTANCE instance, HWND owner, Image&& image, const RECT& selection) noexcept {
    if (image.empty() || IsRectEmpty(&selection)) return E_INVALIDARG;
    std::erase_if(pins_, [](const auto& pin) { return !pin->window; });
    try {
        pins_.push_back(std::make_unique<Pin>());
    } catch (...) {
        return E_OUTOFMEMORY;
    }
    auto& pin = *pins_.back();
    const RECT work = WorkArea(MonitorFromRect(&selection, MONITOR_DEFAULTTONEAREST));
    RECT available = work;
    InflateRect(&available, -kPinShadowInset, -kPinShadowInset);
    const RECT fitted = FitImage(image, available);
    const LONG width = fitted.right - fitted.left;
    const LONG height = fitted.bottom - fitted.top;
    if (width <= 0 || height <= 0) {
        pins_.pop_back();
        return E_FAIL;
    }
    pin.scale = std::min(static_cast<double>(width) / image.width(), static_cast<double>(height) / image.height());
    pin.minScale = std::min(0.1, pin.scale);
    try {
        pin.image = std::make_shared<Image>(std::move(image));
    } catch (...) {
        pins_.pop_back();
        return E_OUTOFMEMORY;
    }
    const LONG x = std::clamp(selection.left, available.left, available.right - width);
    const LONG y = std::clamp(selection.top, available.top, available.bottom - height);
    SetLastError(ERROR_SUCCESS);
    const HWND window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED, kPinClass, L"Picolet 贴图",
                                        WS_POPUP, x - kPinShadowInset, y - kPinShadowInset,
                                        width + 2 * kPinShadowInset, height + 2 * kPinShadowInset,
                                        owner, nullptr, instance, &pin);
    HRESULT result = window ? S_OK : LastErrorResult();
    if (window) {
        const bool read = PreferPinReader({pin.image->width(), pin.image->height()}, available);
        result = read ? pin.SetMode(Pin::Mode::Reader, {selection.left, selection.top}, available)
                      : pin.Present({x, y, x + width, y + height});
    }
    if (SUCCEEDED(result)) {
        SetLastError(ERROR_SUCCESS);
        if (!SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW)) {
            result = LastErrorResult();
        }
    }
    if (FAILED(result)) {
        if (window) DestroyWindow(window);
        pins_.pop_back();
    }
    return result;
}

bool PinWindows::Owns(const Image* image, HWND pin) const noexcept {
    return image && pin && std::ranges::any_of(pins_, [&](const auto& item) {
        return item->window == pin && item->image.get() == image;
    });
}

void PinWindows::CloseAll() noexcept {
    for (const auto& pin : pins_) if (pin->window) DestroyWindow(pin->window);
    pins_.clear();
}

}  // namespace picolet
