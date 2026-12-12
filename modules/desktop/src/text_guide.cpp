#include <picolet/desktop/overlay.h>

#include <algorithm>
#include <climits>

namespace picolet {
namespace {

constexpr COLORREF kMarker = RGB(29, 91, 219);

// 使用当前设备上下文的系统画刷填充客户区矩形。由调用方统一恢复绘图状态。
void Block(HDC dc, RECT rect, COLORREF color) noexcept {
    SetDCBrushColor(dc, color);
    FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}

// 定位线用白色外沿衬底，浅色页面与深色图片上都能辨认。长宽已换算到屏幕像素。
void Corner(HDC dc, RECT horizontal, RECT vertical) noexcept {
    for (auto halo : {horizontal, vertical}) {
        InflateRect(&halo, 1, 1);
        Block(dc, halo, RGB(255, 255, 255));
    }
    Block(dc, horizontal, kMarker);
    Block(dc, vertical, kMarker);
}

// 仅边界相邻不算遮挡。需要留出间距时由调用方预先扩展保护区域。
bool Overlap(RECT a, RECT b) noexcept {
    RECT hit{};
    return IntersectRect(&hit, &a, &b) != FALSE;
}

}  // namespace

void SelectionOverlay::InvalidateTextPanel() const noexcept {
    for (const auto rect : {textPanel_, textBadge_})
        if (!IsRectEmpty(&rect)) InvalidateRect(window_, &rect, FALSE);
}

void SelectionOverlay::LayoutText() noexcept {
    if (!textEdit_) return;
    const auto measured = AnnotationTextBounds(draft_);
    // 改字前可能又裁过图。沿用原有换行规则，只给成品中仍然可见的部分画角标。
    RECT clipped{};
    textGuide_ = IntersectRect(&clipped, &measured, &selection_) ? ToClient(clipped) : RECT{};
    if (composingText_) return;

    RECT work = viewport_.canvas;
    if (!editorMode_) {
        MONITORINFO screen{};
        screen.cbSize = sizeof(screen);
        RECT bounds = frame_->bounds;
        if (GetMonitorInfoW(MonitorFromPoint(draft_.first, MONITOR_DEFAULTTONEAREST), &screen))
            IntersectRect(&bounds, &frame_->bounds, &screen.rcWork);
        work = ToClient(IsRectEmpty(&bounds) ? frame_->bounds : bounds);
    }
    if (IsRectEmpty(&work)) return;
    if (textDpi_ != dpi_ || !textFont_) {
        if (const auto font = CreateUiFont(dpi_)) {
            SendMessageW(textEdit_, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
            textFont_.reset(font);
            textDpi_ = dpi_;
        }
    }

    const LONG gap = std::max(1, Dip(10, dpi_));
    const LONG w = std::min<LONG>(Dip(268, dpi_), work.right - work.left);
    const LONG h = std::min<LONG>(Dip(80, dpi_), work.bottom - work.top);
    RECT visible{};
    if (!IntersectRect(&visible, &textGuide_, &work)) {
        const auto point = ToClient({draft_.first.x, draft_.first.y, draft_.first.x + 1, draft_.first.y + 1});
        visible = point;
    }
    const LONG x = visible.left, y = visible.top;
    RECT protectedArea = visible;
    InflateRect(&protectedArea, gap, gap);
    const auto selected = ToClient(selection_);
    // 优先在落点正上方。若位置不够，再试左右及下方，避免小选区把输入框推到屏幕一角。
    RECT best{};
    int lowest = INT_MAX;
    const auto consider = [&](LONG left, LONG top) {
        left = std::clamp(left, work.left, work.right - w);
        top = std::clamp(top, work.top, work.bottom - h);
        const RECT box{left, top, left + w, top + h};
        RECT padded = box;
        InflateRect(&padded, gap / 2, gap / 2);
        int score = toolbar_.Overlaps(box) ? 20 : toolbar_.Overlaps(padded) ? 2 : 0;
        if (Overlap(box, selected)) ++score;
        if (Overlap(box, protectedArea)) score += 40;
        if (PtInRect(&box, {x, y})) score += 100;
        if (score < lowest) { lowest = score; best = box; }
    };
    // 文本每次变化都可更新角标，但只在新内容真的被挡住时才移动输入框。
    if (!IsRectEmpty(&textPanel_) && textPanel_.right - textPanel_.left == w &&
        textPanel_.bottom - textPanel_.top == h && textPanel_.left >= work.left && textPanel_.top >= work.top &&
        textPanel_.right <= work.right && textPanel_.bottom <= work.bottom &&
        !Overlap(textPanel_, protectedArea) && !toolbar_.Overlaps(textPanel_)) best = textPanel_;
    else {
        consider(x - gap, y - h - gap);
        consider(x - w - gap, y - gap);
        consider(visible.right + gap, y - gap);
        consider(x - gap, visible.bottom + gap);
        consider(x - gap, selected.top - h - gap);
        // 尺寸标签可能恰好占据选区上沿。沿落点上方继续找空位，不让面板跳到屏幕角落。
        for (LONG top = std::min(y, selected.top) - h - 2 * gap; lowest && top > work.top; top -= gap)
            consider(x - gap, top);
        consider(x - gap, work.top);
        consider(x - gap, selected.bottom + gap);
        consider(selected.right + gap, y - gap);
        consider(selected.left - w - gap, y - gap);
        consider(work.left, work.top);
        consider(work.right - w, work.bottom - h);
    }

    // 提示牌只在尚未输入文字时出现。把它紧贴蓝色定位线，不够放时仍保留定位线。
    RECT badge{};
    if (draft_.text.empty() && PtInRect(&work, {x, y})) {
        const LONG bw = Dip(66, dpi_), bh = Dip(22, dpi_);
        const LONG top = (y + visible.bottom - bh) / 2;
        for (const POINT point : {POINT{x + gap, top}, POINT{x - bw - gap, top},
                                  POINT{x, y - gap - bh}, POINT{x, visible.bottom + gap}}) {
            const RECT box{point.x, point.y, point.x + bw, point.y + bh};
            if (box.left < work.left || box.right > work.right || box.top < work.top || box.bottom > work.bottom ||
                Overlap(box, best) || toolbar_.Overlaps(box)) continue;
            badge = box;
            break;
        }
    }
    const bool move = !EqualRect(&best, &textPanel_);
    if (!move && EqualRect(&badge, &textBadge_)) return;
    InvalidateTextPanel();
    textBadge_ = badge;
    textPanel_ = best;
    if (move) {
        const LONG pad = std::min<LONG>(Dip(6, dpi_), (w - 1) / 2);
        const LONG heading = h >= Dip(48, dpi_) ? Dip(26, dpi_) : 0;
        SetWindowPos(textEdit_, HWND_TOP, best.left + pad, best.top + heading, w - 2 * pad,
                     std::max(1L, h - heading - pad), SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    InvalidateTextPanel();
}

void SelectionOverlay::PaintTextGuide(HDC dc) const noexcept {
    if (!textEdit_ || busy_ || closing_) return;
    const int saved = SaveDC(dc);
    if (!saved) return;
    if (editorMode_) {
        const auto& canvas = viewport_.canvas;
        IntersectClipRect(dc, canvas.left, canvas.top, canvas.right, canvas.bottom);
    }
    if (textFont_) SelectObject(dc, textFont_.get());
    SetBkMode(dc, TRANSPARENT);
    const LONG thickness = std::max(2, Dip(2, dpi_));
    if (!IsRectEmpty(&textGuide_)) {
        const auto& box = textGuide_;
        if (draft_.text.empty()) {
            // 起线的左上端就是实际点击的原图像素。缩小到一行只有几像素时保留醒目端点。
            const LONG arm = Dip(6, dpi_);
            Corner(dc, {box.left, box.top, box.left + arm, box.top + thickness},
                       {box.left, box.top, box.left + thickness, box.bottom});
            if (!IsRectEmpty(&textBadge_)) {
                Block(dc, textBadge_, kMarker);
                SetTextColor(dc, RGB(255, 255, 255));
                RECT label = textBadge_;
                DrawTextW(dc, L"文字起点", -1, &label, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }
        } else {
            // 角标位于文字排版框之外，保留字形、下划线和实际背景，不改变出图颜色。
            RECT outer = box;
            InflateRect(&outer, Dip(3, dpi_), Dip(3, dpi_));
            const LONG dx = std::min<LONG>(Dip(8, dpi_), (outer.right - outer.left) / 2);
            const LONG dy = std::min<LONG>(Dip(8, dpi_), (outer.bottom - outer.top) / 2);
            for (const bool right : {false, true}) for (const bool bottom : {false, true}) {
                const auto x = right ? outer.right - thickness : outer.left;
                const auto y = bottom ? outer.bottom - thickness : outer.top;
                const auto left = right ? outer.right - dx : outer.left;
                const auto top = bottom ? outer.bottom - dy : outer.top;
                Corner(dc, {left, y, left + dx, y + thickness}, {x, top, x + thickness, top + dy});
            }
        }
    }

    if (!IsRectEmpty(&textPanel_) && RectVisible(dc, &textPanel_)) {
        Block(dc, textPanel_, kMarker);
        RECT panel = textPanel_;
        InflateRect(&panel, -1, -1);
        Block(dc, panel, GetSysColor(COLOR_WINDOW));
        if (panel.bottom - panel.top >= Dip(48, dpi_) - 2) {
            panel.bottom = panel.top + Dip(22, dpi_);
            Block(dc, panel, RGB(233, 241, 255));
            InflateRect(&panel, -Dip(7, dpi_), 0);
            SetTextColor(dc, kMarker);
            DrawTextW(dc, L"输入文字", -1, &panel, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            if (panel.right - panel.left >= Dip(225, dpi_)) {
                SetTextColor(dc, RGB(49, 69, 104));
                DrawTextW(dc, L"Ctrl+Enter 确定   Esc 取消", -1, &panel, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
            }
        }
    }
    RestoreDC(dc, saved);
}

}  // namespace picolet
