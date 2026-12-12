#pragma once

#include <picolet/win32.h>

#include <dwmapi.h>

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <string_view>

namespace picolet {

// width、height 是用户指定的实际输出像素，不随窗口 DPI 改变。优先保留 selected 的左上角，
// 只有放不下的轴才整体平移，不能通过裁去右边或底边来满足边界。bounds 是冻结帧的半开范围，
// 可以跨过主屏原点。尺寸非法或整张冻结帧也放不下时返回空矩形，调用方仍保留原选区。
inline RECT ExactSelection(RECT selected, LONG width, LONG height, RECT bounds) noexcept {
    if (width <= 0 || height <= 0 || static_cast<std::int64_t>(bounds.right) - bounds.left < width ||
        static_cast<std::int64_t>(bounds.bottom) - bounds.top < height) return {};
    const LONG left = std::clamp(selected.left, bounds.left, bounds.right - width);
    const LONG top = std::clamp(selected.top, bounds.top, bounds.bottom - height);
    return {left, top, left + width, top + height};
}

namespace precision {

// 桌面壁纸、图标宿主、主副屏任务栏以及系统独立阴影都不应抢占普通窗口的命中。
inline bool IsShellClass(std::wstring_view name) noexcept {
    return name == L"Progman" || name == L"WorkerW" || name == L"Shell_TrayWnd" ||
           name == L"Shell_SecondaryTrayWnd" || name == L"SysShadow";
}

// 系统窗口矩形包含不可见的调整边框，优先使用 DWM 给出的实际画面。落在阴影上的点继续穿透，
// 不能仅凭原始矩形就返回该窗口。DWM 不可用或没有有效边界时才回退至原始窗口范围。
inline RECT VisibleBounds(RECT outer, RECT visible, POINT screen, RECT bounds) noexcept {
    RECT clipped{};
    if (IsRectEmpty(&visible)) visible = outer;
    if (!IntersectRect(&clipped, &visible, &bounds) || !PtInRect(&clipped, screen)) return {};
    return clipped;
}

struct WindowSearch {
    HWND overlay, shell;
    POINT screen;
    RECT bounds, result{};

    // 枚举顶层窗口，不向其他应用发送同步命中消息，避免候选窗口无响应时拖住截图工具。
    // 只按句柄关系排除遮罩及其控件、附属浮窗，同进程的其他窗口仍可以被选中。
    static BOOL CALLBACK Visit(HWND window, LPARAM data) noexcept {
        auto& search = *reinterpret_cast<WindowSearch*>(data);
        if (window == search.overlay || window == search.shell || !IsWindowVisible(window) || IsIconic(window)) return TRUE;
        RECT outer{};
        if (!GetWindowRect(window, &outer) || !PtInRect(&outer, search.screen)) return TRUE;
        if (search.overlay && (IsChild(search.overlay, window) || GetWindow(window, GW_OWNER) == search.overlay))
            return TRUE;
        const auto style = GetWindowLongPtrW(window, GWL_EXSTYLE);
        if (style & WS_EX_TRANSPARENT) return TRUE;
        if (style & WS_EX_LAYERED) {
            BYTE alpha{};
            DWORD flags{};
            if (GetLayeredWindowAttributes(window, nullptr, &alpha, &flags) && (flags & LWA_ALPHA) && !alpha) return TRUE;
        }
        wchar_t name[256]{};
        if (!GetClassNameW(window, name, static_cast<int>(std::size(name))) || IsShellClass(name)) return TRUE;
        DWORD cloaked{};
        if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return TRUE;
        RECT visible{};
        if (FAILED(DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &visible, sizeof(visible)))) visible = {};
        auto candidate = VisibleBounds(outer, visible, search.screen, search.bounds);
        if (IsRectEmpty(&candidate)) return TRUE;

        // 异形窗口的区域以完整窗口左上角为原点。普通矩形未设置区域时 GetWindowRgn 返回 ERROR。
        const UniqueHandle<HRGN, DeleteObject> region(CreateRectRgn(0, 0, 0, 0));
        if (region && GetWindowRgn(window, region.get()) != ERROR) {
            if (!PtInRegion(region.get(), search.screen.x - outer.left, search.screen.y - outer.top)) return TRUE;
            RECT shape{};
            if (GetRgnBox(region.get(), &shape) != ERROR) {
                OffsetRect(&shape, outer.left, outer.top);
                if (!IntersectRect(&candidate, &candidate, &shape)) return TRUE;
            }
        }
        search.result = candidate;
        return FALSE;
    }
};

}  // namespace precision

// 查找冻结帧 bounds 内鼠标所指的最上层可见窗口。screen、bounds 和结果均为桌面物理像素，
// 结果裁到冻结帧，未命中时返回空矩形。仅查询当前线程所在桌面的窗口属性，不重新截图、
// 不隐藏遮罩、也不改变任何窗口的层级或焦点。调用方需在与截图相同的每显示器 DPI 环境中使用。
inline RECT WindowSelection(HWND overlay, POINT screen, RECT bounds) noexcept {
    if (!PtInRect(&bounds, screen)) return {};
    precision::WindowSearch search{overlay, GetShellWindow(), screen, bounds};
    EnumWindows(precision::WindowSearch::Visit, reinterpret_cast<LPARAM>(&search));
    return search.result;
}

}  // namespace picolet
