#pragma once

#include <picolet/resources/resources.h>
#include <picolet/win32.h>

#include <algorithm>
#include <cstring>
#include <vector>

namespace picolet {

// 设置对话框保留模板中的父子关系与 Tab 顺序。上半部控件在视窗内移动，
// 状态、恢复默认、保存、取消和版本始终贴近客户区底边。所有操作均在对话框线程执行。
class SettingsLayout {
public:
    // WM_INITDIALOG 完成初始内容设置后调用一次。读取系统按模板创建的真实控件矩形与字体，
    // 后续每次换屏都从这份基准换算，避免重复取整导致间距漂移。work 为桌面物理坐标。
    // paths 为 true 表示路径详情页：两框各自滚动，整窗缩放到工作区内，不再嵌套一条滚动条。
    bool Initialize(HWND dialog, RECT work, bool paths = false) noexcept {
        RECT client{};
        if (dialog_ || !dialog || IsRectEmpty(&work) || !GetClientRect(dialog, &client) || IsRectEmpty(&client))
            return false;
        baseDpi_ = GetDpiForWindow(dialog);
        if (!baseDpi_) return false;
        paths_ = paths;
        // 两种窗口均使用模板的原始控件矩形手动适配，避免系统再次缩放子控件。
        if (const auto procedure = GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetDialogDpiChangeBehavior")) {
            using DisableAutomaticLayout = BOOL (WINAPI*)(HWND, DWORD, DWORD);
            DisableAutomaticLayout disable{};
            static_assert(sizeof(disable) == sizeof(procedure));
            std::memcpy(&disable, &procedure, sizeof(disable));
            constexpr DWORD disableAll = 1;
            disable(dialog, disableAll, disableAll);
        }
        baseSize_ = {client.right, client.bottom};
        const auto font = reinterpret_cast<HFONT>(SendMessageW(dialog, WM_GETFONT, 0, 0));
        if (font) GetObjectW(font, sizeof(baseFont_), &baseFont_);
        try {
            for (HWND child = GetWindow(dialog, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
                RECT rect{};
                if (!GetWindowRect(child, &rect)) return false;
                MapWindowPoints(nullptr, dialog, reinterpret_cast<POINT*>(&rect), 2);
                const int id = GetDlgCtrlID(child);
                if (id == IDC_SHORTCUT_STATUS) footerTop_ = rect.top;
                const bool fixed = !paths_ && (id == IDC_SHORTCUT_STATUS || id == IDC_SHORTCUT_RESTORE ||
                                               id == IDOK || id == IDCANCEL || id == IDC_APP_VERSION);
                items_.push_back({child, rect, fixed});
            }
        } catch (...) { return false; }
        if (!paths_ && (footerTop_ <= 0 || footerTop_ >= baseSize_.cy)) return false;
        dialog_ = dialog;
        if (!paths_) ShowWindow(GetDlgItem(dialog_, IDC_STARTUP_PATHS), details_ ? SW_SHOWNOACTIVATE : SW_HIDE);
        Fit(work, baseDpi_);
        return page_ > 0;
    }

    // 正常登记时让说明占用整行。需要核对新旧位置时才显示按钮，状态文字缩至其左侧。
    // 可在首次初始化前调用，也可在保存失败、重新读取启动项后切换，保留当前滚动位置。
    void StartupDetails(bool visible) noexcept {
        if (details_ == visible) return;
        details_ = visible;
        if (!dialog_ || paths_) return;
        ShowWindow(GetDlgItem(dialog_, IDC_STARTUP_PATHS), visible ? SW_SHOWNOACTIVATE : SW_HIDE);
        Place(false);
    }

    // 根据目标显示器的工作区与有效 DPI 重排。调用方已关闭系统对话框自动重排。
    // 滚动条占用的宽度另计；极窄工作区按实际客户区宽度等比缩小字号和间距。
    void Fit(RECT work, UINT dpi) noexcept {
        if (!dialog_ || !dpi || fitting_ || IsRectEmpty(&work)) return;
        fitting_ = true;
        RECT frame{};
        const auto style = static_cast<DWORD>(GetWindowLongPtrW(dialog_, GWL_STYLE)) & ~WS_VSCROLL;
        const auto extended = static_cast<DWORD>(GetWindowLongPtrW(dialog_, GWL_EXSTYLE));
        AdjustWindowRectExForDpi(&frame, style, FALSE, extended, dpi);
        const LONG borderX = frame.right - frame.left, borderY = frame.bottom - frame.top;
        const LONG availableX = work.right - work.left, availableY = work.bottom - work.top;
        const LONG naturalWidth = MulDiv(baseSize_.cx, dpi, baseDpi_);
        const LONG naturalHeight = MulDiv(baseSize_.cy, dpi, baseDpi_);
        const bool scroll = !paths_ && naturalHeight + borderY > availableY;
        const LONG bar = scroll ? GetSystemMetricsForDpi(SM_CXVSCROLL, dpi) : 0;
        const LONG width = std::min(availableX, naturalWidth + borderX + bar);
        const LONG height = std::min(availableY, naturalHeight + borderY);
        ShowScrollBar(dialog_, SB_VERT, scroll);
        SetWindowPos(dialog_, nullptr, work.left + (availableX - width) / 2, work.top + (availableY - height) / 2,
                     width, height, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
        RECT client{};
        GetClientRect(dialog_, &client);
        // 保证即便工作区高度极小，固定区上方仍能完整显示一行按键。
        const LONG minHeight = paths_ ? baseSize_.cy : baseSize_.cy - footerTop_ + Dip(60, baseDpi_);
        const LONG scale = std::max(1L, std::min<LONG>({static_cast<LONG>(dpi),
            MulDiv(client.right, baseDpi_, baseSize_.cx), MulDiv(client.bottom, baseDpi_, minHeight)}));
        const auto y = [&](LONG value) { return paths_ ? MulDiv(value, client.bottom, baseSize_.cy)
                                                       : MulDiv(value, scale, baseDpi_); };
        const auto x = [&](LONG value) { return MulDiv(value, client.right, baseSize_.cx); };
        const LONG shift = client.bottom - y(baseSize_.cy);
        const LONG content = paths_ ? client.bottom : y(footerTop_) - Dip(6, scale);
        page_ = std::max(1L, content + shift);
        maximum_ = std::max(0L, content - page_);
        position_ = std::clamp<LONG>(MulDiv(position_, scale, dpi_), 0, maximum_);
        dpi_ = scale;
        for (auto& item : items_) {
            const RECT source = item.original;
            item.bounds = {x(source.left), y(source.top), x(source.right), y(source.bottom)};
            if (GetDlgCtrlID(item.window) == IDC_STARTUP_PATHS) statusRight_ = item.bounds.right;
            if (item.fixed) OffsetRect(&item.bounds, 0, shift);
        }
        ChangeFont();
        SCROLLINFO info{sizeof(info), SIF_RANGE | SIF_PAGE | SIF_POS, 0,
                        static_cast<int>(maximum_ + page_ - 1), static_cast<UINT>(page_), position_, 0};
        SetScrollInfo(dialog_, SB_VERT, &info, TRUE);
        Place(true);
        fitting_ = false;
        Reveal(GetFocus());
    }

    // 处理对话框本身的 WM_VSCROLL。拖动滚动块时读取完整的跟踪位置，避免消息高位截断。
    void Scroll(UINT code) noexcept {
        const int line = Dip(24, dpi_);
        const int jump = std::max(line, page_ - line);
        switch (code) {
        case SB_LINEUP: MoveTo(position_ - line); break;
        case SB_LINEDOWN: MoveTo(position_ + line); break;
        case SB_PAGEUP: MoveTo(position_ - jump); break;
        case SB_PAGEDOWN: MoveTo(position_ + jump); break;
        case SB_TOP: MoveTo(0); break;
        case SB_BOTTOM: MoveTo(maximum_); break;
        case SB_THUMBTRACK: case SB_THUMBPOSITION: {
            SCROLLINFO info{};
            info.cbSize = sizeof(info);
            info.fMask = SIF_TRACKPOS;
            if (GetScrollInfo(dialog_, SB_VERT, &info)) MoveTo(info.nTrackPos);
            break;
        }
        default: break;
        }
    }

    // 保留高分辨率滚轮不足一格的余量，遵守系统的滚动行数和整页滚动设置。
    void Wheel(int delta) noexcept {
        if (!maximum_) return;
        wheel_ += delta;
        const int ticks = wheel_ / WHEEL_DELTA;
        wheel_ %= WHEEL_DELTA;
        if (!ticks) return;
        UINT lines = 3;
        SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
        const int step = lines == WHEEL_PAGESCROLL ? page_ : Dip(24, dpi_) * static_cast<int>(std::min(lines, 100u));
        MoveTo(position_ - ticks * step);
    }

    // Tab、Shift+Tab 或程序设置焦点时，只做足以看清该控件的最小滚动。固定区不改变滚动位置。
    void Reveal(HWND child) noexcept {
        if (!child || !maximum_ || fitting_) return;
        for (const auto& item : items_) {
            if (item.window != child || item.fixed) continue;
            const int gap = Dip(5, dpi_);
            if (item.bounds.top < position_ + gap) MoveTo(item.bounds.top - gap);
            else if (item.bounds.bottom > position_ + page_ - gap) MoveTo(item.bounds.bottom - page_ + gap);
            return;
        }
    }

private:
    struct Item {
        HWND window;
        RECT original;
        bool fixed;
        RECT bounds{};
        bool clipped = false;
    };

    void ChangeFont() noexcept {
        if (font_ && fontDpi_ == dpi_) return;
        LOGFONTW font = baseFont_;
        font.lfHeight = MulDiv(font.lfHeight, dpi_, baseDpi_);
        font.lfWidth = MulDiv(font.lfWidth, dpi_, baseDpi_);
        HFONT next = font.lfHeight ? CreateFontIndirectW(&font) : CreateUiFont(dpi_);
        if (!next) return;
        for (const auto& item : items_)
            SendMessageW(item.window, WM_SETFONT, reinterpret_cast<WPARAM>(next), FALSE);
        font_.reset(next);
        fontDpi_ = dpi_;
    }

    void MoveTo(int position) noexcept {
        const auto next = std::clamp(position, 0, maximum_);
        if (fitting_ || position_ == next) return;
        position_ = next;
        SetScrollPos(dialog_, SB_VERT, position_, TRUE);
        Place(false);
    }

    // 使用子窗口局部坐标裁剪。完全滚出视窗时使用空区域，保留 WS_VISIBLE、可用状态与 Tab 顺序。
    // 一批控件全部定位后再重绘，避免组框和文本移过固定按钮的过程中产生残影。
    void Place(bool includeFooter) noexcept {
        for (auto& item : items_) {
            if (item.fixed && !includeFooter) continue;
            RECT box = item.bounds;
            if (!details_ && statusRight_ && GetDlgCtrlID(item.window) == IDC_STARTUP_STATUS)
                box.right = statusRight_;
            if (!item.fixed) OffsetRect(&box, 0, -position_);
            const LONG width = box.right - box.left, height = box.bottom - box.top;
            // 完全不可见时同时将控件移出客户区，即使系统无法创建区域也不会截获底部操作。
            const LONG top = !item.fixed && box.top >= page_ ? -height - 1 : box.top;
            SetWindowPos(item.window, nullptr, box.left, top, width, height,
                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW | SWP_NOCOPYBITS);
            if (!item.fixed && (box.top < 0 || box.bottom > page_)) {
                const LONG first = std::clamp(-box.top, 0L, height);
                const LONG last = std::clamp<LONG>(page_ - box.top, 0, height);
                const HRGN region = CreateRectRgn(0, first, width, last);
                if (region && SetWindowRgn(item.window, region, FALSE)) item.clipped = true;
                else if (region) DeleteObject(region);
            } else if (item.clipped && SetWindowRgn(item.window, nullptr, FALSE)) {
                item.clipped = false;
            }
        }
        RedrawWindow(dialog_, nullptr, nullptr, RDW_ERASE | RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
    }

    HWND dialog_ = nullptr;
    std::vector<Item> items_;
    SIZE baseSize_{};
    LOGFONTW baseFont_{};
    FontHandle font_;
    UINT baseDpi_ = USER_DEFAULT_SCREEN_DPI, dpi_ = USER_DEFAULT_SCREEN_DPI, fontDpi_ = 0;
    LONG footerTop_ = 0, statusRight_ = 0;
    int position_ = 0, page_ = 0, maximum_ = 0, wheel_ = 0;
    bool fitting_ = false, paths_ = false, details_ = false;
};

}  // namespace picolet
