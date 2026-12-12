#pragma once

#include "precision.h"
#include <picolet/resources/resources.h>

#include <algorithm>
#include <cwchar>
#include <iterator>
#include <limits>

namespace picolet {
namespace precision {

// 对话框只借用栈上的尺寸和几何信息。点击应用且两个字段均合法后才写回 result。
struct SizeRequest {
    RECT anchor{}, bounds{}, result{};
    SIZE initial{}, limit{};

    // ES_NUMBER 仅限制键入，粘贴或程序设置文本仍可能包含其他字符。逐位检查整个输入，
    // 不能把“640px”当成 640，或让超大整数溢出后变成看似有效的选区。
    static LONG Read(HWND dialog, int id, LONG maximum) noexcept {
        const auto edit = GetDlgItem(dialog, id);
        const int count = GetWindowTextLengthW(edit);
        if (count < 1 || count > 10) return 0;
        wchar_t text[12]{};
        if (GetWindowTextW(edit, text, static_cast<int>(std::size(text))) != count) return 0;
        std::int64_t value = 0;
        for (int i = 0; i < count; ++i) {
            if (text[i] < L'0' || text[i] > L'9') return 0;
            value = value * 10 + text[i] - L'0';
            if (value > maximum) return 0;
        }
        return static_cast<LONG>(value);
    }

    static INT_PTR CALLBACK Proc(HWND dialog, UINT message, WPARAM wparam, LPARAM lparam) noexcept {
        if (message == WM_INITDIALOG) {
            const auto* self = reinterpret_cast<SizeRequest*>(lparam);
            SetWindowLongPtrW(dialog, DWLP_USER, lparam);
            SetDlgItemInt(dialog, IDC_SELECTION_WIDTH, self->initial.cx, FALSE);
            SetDlgItemInt(dialog, IDC_SELECTION_HEIGHT, self->initial.cy, FALSE);
            wchar_t tip[128]{};
            std::swprintf(tip, std::size(tip), L"最大 %ld × %ld 像素。靠近屏幕边缘时自动平移选区。",
                          self->limit.cx, self->limit.cy);
            SetDlgItemTextW(dialog, IDC_SELECTION_HINT, tip);
            // 全桌面遮罩可能跨越多屏，不能直接按父窗中心定位。优先在选区左上角的显示器上居中。
            MONITORINFO screen{};
            screen.cbSize = sizeof(screen);
            RECT box{};
            const POINT point{self->anchor.left, self->anchor.top};
            if (GetMonitorInfoW(MonitorFromPoint(point, MONITOR_DEFAULTTONEAREST), &screen) && GetWindowRect(dialog, &box)) {
                const RECT work = screen.rcWork;
                SetWindowPos(dialog, nullptr,
                    work.left + std::max(0L, (work.right - work.left - (box.right - box.left)) / 2),
                    work.top + std::max(0L, (work.bottom - work.top - (box.bottom - box.top)) / 2),
                    0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
            return TRUE;
        }
        if (message == WM_CLOSE || (message == WM_COMMAND && LOWORD(wparam) == IDCANCEL)) {
            EndDialog(dialog, IDCANCEL);
            return TRUE;
        }
        if (message != WM_COMMAND || LOWORD(wparam) != IDOK) return FALSE;
        auto& self = *reinterpret_cast<SizeRequest*>(GetWindowLongPtrW(dialog, DWLP_USER));
        const auto width = Read(dialog, IDC_SELECTION_WIDTH, self.limit.cx);
        const auto height = Read(dialog, IDC_SELECTION_HEIGHT, self.limit.cy);
        if (!width || !height) {
            const HWND edit = GetDlgItem(dialog, !width ? IDC_SELECTION_WIDTH : IDC_SELECTION_HEIGHT);
            wchar_t tip[96]{};
            std::swprintf(tip, std::size(tip), L"%ls请输入 1 到 %ld 之间的整数。", !width ? L"宽度" : L"高度",
                          !width ? self.limit.cx : self.limit.cy);
            SetDlgItemTextW(dialog, IDC_SELECTION_HINT, tip);
            SendMessageW(dialog, WM_NEXTDLGCTL, reinterpret_cast<WPARAM>(edit), TRUE);
            SendMessageW(edit, EM_SETSEL, 0, -1);
            return TRUE;
        }
        self.result = ExactSelection(self.anchor, width, height, self.bounds);
        EndDialog(dialog, IDOK);
        return TRUE;
    }
};

}  // namespace precision

// 在 owner 的 UI 线程显示模态宽高输入框。selected 和 bounds 均为冻结桌面的半开物理像素范围，
// 允许负坐标。保留已有选区左上角与原宽高，尚未框选时以当前鼠标位置为锚，默认 640 × 360，
// 只在整个桌面也放不下时缩小默认值。用户取消、范围无效或对话框创建失败均返回空矩形，
// 由调用方原样保留选区及标注。本函数自身不写历史或读取截图像素。
inline RECT AskSelectionSize(HINSTANCE instance, HWND owner, RECT selected, RECT bounds) noexcept {
    if (IsRectEmpty(&bounds)) return {};
    const auto extent = [](LONG a, LONG b) {
        return static_cast<LONG>(std::min<std::int64_t>(static_cast<std::int64_t>(b) - a,
                                                        std::numeric_limits<LONG>::max()));
    };
    precision::SizeRequest request;
    request.bounds = bounds;
    request.limit = {extent(bounds.left, bounds.right), extent(bounds.top, bounds.bottom)};
    if (IsRectEmpty(&selected)) {
        POINT point{bounds.left, bounds.top};
        GetCursorPos(&point);
        point.x = std::clamp(point.x, bounds.left, bounds.right - 1);
        point.y = std::clamp(point.y, bounds.top, bounds.bottom - 1);
        request.anchor = {point.x, point.y, point.x + 1, point.y + 1};
        request.initial = {std::min(640L, request.limit.cx), std::min(360L, request.limit.cy)};
    } else {
        request.anchor = selected;
        request.initial = {extent(selected.left, selected.right), extent(selected.top, selected.bottom)};
    }
    const auto result = DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_SELECTION_SIZE), owner,
                                       precision::SizeRequest::Proc, reinterpret_cast<LPARAM>(&request));
    return result == IDOK ? request.result : RECT{};
}

}  // namespace picolet
