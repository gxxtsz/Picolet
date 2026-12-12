#include <picolet/capture/capture_edit.h>

#include <picolet/win32.h>

#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <limits>
#include <type_traits>
#include <utility>

namespace picolet {
namespace {

using PenHandle = UniqueHandle<HPEN, DeleteObject>;

constexpr int kMosaicBlock = 12;
constexpr LONG kTile = 256;
constexpr UINT kTextFlags = DT_LEFT | DT_TOP | DT_WORDBREAK | DT_NOPREFIX;
constexpr std::uint32_t kOpaque = 0xff000000u;

LONG ShiftEdge(LONG start, LONG delta, LONG low, LONG high) noexcept {
    return static_cast<LONG>(std::clamp<std::int64_t>(static_cast<std::int64_t>(start) + delta, low, high));
}

RECT DragBounds(POINT first, POINT last) noexcept {
    return {std::min(first.x, last.x), std::min(first.y, last.y),
            std::max(first.x, last.x) + 1, std::max(first.y, last.y) + 1};
}

bool SolidShape(const Annotation& mark) noexcept {
    return mark.tool == EditTool::Redact || (mark.filled && (mark.tool == EditTool::Rectangle || mark.tool == EditTool::Ellipse));
}

bool Freehand(EditTool tool) noexcept {
    return tool == EditTool::Pen || tool == EditTool::Highlighter;
}

RECT NumberBox(const Annotation& mark) noexcept {
    const auto radius = std::max(10, (mark.textSize * 2 + 2) / 3);
    return {mark.first.x - radius, mark.first.y - radius, mark.first.x + radius + 1, mark.first.y + radius + 1};
}

const wchar_t* MarkLabel(EditTool tool) noexcept {
    switch (tool) {
    case EditTool::Rectangle: return L"矩形";
    case EditTool::Ellipse: return L"椭圆";
    case EditTool::Line: return L"直线";
    case EditTool::Arrow: return L"箭头";
    case EditTool::Pen: return L"画笔";
    case EditTool::Text: return L"文字";
    case EditTool::Mosaic: return L"马赛克";
    case EditTool::Number: return L"序号";
    case EditTool::Highlighter: return L"荧光笔";
    case EditTool::Redact: return L"遮挡";
    default: return L"标注";
    }
}

// 修改合成图或截断重做分支前，为即将写入的位置预留容量。已有重做记录时直接复用其容量。
template<class T>
bool ReserveEntry(std::vector<T>& entries, std::size_t index) noexcept {
    if (index < entries.capacity()) return true;
    if (index == entries.max_size()) return false;
    try {
        entries.reserve(index + std::min(entries.max_size() - index, std::max<std::size_t>(1, index)));
        return true;
    } catch (...) {
        return false;
    }
}

// 定位提示和成品共用排版规则。只在界面定位时测量空草稿的首字，历史中的空文字仍然没有笔画。
RECT TextBounds(const Annotation& mark, bool locate = false) noexcept {
    if (mark.text.empty() && !locate) return {};
    RECT rect{mark.first.x, mark.first.y, mark.clip.right, mark.clip.bottom};
    if (IsRectEmpty(&rect) || IsRectEmpty(&mark.clip)) return {};
    // 必须先用从落点到右边界的完整宽度排版，再按 clip 裁剪，否则移动到左边界外会改变换行。
    RECT measured = rect;
    const int size = std::clamp(mark.textSize, 1, 256);
    bool valid = false;
    const MemoryDc dc(CreateCompatibleDC(nullptr));
    const FontHandle font(CreateAnnotationFont(size));
    if (dc && font && mark.text.size() <= static_cast<std::size_t>(INT_MAX)) {
        const auto old = SelectObject(dc.get(), font.get());
        if (old && old != HGDI_ERROR) {
            const auto* text = mark.text.empty() ? L"中" : mark.text.c_str();
            const int count = mark.text.empty() ? 1 : static_cast<int>(mark.text.size());
            valid = DrawTextW(dc.get(), text, count, &measured, kTextFlags | DT_CALCRECT) != 0;
            SelectObject(dc.get(), old);
        }
    }
    if (valid && (!locate || !IsRectEmpty(&measured))) {
        rect = measured;
    } else if (locate) {
        // 测量失败时只提示约一个字的位置。历史重绘仍保留完整候选范围，避免漏掉后续笔画。
        rect.right = ShiftEdge(rect.left, size, rect.left, rect.right);
        rect.bottom = ShiftEdge(rect.top, size, rect.top, rect.bottom);
    }
    IntersectRect(&rect, &rect, &mark.clip);
    return rect;
}

RECT InkBounds(const Annotation& mark) noexcept {
    if (mark.tool == EditTool::Pixels) {
        RECT bounds{};
        for (const auto& fragment : mark.fragments) UnionRect(&bounds, &bounds, &fragment.bounds);
        return bounds;
    }
    RECT rect = DragBounds(mark.first, mark.last);
    if (mark.tool == EditTool::Number) {
        rect = NumberBox(mark);
    } else if (mark.tool == EditTool::Text) {
        rect = TextBounds(mark);
        if (IsRectEmpty(&rect)) return {};
        // 保留字体抗锯齿和斜向笔画可能超出字符宽度的少量边缘，再按原范围裁剪。
        InflateRect(&rect, 2, 2);
    } else if (mark.tool != EditTool::Mosaic && !SolidShape(mark)) {
        for (const auto point : mark.path) {
            rect.left = std::min(rect.left, point.x);
            rect.top = std::min(rect.top, point.y);
            rect.right = std::max(rect.right, point.x + 1);
            rect.bottom = std::max(rect.bottom, point.y + 1);
        }
        const int pad = mark.tool == EditTool::Arrow ? 2 * std::max(12, 4 * mark.width) + mark.width : mark.width + 2;
        InflateRect(&rect, pad, pad);
    }
    IntersectRect(&rect, &rect, &mark.clip);
    return rect;
}

// 绘制与选中外框使用相同的箭头端点，避免短箭头或斜箭头的选择范围偏移。
std::array<POINT, 3> ArrowHead(const Annotation& mark) noexcept {
    const double dx = static_cast<double>(mark.last.x) - mark.first.x;
    const double dy = static_cast<double>(mark.last.y) - mark.first.y;
    const double length = std::hypot(dx, dy);
    if (!length) return {mark.last, mark.last, mark.last};
    const double head = std::min(length * 0.45, static_cast<double>(std::max(12, 4 * mark.width)));
    const auto endpoint = [&](double side) -> POINT {
        return {static_cast<LONG>(std::lround(mark.last.x - (dx + side * dy) * head / length)),
                static_cast<LONG>(std::lround(mark.last.y - (dy - side * dx) * head / length))};
    };
    return {endpoint(0.5), mark.last, endpoint(-0.5)};
}

// 固定圆心，按位数缩小数字以留出边距。命中检测只画实心圆，数字部分也可供用户拖动。
bool DrawNumber(HDC dc, const Annotation& mark, bool probe) noexcept {
    auto box = NumberBox(mark);
    const auto color = probe ? RGB(255, 255, 255) : mark.color;
    SetDCBrushColor(dc, color);
    if (!SelectObject(dc, GetStockObject(DC_BRUSH)) || !SelectObject(dc, GetStockObject(NULL_PEN)) ||
        !Ellipse(dc, box.left, box.top, box.right, box.bottom)) return false;
    if (probe) return true;
    wchar_t value[16]{};
    const auto digits = std::swprintf(value, std::size(value), L"%d", mark.number);
    if (digits <= 0) return false;
    const int diameter = box.right - box.left;
    const int size = std::min(mark.textSize, diameter * 5 / (4 * digits));
    const FontHandle font(CreateFontW(-size, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                      DEFAULT_PITCH, L"Segoe UI"));
    if (!font) return false;
    const auto previous = SelectObject(dc, font.get());
    if (!previous || previous == HGDI_ERROR) return false;
    const int light = 299 * GetRValue(color) + 587 * GetGValue(color) + 114 * GetBValue(color);
    SetTextColor(dc, light >= 145000 ? RGB(0, 0, 0) : RGB(255, 255, 255));
    SetBkMode(dc, TRANSPARENT);
    const auto result = DrawTextW(dc, value, digits, &box, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
    SelectObject(dc, previous);
    return result != 0;
}

bool DrawHighlighter(HDC dc, const Annotation& mark) noexcept;

bool DrawMark(HDC dc, const Annotation& mark, POINT origin, bool probe = false) noexcept {
    const int saved = SaveDC(dc);
    if (!saved) return false;
    const auto color = probe ? RGB(255, 255, 255) : mark.color;
    OffsetViewportOrgEx(dc, -origin.x, -origin.y, nullptr);
    const int clip = IntersectClipRect(dc, mark.clip.left, mark.clip.top, mark.clip.right, mark.clip.bottom);
    bool ok = clip != ERROR;
    if (clip != ERROR && clip != NULLREGION) {
        if (mark.tool == EditTool::Number || (mark.tool == EditTool::Highlighter && !probe)) {
            ok = mark.tool == EditTool::Number ? DrawNumber(dc, mark, probe) : DrawHighlighter(dc, mark);
            RestoreDC(dc, saved);
            return ok;
        }
        if (mark.tool == EditTool::Text) {
            const FontHandle font(CreateAnnotationFont(mark.textSize));
            if (font && SelectObject(dc, font.get())) {
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, color);
                RECT rect{mark.first.x, mark.first.y, mark.clip.right, mark.clip.bottom};
                // 草稿和成品都从实际落点排版。底部不足一行时按像素裁剪，
                // 不使用会隐藏末尾残行的 DT_EDITCONTROL，否则靠近底边的标注可能整行消失。
                ok = DrawTextW(dc, mark.text.c_str(), static_cast<int>(mark.text.size()), &rect, kTextFlags) != 0;
            } else {
                ok = false;
            }
            RestoreDC(dc, saved);
            return ok;
        }
        if (Freehand(mark.tool) && mark.path.size() <= 1) {
            const BrushHandle dot(CreateSolidBrush(color));
            if (dot && SelectObject(dc, dot.get()) && SelectObject(dc, GetStockObject(NULL_PEN))) {
                const LONG x = mark.first.x - mark.width / 2;
                const LONG y = mark.first.y - mark.width / 2;
                ok = Ellipse(dc, x, y, x + mark.width + 1, y + mark.width + 1) != FALSE;
            } else {
                ok = false;
            }
            RestoreDC(dc, saved);
            return ok;
        }

        if (SolidShape(mark)) {
            const BrushHandle fill(CreateSolidBrush(color));
            const RECT rect = DragBounds(mark.first, mark.last);
            ok = fill && SelectObject(dc, fill.get()) && SelectObject(dc, GetStockObject(NULL_PEN));
            if (ok && mark.tool == EditTool::Redact) ok = FillRect(dc, &rect, fill.get()) != 0;
            else if (ok) {
                ok = mark.tool == EditTool::Rectangle
                    ? Rectangle(dc, rect.left, rect.top, rect.right, rect.bottom) != FALSE
                    : Ellipse(dc, rect.left, rect.top, rect.right, rect.bottom) != FALSE;
            }
            RestoreDC(dc, saved);
            return ok;
        }

        const LOGBRUSH style{BS_SOLID, color, 0};
        const PenHandle pen(mark.tool == EditTool::Mosaic
            ? CreatePen(PS_DOT, 1, RGB(245, 245, 245))
            : ExtCreatePen(PS_GEOMETRIC | PS_SOLID | PS_ENDCAP_ROUND | PS_JOIN_ROUND, mark.width, &style, 0, nullptr));
        if (pen && SelectObject(dc, pen.get()) && SelectObject(dc, GetStockObject(NULL_BRUSH))) {
            if (mark.tool == EditTool::Mosaic) SetBkMode(dc, TRANSPARENT);
            const RECT rect = DragBounds(mark.first, mark.last);
            switch (mark.tool) {
            case EditTool::Rectangle:
            case EditTool::Mosaic:
                ok = Rectangle(dc, rect.left, rect.top, rect.right, rect.bottom) != FALSE;
                break;
            case EditTool::Ellipse:
                ok = Ellipse(dc, rect.left, rect.top, rect.right, rect.bottom) != FALSE;
                break;
            case EditTool::Line: {
                const POINT points[]{mark.first, mark.last};
                ok = Polyline(dc, points, 2) != FALSE;
                break;
            }
            case EditTool::Pen:
            case EditTool::Highlighter:
                ok = Polyline(dc, mark.path.data(), static_cast<int>(mark.path.size())) != FALSE;
                break;
            case EditTool::Arrow: {
                if (mark.first.x != mark.last.x || mark.first.y != mark.last.y) {
                    const POINT shaft[]{mark.first, mark.last};
                    const auto tip = ArrowHead(mark);
                    ok = Polyline(dc, shaft, 2) && Polyline(dc, tip.data(), 3);
                }
                break;
            }
            default:
                break;
            }
        } else {
            ok = false;
        }
        RestoreDC(dc, saved);
        return ok;
    }
    RestoreDC(dc, saved);
    return ok;
}

// 一整笔先画成黑底白色的覆盖掩码，再统一叠加 102/255 的颜色。折返、交叉和接头
// 都只混色一次。仅分配当前块或当前可见草稿所占的设备像素，不随整张长图高度增长。
bool DrawHighlighter(HDC dc, const Annotation& mark) noexcept {
    RECT visible{};
    const RECT ink = InkBounds(mark);
    if (GetClipBox(dc, &visible) == ERROR) return false;
    if (!IntersectRect(&visible, &visible, &ink)) return true;
    POINT bounds[]{{visible.left, visible.top}, {visible.right, visible.bottom}};
    POINT origin{};
    XFORM transform{1, 0, 0, 1, 0, 0};
    if (!LPtoDP(dc, bounds, 2) || !GetViewportOrgEx(dc, &origin) ||
        (GetGraphicsMode(dc) == GM_ADVANCED && !GetWorldTransform(dc, &transform))) return false;
    const auto width = bounds[1].x - bounds[0].x, height = bounds[1].y - bounds[0].y;
    if (width <= 0 || height <= 0) return true;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    const BitmapHandle bitmap(CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0));
    const MemoryDc mask(CreateCompatibleDC(dc));
    if (!bitmap || !bits || !mask || !SelectObject(mask.get(), bitmap.get())) return false;
    const auto count = static_cast<std::size_t>(width) * height;
    auto* pixels = static_cast<std::uint32_t*>(bits);
    std::fill_n(pixels, count, 0u);
    // 长图草稿的世界变换含缩放和平移。掩码使用同一变换，绘制后以设备像素一对一混合。
    if (!SetGraphicsMode(mask.get(), GM_ADVANCED) || !SetWorldTransform(mask.get(), &transform) ||
        !DrawMark(mask.get(), mark, {bounds[0].x - origin.x, bounds[0].y - origin.y}, true) ||
        !GdiFlush()) return false;
    const auto solid = kOpaque | RGB(GetBValue(mark.color), GetGValue(mark.color), GetRValue(mark.color));
    for (std::size_t i = 0; i < count; ++i) if (pixels[i]) pixels[i] = solid;
    if (!ModifyWorldTransform(mask.get(), nullptr, MWT_IDENTITY) || !SetGraphicsMode(dc, GM_ADVANCED) ||
        !ModifyWorldTransform(dc, nullptr, MWT_IDENTITY) || !SetViewportOrgEx(dc, 0, 0, nullptr)) return false;
    return GdiAlphaBlend(dc, bounds[0].x, bounds[0].y, width, height, mask.get(), 0, 0, width, height,
                         {AC_SRC_OVER, 0, 102, AC_SRC_ALPHA}) != FALSE;
}

// 用同一条 GDI 绘制路径在鼠标附近的小黑底位图上画白色笔画。命中不受底图、笔色影响，
// 同时保留实际的文字换行、抗锯齿、圆角、箭头尖端和选区裁剪结果。
bool HitsInk(const Annotation& mark, const RECT& area) noexcept {
    if (mark.tool == EditTool::Mosaic || mark.tool == EditTool::Redact ||
        (mark.tool == EditTool::Rectangle && mark.filled)) return true;
    if (mark.tool == EditTool::Pixels) {
        for (const auto& fragment : mark.fragments) {
            RECT overlap{};
            if (!IntersectRect(&overlap, &area, &fragment.bounds)) continue;
            const auto width = fragment.bounds.right - fragment.bounds.left;
            for (auto y = overlap.top; y < overlap.bottom; ++y) {
                const auto start = static_cast<std::size_t>(y - fragment.bounds.top) * width + overlap.left - fragment.bounds.left;
                for (auto x = overlap.left; x < overlap.right; ++x)
                    if (fragment.mask[start + x - overlap.left]) return true;
            }
        }
        return false;
    }
    const MemoryDc dc(CreateCompatibleDC(nullptr));
    if (!dc) return false;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = area.right - area.left;
    info.bmiHeader.biHeight = area.top - area.bottom;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    const BitmapHandle bitmap(CreateDIBSection(dc.get(), &info, DIB_RGB_COLORS, &bits, nullptr, 0));
    if (!bitmap || !bits) return false;
    const auto old = SelectObject(dc.get(), bitmap.get());
    if (!old || old == HGDI_ERROR) return false;
    auto* pixels = static_cast<std::uint32_t*>(bits);
    const auto count = static_cast<std::size_t>(area.right - area.left) * (area.bottom - area.top);
    std::fill_n(pixels, count, 0u);
    const bool drawn = DrawMark(dc.get(), mark, {area.left, area.top}, true) && GdiFlush();
    SelectObject(dc.get(), old);
    return drawn && std::any_of(pixels, pixels + count, [](auto pixel) { return pixel != 0; });
}

void Mosaic(std::uint32_t* pixels, const RECT& patch, RECT rect) noexcept {
    const LONG stride = patch.right - patch.left;
    for (LONG top = rect.top; top < rect.bottom; top += kMosaicBlock) {
        const LONG bottom = std::min(rect.bottom, top + kMosaicBlock);
        for (LONG left = rect.left; left < rect.right; left += kMosaicBlock) {
            const LONG right = std::min(rect.right, left + kMosaicBlock);
            std::uint32_t blue = 0, green = 0, red = 0;
            for (LONG y = top; y < bottom; ++y) {
                const auto* row = pixels + static_cast<std::size_t>(y - patch.top) * stride;
                for (LONG x = left; x < right; ++x) {
                    const auto pixel = row[x - patch.left];
                    blue += pixel & 0xff;
                    green += (pixel >> 8) & 0xff;
                    red += (pixel >> 16) & 0xff;
                }
            }
            const auto count = static_cast<std::uint32_t>((bottom - top) * (right - left));
            const auto average = kOpaque | ((red / count) << 16) | ((green / count) << 8) | (blue / count);
            for (LONG y = top; y < bottom; ++y) {
                auto* row = pixels + static_cast<std::size_t>(y - patch.top) * stride;
                std::fill(row + (left - patch.left), row + (right - patch.left), average);
            }
        }
    }
}

}  // namespace

RECT MoveSelection(RECT selection, POINT delta, const RECT& bounds) noexcept {
    if (!IntersectRect(&selection, &selection, &bounds)) return {};
    const LONG width = selection.right - selection.left;
    const LONG height = selection.bottom - selection.top;
    const LONG left = ShiftEdge(selection.left, delta.x, bounds.left, bounds.right - width);
    const LONG top = ShiftEdge(selection.top, delta.y, bounds.top, bounds.bottom - height);
    return {left, top, left + width, top + height};
}

RECT ResizeSelection(RECT selection, unsigned edges, POINT delta, const RECT& bounds) noexcept {
    if (!IntersectRect(&selection, &selection, &bounds)) return {};
    if (edges & EdgeLeft) selection.left = ShiftEdge(selection.left, delta.x, bounds.left, selection.right - 1);
    if (edges & EdgeRight) selection.right = ShiftEdge(selection.right, delta.x, selection.left + 1, bounds.right);
    if (edges & EdgeTop) selection.top = ShiftEdge(selection.top, delta.y, bounds.top, selection.bottom - 1);
    if (edges & EdgeBottom) selection.bottom = ShiftEdge(selection.bottom, delta.y, selection.top + 1, bounds.bottom);
    return selection;
}

RECT SelectMonitor(POINT cursor, const RECT& bounds) noexcept {
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    RECT rect{};
    if (GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST), &info)) {
        IntersectRect(&rect, &info.rcMonitor, &bounds);
    }
    return rect;
}

HFONT CreateAnnotationFont(int pixelSize) noexcept {
    return CreateFontW(-pixelSize, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                       DEFAULT_PITCH, L"Microsoft YaHei UI");
}

RECT AnnotationTextBounds(const Annotation& mark) noexcept {
    return TextBounds(mark, true);
}

void DrawAnnotationDraft(HDC dc, const Annotation& mark, POINT origin) noexcept {
    DrawMark(dc, mark, origin);
}

namespace {
HRESULT ValidateMark(const DesktopFrame& frame, const Annotation& mark) noexcept {
    if (mark.tool == EditTool::Select || mark.width < 1 || mark.width > 64 ||
        mark.textSize < 1 || mark.textSize > 256 || mark.path.size() > (std::numeric_limits<int>::max)() ||
        mark.text.size() > (std::numeric_limits<int>::max)()) return E_INVALIDARG;
    if (mark.tool == EditTool::Text && mark.text.empty()) return S_FALSE;
    if (mark.tool == EditTool::Number && mark.number <= 0) return E_INVALIDARG;
    if (mark.tool == EditTool::Pixels) {
        for (const auto& fragment : mark.fragments) {
            const auto& bounds = fragment.bounds;
            if (IsRectEmpty(&bounds)) return E_INVALIDARG;
            const auto width = static_cast<std::int64_t>(bounds.right) - bounds.left;
            const auto height = static_cast<std::int64_t>(bounds.bottom) - bounds.top;
            if (width > INT_MAX || height > INT_MAX || static_cast<std::size_t>(width * height) != fragment.mask.size() ||
                fragment.mask.size() != fragment.pixels.size()) return E_INVALIDARG;
        }
    }
    const RECT ink = InkBounds(mark);
    RECT visible{};
    return IntersectRect(&visible, &ink, &frame.bounds) ? S_OK : S_FALSE;
}
}  // namespace

std::size_t AnnotationHistory::IndexOf(std::uint64_t id) const noexcept {
    for (std::size_t i = 0; i < marks_.size(); ++i)
        if (marks_[i]->id == id) return i;
    return marks_.size();
}

const Annotation* AnnotationHistory::Find(std::uint64_t id) const noexcept {
    const auto index = IndexOf(id);
    return index < marks_.size() ? marks_[index].get() : nullptr;
}

int AnnotationHistory::NextNumber() const noexcept {
    int highest = 0;
    for (const auto& mark : marks_) {
        if (mark->tool == EditTool::Number || mark->tool == EditTool::Pixels)
            highest = std::max(highest, mark->number);
    }
    return highest == INT_MAX ? highest : highest + 1;
}

RECT AnnotationHistory::Bounds(std::uint64_t id) const noexcept {
    const auto* mark = Find(id);
    if (!mark) return {};
    if (mark->tool == EditTool::Pixels || mark->tool == EditTool::Mosaic ||
        mark->tool == EditTool::Number || SolidShape(*mark)) return InkBounds(*mark);
    RECT rect = DragBounds(mark->first, mark->last);
    if (mark->tool == EditTool::Text) return TextBounds(*mark);
    const auto include = [&](POINT point) {
        const RECT pixel = DragBounds(point, point);
        UnionRect(&rect, &rect, &pixel);
    };
    if (Freehand(mark->tool)) for (const auto point : mark->path) include(point);
    if (mark->tool == EditTool::Arrow) for (const auto point : ArrowHead(*mark)) include(point);
    InflateRect(&rect, mark->width / 2, mark->width / 2);
    IntersectRect(&rect, &rect, &mark->clip);
    return rect;
}

const Annotation* AnnotationHistory::HitTest(POINT point, int tolerance) const noexcept {
    if (tolerance < 0) return nullptr;
    const auto bound = [](LONG value, std::int64_t delta) {
        return static_cast<LONG>(std::clamp<std::int64_t>(value + delta, LONG_MIN, LONG_MAX));
    };
    const auto end = static_cast<std::int64_t>(tolerance) + 1;
    const RECT search{bound(point.x, -tolerance), bound(point.y, -tolerance), bound(point.x, end), bound(point.y, end)};
    for (auto it = marks_.rbegin(); it != marks_.rend(); ++it) {
        const RECT ink = InkBounds(**it);
        RECT visible{};
        if (IntersectRect(&visible, &search, &ink) && HitsInk(**it, visible)) return it->get();
    }
    return nullptr;
}

void AnnotationHistory::Splice(Layers& layers, const Step& step, bool forward) {
    const auto& remove = forward ? step.removed : step.inserted;
    const auto& insert = forward ? step.inserted : step.removed;
    const auto first = layers.begin() + step.index;
    const auto pos = layers.erase(first, first + remove.size());
    layers.insert(pos, insert.begin(), insert.end());
}

HRESULT AnnotationHistory::Apply(const DesktopFrame& frame, const Step& step, bool forward) noexcept {
    if (step.action == Action::Crop) return S_OK;
    try {
        // 在临时引用表上修改顺序。合成或分配失败时原图层、合成片段和游标仍对应同一个版本。
        Layers candidate = marks_;
        Splice(candidate, step, forward);
        return Rebuild(frame, std::move(candidate), step.reordered);
    } catch (...) { return E_OUTOFMEMORY; }
}

HRESULT AnnotationHistory::Record(const DesktopFrame& frame, Step&& step) noexcept {
    if (!ReserveEntry(steps_, cursor_)) return E_OUTOFMEMORY;
    const auto status = Apply(frame, step, true);
    if (FAILED(status)) return status;
    static_assert(std::is_nothrow_move_constructible_v<Step>);
    steps_.resize(cursor_);
    steps_.push_back(std::move(step));
    ++cursor_;
    return S_OK;
}

HRESULT AnnotationHistory::Commit(const DesktopFrame& frame, Annotation&& mark) noexcept {
    const auto valid = ValidateMark(frame, mark);
    if (valid != S_OK) return valid;
    try {
        Step step{MarkLabel(mark.tool)};
        step.index = marks_.size();
        auto added = std::make_shared<Annotation>(std::move(mark));
        added->id = nextId_;
        step.inserted.push_back(std::move(added));
        const auto status = Record(frame, std::move(step));
        if (status == S_OK) mark.id = nextId_++;
        return status;
    } catch (...) { return E_OUTOFMEMORY; }
}

HRESULT AnnotationHistory::Preview(const DesktopFrame& frame, const Annotation& replacement,
                                   std::vector<DesktopFrame>& patches) const noexcept {
    if (!replacement.id && replacement.tool == EditTool::Text) {
        const auto valid = ValidateMark(frame, replacement);
        if (valid != S_OK) return valid;
        try {
            // 只复制原有图层的共享指针。按实际提交的分块规则排版，不产生编号或修改重做分支。
            auto layers = marks_;
            layers.push_back(std::make_shared<const Annotation>(replacement));
            std::vector<DesktopFrame> changes;
            const auto status = BuildChanges(frame, layers, 0, nullptr, changes);
            if (SUCCEEDED(status)) patches.swap(changes);
            return status;
        } catch (...) { return E_OUTOFMEMORY; }
    }
    const auto* old = Find(replacement.id);
    if (!old) return E_INVALIDARG;
    if (old->tool == EditTool::Pixels) return E_ACCESSDENIED;
    if (old->tool != replacement.tool) return E_INVALIDARG;
    const auto valid = ValidateMark(frame, replacement);
    if (FAILED(valid)) return valid;
    try {
        std::vector<DesktopFrame> changes;
        const auto status = BuildChanges(frame, marks_, 0, &replacement, changes);
        if (SUCCEEDED(status)) patches.swap(changes);
        return status;
    } catch (...) { return E_OUTOFMEMORY; }
}

HRESULT AnnotationHistory::Replace(const DesktopFrame& frame, Annotation&& mark, const wchar_t* label) noexcept {
    const auto index = IndexOf(mark.id);
    if (index == marks_.size() || !label || !*label) return E_INVALIDARG;
    if (marks_[index]->tool == EditTool::Pixels) return E_ACCESSDENIED;
    if (marks_[index]->tool != mark.tool) return E_INVALIDARG;
    const auto valid = ValidateMark(frame, mark);
    if (valid != S_OK) return valid;
    try {
        Step step{label};
        step.index = index;
        step.removed.push_back(marks_[index]);
        step.inserted.push_back(std::make_shared<const Annotation>(std::move(mark)));
        return Record(frame, std::move(step));
    } catch (...) { return E_OUTOFMEMORY; }
}

HRESULT AnnotationHistory::Remove(const DesktopFrame& frame, std::uint64_t id) noexcept {
    const auto index = IndexOf(id);
    if (index == marks_.size()) return E_INVALIDARG;
    if (marks_[index]->tool == EditTool::Pixels) return E_ACCESSDENIED;
    try {
        Step step{L"删除标注"};
        step.index = index;
        step.removed.push_back(marks_[index]);
        return Record(frame, std::move(step));
    } catch (...) { return E_OUTOFMEMORY; }
}

HRESULT AnnotationHistory::Reorder(const DesktopFrame& frame, std::uint64_t id, bool front) noexcept {
    const auto index = IndexOf(id);
    if (index == marks_.size()) return E_INVALIDARG;
    if (marks_[index]->tool == EditTool::Pixels) return E_ACCESSDENIED;
    if (front ? index + 1 == marks_.size() : !index) return S_FALSE;
    try {
        Step step{front ? L"置顶" : L"置底"};
        step.reordered = id;
        step.index = front ? index : 0;
        const auto end = front ? marks_.size() : index + 1;
        step.removed.assign(marks_.begin() + step.index, marks_.begin() + end);
        step.inserted = step.removed;
        auto& layers = step.inserted;
        std::rotate(layers.begin(), front ? layers.begin() + 1 : layers.end() - 1, layers.end());
        return Record(frame, std::move(step));
    } catch (...) { return E_OUTOFMEMORY; }
}

HRESULT AnnotationHistory::CommitCrop(RECT before, RECT after, bool restore) noexcept {
    if (IsRectEmpty(&before) || IsRectEmpty(&after)) return E_INVALIDARG;
    if (EqualRect(&before, &after)) return S_FALSE;
    if (!ReserveEntry(steps_, cursor_)) return E_OUTOFMEMORY;
    steps_.resize(cursor_);
    steps_.push_back({restore ? L"恢复整图" : L"裁剪", Action::Crop, before, after});
    ++cursor_;
    return S_OK;
}

HRESULT AnnotationHistory::Reselect(RECT before, RECT after) noexcept {
    if (IsRectEmpty(&before) || IsRectEmpty(&after)) return E_INVALIDARG;
    if (!ReserveEntry(steps_, cursor_)) return E_OUTOFMEMORY;
    steps_.resize(cursor_);
    steps_.push_back({L"重选", Action::Reselect, before, after});
    steps_.back().removed.swap(marks_);
    ++cursor_;
    patches_.clear();
    return S_OK;
}

const wchar_t* AnnotationHistory::UndoLabel() const noexcept {
    return can_undo() ? steps_[cursor_ - 1].label : L"";
}

const wchar_t* AnnotationHistory::RedoLabel() const noexcept {
    return can_redo() ? steps_[cursor_].label : L"";
}

HRESULT AnnotationHistory::Undo(const DesktopFrame& frame, RECT* selection) noexcept {
    if (!can_undo()) return S_FALSE;
    const auto& step = steps_[cursor_ - 1];
    if (step.action != Action::Mark && !selection) return E_POINTER;
    const auto status = Apply(frame, step, false);
    if (FAILED(status)) return status;
    if (step.action != Action::Mark) *selection = step.before;
    --cursor_;
    return S_OK;
}

HRESULT AnnotationHistory::Redo(const DesktopFrame& frame, RECT* selection) noexcept {
    if (!can_redo()) return S_FALSE;
    const auto& step = steps_[cursor_];
    if (step.action != Action::Mark && !selection) return E_POINTER;
    const auto status = Apply(frame, step, true);
    if (FAILED(status)) return status;
    if (step.action != Action::Mark) *selection = step.after;
    ++cursor_;
    return S_OK;
}

void AnnotationHistory::Clear() noexcept {
    steps_.clear();
    cursor_ = 0;
    marks_.clear();
    nextId_ = 1;
    patches_.clear();
}

namespace {
// 网格固定在冻结帧的左上角。块内再收缩到墨迹的外框，长图首尾的两笔之间不分配任何像素。
// 键按先行后列排序，既方便合并新旧块，也能直接二分查找缩略图所需的像素。
using TileKey = std::pair<LONG, LONG>;

bool ValidFrame(const DesktopFrame& frame) noexcept {
    return !frame.image.empty() && static_cast<std::int64_t>(frame.bounds.right) - frame.bounds.left == frame.image.width() &&
           static_cast<std::int64_t>(frame.bounds.bottom) - frame.bounds.top == frame.image.height();
}

TileKey Key(const RECT& bounds, LONG x, LONG y) noexcept {
    return {(y - bounds.top) / kTile, (x - bounds.left) / kTile};
}

TileKey Key(const RECT& bounds, const DesktopFrame& patch) noexcept {
    return Key(bounds, patch.bounds.left, patch.bounds.top);
}

const DesktopFrame* Lookup(std::span<const DesktopFrame> patches, const RECT& bounds, TileKey key) noexcept {
    const auto it = std::lower_bound(patches.begin(), patches.end(), key,
        [&](const DesktopFrame& patch, TileKey target) { return Key(bounds, patch) < target; });
    return it != patches.end() && Key(bounds, *it) == key ? &*it : nullptr;
}

// 像素标注可能分散在长图固定头、正文和固定尾。逐片登记，不能把中间补截的正文当成墨迹。
struct Ink {
    const Annotation* mark;
    RECT bounds;
    const AnnotationPixels* fragment;
};

void AddInk(std::vector<Ink>& ink, const Annotation& mark, const RECT& bounds) {
    const auto add = [&](RECT rect, const AnnotationPixels* fragment) {
        if (IntersectRect(&rect, &rect, &bounds)) ink.push_back({&mark, rect, fragment});
    };
    if (mark.tool == EditTool::Pixels) {
        for (const auto& fragment : mark.fragments) add(fragment.bounds, &fragment);
    } else add(InkBounds(mark), nullptr);
}

// 马赛克的网格锚定原笔画左上角。向外对齐所有接触的 12×12 块，再裁到整笔的末行、末列。
// 既用于向上推导一次改动影响的范围，也用于从输出块反推所需的底层采样范围。
RECT WholeBlocks(const RECT& mosaic, const RECT& overlap) noexcept {
    const auto start = [](LONG origin, LONG edge) { return edge - (edge - origin) % kMosaicBlock; };
    const auto end = [](LONG origin, LONG edge, LONG limit) {
        const LONG pad = (kMosaicBlock - (edge - origin) % kMosaicBlock) % kMosaicBlock;
        return edge + std::min(pad, limit - edge);
    };
    return {start(mosaic.left, overlap.left), start(mosaic.top, overlap.top),
            end(mosaic.left, overlap.right, mosaic.right), end(mosaic.top, overlap.bottom, mosaic.bottom)};
}

void DrawPixels(std::uint32_t* pixels, const RECT& patch, const AnnotationPixels& fragment) noexcept {
    RECT overlap{};
    if (!IntersectRect(&overlap, &fragment.bounds, &patch)) return;
    const auto width = fragment.bounds.right - fragment.bounds.left;
    for (LONG y = overlap.top; y < overlap.bottom; ++y) {
        for (LONG x = overlap.left; x < overlap.right; ++x) {
            const auto index = static_cast<std::size_t>(y - fragment.bounds.top) * width + x - fragment.bounds.left;
            if (fragment.mask[index])
                pixels[static_cast<std::size_t>(y - patch.top) * (patch.right - patch.left) + x - patch.left] = fragment.pixels[index];
        }
    }
}

// 先逆序找出每层需要的像素，再正序绘制。跨块打码时临时读入邻块的完整采样区，
// 多笔马赛克叠加时逐层向外扩展；输出仍只保留当前网格内的部分，不会相互覆盖。
HRESULT PaintTile(const DesktopFrame& frame, const AnnotationHistory* base, std::span<const Ink> ink,
                  DesktopFrame& patch) {
    RECT work = patch.bounds;
    std::vector<Ink> plan;
    for (auto it = ink.rbegin(); it != ink.rend(); ++it) {
        RECT overlap{};
        if (!IntersectRect(&overlap, &it->bounds, &work)) continue;
        plan.push_back(*it);
        if (it->mark->tool == EditTool::Mosaic) {
            plan.back().bounds = WholeBlocks(it->bounds, overlap);
            UnionRect(&work, &work, &plan.back().bounds);
        }
    }
    Image image;
    const auto cropped = base ? base->Render(frame, work, image) : CropImage(frame, work, image);
    if (FAILED(cropped)) return cropped;
    if (plan.empty()) {
        patch.image = std::move(image);
        return S_OK;
    }
    const MemoryDc dc(CreateCompatibleDC(nullptr));
    if (!dc) return LastErrorResult();
    const auto info = image.BitmapInfo();
    void* bits = nullptr;
    const BitmapHandle bitmap(CreateDIBSection(dc.get(), &info, DIB_RGB_COLORS, &bits, nullptr, 0));
    if (!bitmap || !bits) return LastErrorResult();
    const HGDIOBJ old = SelectObject(dc.get(), bitmap.get());
    if (!old || old == HGDI_ERROR) return LastErrorResult();
    auto* pixels = static_cast<std::uint32_t*>(bits);
    std::memcpy(pixels, image.pixels().data(), image.byte_size());
    bool ok = true;
    for (auto it = plan.rbegin(); ok && it != plan.rend(); ++it) {
        if (it->fragment || it->mark->tool == EditTool::Mosaic) {
            // CPU 读取底色前必须等待前面所有 GDI 批处理真正写入位图。
            ok = GdiFlush() != FALSE;
            if (ok && it->fragment) DrawPixels(pixels, work, *it->fragment);
            else if (ok) Mosaic(pixels, work, it->bounds);
        } else ok = DrawMark(dc.get(), *it->mark, {work.left, work.top});
    }
    ok = GdiFlush() && ok;
    SelectObject(dc.get(), old);
    if (!ok) return E_FAIL;
    const auto& area = patch.bounds;
    if (EqualRect(&work, &area)) patch.image = std::move(image);
    else {
        const auto hr = patch.image.Resize(area.right - area.left, area.bottom - area.top);
        if (FAILED(hr)) return hr;
    }
    for (LONG y = area.top; y < area.bottom; ++y) {
        const auto* row = pixels + static_cast<std::size_t>(y - work.top) * (work.right - work.left) + (area.left - work.left);
        auto* out = patch.image.pixels().data() + static_cast<std::size_t>(y - area.top) * patch.image.width();
        std::transform(row, row + patch.image.width(), out, [](std::uint32_t pixel) { return pixel | kOpaque; });
    }
    return S_OK;
}
}  // namespace

HRESULT AnnotationHistory::BuildChanges(const DesktopFrame& frame, std::span<const Mark> layers, std::uint64_t reordered,
                                        const Annotation* replacement, std::vector<DesktopFrame>& changes) const {
    if (!ValidFrame(frame)) return E_INVALIDARG;
    // 同一对象版本的共享指针相等。略过公共前缀和后缀，撤销、重做和首帧迁移也走同一条增量路径。
    std::size_t first = 0, oldEnd = marks_.size(), end = layers.size();
    if (replacement) {
        first = IndexOf(replacement->id);
        if (first == marks_.size()) return E_INVALIDARG;
        oldEnd = end = first + 1;
    } else {
        while (first < oldEnd && first < end && marks_[first] == layers[first]) ++first;
        while (oldEnd > first && end > first && marks_[oldEnd - 1] == layers[end - 1]) { --oldEnd; --end; }
        if (first == oldEnd && first == end) return S_OK;
    }
    // 顶层新增最常见。直接在已提交块上续画，不重放底下任何笔画，即使它们全部落在同一块内。
    const bool append = first == marks_.size() && first != 0;
    std::vector<Ink> dirty, ink;
    for (auto i = first; i < oldEnd; ++i)
        if (!reordered || marks_[i]->id == reordered) AddInk(dirty, *marks_[i], frame.bounds);
    std::size_t affected = 0;
    for (std::size_t i = append ? first : 0; i < layers.size(); ++i) {
        const auto& mark = replacement && i == first ? *replacement : *layers[i];
        const auto start = ink.size();
        AddInk(ink, mark, frame.bounds);
        if (i < first) affected = ink.size();
        if (i >= first && i < end && (!reordered || mark.id == reordered))
            dirty.insert(dirty.end(), ink.begin() + start, ink.end());
    }

    std::vector<TileKey> tiles;
    for (const auto& change : dirty) {
        RECT area = change.bounds;
        // 移动时旧位置和新位置分别传播，不能把两者之间的长段空白合成一个巨大区域。
        for (auto i = affected; i < ink.size(); ++i) {
            RECT overlap{};
            if (ink[i].mark->tool != EditTool::Mosaic || !IntersectRect(&overlap, &area, &ink[i].bounds)) continue;
            const auto expanded = WholeBlocks(ink[i].bounds, overlap);
            UnionRect(&area, &area, &expanded);
        }
        const auto [top, left] = Key(frame.bounds, area.left, area.top);
        const auto [bottom, right] = Key(frame.bounds, area.right - 1, area.bottom - 1);
        for (LONG row = top; row <= bottom; ++row)
            for (LONG col = left; col <= right; ++col) tiles.emplace_back(row, col);
    }
    std::sort(tiles.begin(), tiles.end());
    tiles.erase(std::unique(tiles.begin(), tiles.end()), tiles.end());
    changes.reserve(tiles.size());
    for (const auto& key : tiles) {
        const auto x = frame.bounds.left + key.second * kTile;
        const auto y = frame.bounds.top + key.first * kTile;
        const RECT cell{x, y, x + std::min(kTile, frame.bounds.right - x), y + std::min(kTile, frame.bounds.bottom - y)};
        DesktopFrame patch;
        // 追加时要保留这一格的旧笔画；预览时必须覆盖旧位置，即使新对象已经移出该格。
        if (append || replacement)
            if (const auto* old = Lookup(patches_, frame.bounds, key)) patch.bounds = old->bounds;
        for (const auto& layer : ink) {
            RECT overlap{};
            if (IntersectRect(&overlap, &cell, &layer.bounds)) UnionRect(&patch.bounds, &patch.bounds, &overlap);
        }
        if (IsRectEmpty(&patch.bounds)) {
            if (replacement) continue;
            patch.bounds = cell;  // 空图像标记旧块已完全移除，只在合并时使用。
        } else {
            const auto hr = PaintTile(frame, append ? this : nullptr, ink, patch);
            if (FAILED(hr)) return hr;
            // 斜线、空心框等的外接矩形可能跨越大量空块。没有改变任何底图像素时无需缓存，
            // 预览例外，它可能正用原底色盖掉旧笔画。
            if (!replacement) {
                bool unchanged = true;
                for (int row = 0; unchanged && row < patch.image.height(); ++row) {
                    const auto offset = static_cast<std::size_t>(patch.bounds.top - frame.bounds.top + row) *
                                        frame.image.width() + patch.bounds.left - frame.bounds.left;
                    unchanged = std::memcmp(frame.image.pixels().data() + offset,
                        patch.image.pixels().data() + static_cast<std::size_t>(row) * patch.image.width(), patch.image.stride()) == 0;
                }
                if (unchanged) patch.image = {};
            }
        }
        changes.push_back(std::move(patch));
    }
    return S_OK;
}

HRESULT AnnotationHistory::Rebuild(const DesktopFrame& frame, Layers&& layers, std::uint64_t reordered) noexcept {
    try {
        std::vector<DesktopFrame> changes;
        const auto hr = BuildChanges(frame, layers, reordered, nullptr, changes);
        if (FAILED(hr)) return hr;
        if (!changes.empty()) {
            std::vector<DesktopFrame> next;
            next.reserve(patches_.size() + changes.size());
            // 可能分配失败的操作均已完成。两个列表按网格顺序归并，未改动块只移动所有权，像素地址不变。
            static_assert(std::is_nothrow_move_constructible_v<DesktopFrame>);
            auto it = changes.begin();
            const auto take = [&] {
                if (!it->image.empty()) next.push_back(std::move(*it));
                ++it;
            };
            for (auto& old : patches_) {
                const auto key = Key(frame.bounds, old);
                while (it != changes.end() && Key(frame.bounds, *it) < key) take();
                if (it == changes.end() || Key(frame.bounds, *it) != key) next.push_back(std::move(old));
            }
            while (it != changes.end()) take();
            patches_.swap(next);
        }
        marks_.swap(layers);
        return S_OK;
    } catch (...) { return E_OUTOFMEMORY; }
}

std::uint32_t AnnotationHistory::PixelAt(const DesktopFrame& frame, POINT point) const noexcept {
    if (!ValidFrame(frame) || !PtInRect(&frame.bounds, point)) return 0;
    const auto* patch = Lookup(patches_, frame.bounds, Key(frame.bounds, point.x, point.y));
    const auto& source = patch && PtInRect(&patch->bounds, point) ? *patch : frame;
    return source.image.pixels()[static_cast<std::size_t>(point.y - source.bounds.top) * source.image.width() +
                                 point.x - source.bounds.left];
}

HRESULT AnnotationHistory::Render(const DesktopFrame& frame, const RECT& selection, Image& result) const noexcept {
    RECT crop{};
    if (!IntersectRect(&crop, &selection, &frame.bounds)) return E_INVALIDARG;
    Image image;
    const auto status = CropImage(frame, crop, image);
    if (FAILED(status)) return status;
    for (const auto& patch : patches_) {
        RECT overlap{};
        if (!IntersectRect(&overlap, &crop, &patch.bounds)) continue;
        const auto bytes = static_cast<std::size_t>(overlap.right - overlap.left) * sizeof(std::uint32_t);
        for (LONG y = overlap.top; y < overlap.bottom; ++y) {
            const auto src = static_cast<std::size_t>(y - patch.bounds.top) * patch.image.width() +
                             (overlap.left - patch.bounds.left);
            const auto dst = static_cast<std::size_t>(y - crop.top) * image.width() + (overlap.left - crop.left);
            std::memcpy(image.pixels().data() + dst, patch.image.pixels().data() + src, bytes);
        }
    }
    result = std::move(image);
    return S_OK;
}

HRESULT AnnotationHistory::GifMasks(const RECT& selection, std::vector<RECT>& masks) const noexcept {
    // 先用宽类型验证尺寸，保证下方任意交集坐标减去左上角都能用 LONG 表示。
    if (IsRectEmpty(&selection) ||
        static_cast<std::int64_t>(selection.right) - selection.left > (std::numeric_limits<LONG>::max)() ||
        static_cast<std::int64_t>(selection.bottom) - selection.top > (std::numeric_limits<LONG>::max)())
        return E_INVALIDARG;
    try {
        std::vector<RECT> regions;
        const auto append = [&](const RECT& ink) {
            RECT visible{};
            if (IntersectRect(&visible, &ink, &selection)) {
                regions.push_back({visible.left - selection.left, visible.top - selection.top,
                                   visible.right - selection.left, visible.bottom - selection.top});
            }
        };
        for (const auto& layer : marks_) {
            const auto& mark = *layer;
            if (mark.tool == EditTool::Pixels) {
                for (const auto& part : mark.fragments) if (part.redacted) append(part.bounds);
            } else if (mark.tool == EditTool::Mosaic || mark.tool == EditTool::Redact ||
                       (mark.tool == EditTool::Rectangle && mark.filled)) {
                // 矩形均包含反向拖动的末端像素，并受创建时的选区约束。
                append(InkBounds(mark));
            }
        }
        masks.swap(regions);
        return S_OK;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

HRESULT AnnotationHistory::RenderMosaicDraft(const DesktopFrame& frame, const RECT& area, Image& result) const noexcept {
    RECT crop{};
    if (!IntersectRect(&crop, &area, &frame.bounds)) return S_FALSE;
    const auto status = Render(frame, crop, result);
    if (FAILED(status)) return status;
    Mosaic(result.pixels().data(), crop, crop);
    return S_OK;
}

HRESULT AnnotationHistory::MapToLongImage(const DesktopFrame& source, const RECT& sourceRect,
    const SeedPlacement& placement, const DesktopFrame& target, AnnotationHistory& result) const noexcept {
    const int width = sourceRect.right - sourceRect.left, height = sourceRect.bottom - sourceRect.top;
    if (target.bounds.left || target.bounds.top || target.bounds.right != target.image.width() ||
        target.bounds.bottom != target.image.height() || width != target.image.width() || height != placement.seedHeight ||
        placement.resultHeight != target.image.height() || placement.fixedTop < 0 || placement.fixedBottom < 0 ||
        placement.fixedTop + placement.fixedBottom >= height || placement.seedBodyTop < placement.fixedTop ||
        placement.seedBodyTop + height - placement.fixedTop - placement.fixedBottom > placement.resultHeight - placement.fixedBottom)
        return E_INVALIDARG;
    RECT covered{};
    if (!ValidFrame(source) || !IntersectRect(&covered, &sourceRect, &source.bounds) ||
        !EqualRect(&covered, &sourceRect)) return E_INVALIDARG;
    AnnotationHistory mapped, prefix;
    try {
        mapped.nextId_ = nextId_;
        const std::array<int, 4> edges{0, placement.fixedTop, height - placement.fixedBottom, height};
        const std::array<int, 3> destinations{0, placement.seedBodyTop, placement.resultHeight - placement.fixedBottom};
        Layers original, pixels;
        // 只重放当前重选区间的操作，包含游标后的重做记录。裁剪由长图首帧范围决定。
        std::size_t begin = cursor_;
        while (begin && steps_[begin - 1].action != Action::Reselect) --begin;
        for (auto i = begin; i < steps_.size() && steps_[i].action != Action::Reselect; ++i) {
            const auto& change = steps_[i];
            if (change.action != Action::Mark) continue;
            Splice(original, change, true);
            Step mappedStep{change.label};
            mappedStep.index = change.index;
            // 被改动图层之上的文字或马赛克可能依赖旧底色。只有相交的层才需要重新计算，
            // 例如移动矩形后覆盖它的马赛克会改变颜色，并可能继续影响更上面的马赛克。
            RECT dirty{};
            for (const auto& removed : change.removed) {
                const auto ink = InkBounds(*removed);
                UnionRect(&dirty, &dirty, &ink);
            }
            auto old = change.index + change.removed.size();
            const auto end = change.index + change.inserted.size();
            for (auto j = change.index; j < original.size(); ++j) {
                const RECT ink = InkBounds(*original[j]);
                RECT overlap{};
                if (j >= end && !IntersectRect(&overlap, &dirty, &ink)) continue;
                if (j >= end) {
                    const auto same = j - end + change.index + change.removed.size();
                    mappedStep.inserted.insert(mappedStep.inserted.end(), pixels.begin() + old, pixels.begin() + same);
                    old = same + 1;
                }
                UnionRect(&dirty, &dirty, &ink);
                auto mark = std::make_shared<Annotation>();
                mark->id = original[j]->id;
                mark->tool = EditTool::Pixels;
                mark->clip = target.bounds;
                mappedStep.inserted.push_back(mark);
                RECT visible{};
                if (!IntersectRect(&visible, &ink, &sourceRect)) continue;
                if (original[j]->tool == EditTool::Number || original[j]->tool == EditTool::Pixels)
                    mark->number = original[j]->number;
                // 用首帧的原坐标分别合成这一层前后，只比较墨迹范围内的像素。记录差异而非整张截图。
                Image before, after;
                auto hr = prefix.Rebuild(source, Layers(original.begin(), original.begin() + j));
                if (FAILED(hr)) return hr;
                hr = prefix.Render(source, visible, before);
                if (FAILED(hr)) return hr;
                hr = prefix.Rebuild(source, Layers(original.begin(), original.begin() + j + 1));
                if (FAILED(hr)) return hr;
                hr = prefix.Render(source, visible, after);
                if (FAILED(hr)) return hr;
                OffsetRect(&visible, -sourceRect.left, -sourceRect.top);
                for (int band = 0; band < 3; ++band) {
                    RECT area{visible.left, std::max(visible.top, static_cast<LONG>(edges[band])),
                              visible.right, std::min(visible.bottom, static_cast<LONG>(edges[band + 1]))};
                    if (IsRectEmpty(&area)) continue;
                    AnnotationPixels fragment;
                    fragment.bounds = area;
                    fragment.redacted = original[j]->tool == EditTool::Redact;
                    OffsetRect(&fragment.bounds, 0, destinations[band] - edges[band]);
                    const auto count = static_cast<std::size_t>(area.right - area.left) * (area.bottom - area.top);
                    fragment.pixels.reserve(count);
                    fragment.mask.reserve(count);
                    bool changed = false;
                    for (LONG y = area.top; y < area.bottom; ++y)
                        for (LONG x = area.left; x < area.right; ++x) {
                            const auto index = static_cast<std::size_t>(y - visible.top) * before.width() + x - visible.left;
                            // 遮挡覆盖范围内不能留透明孔。即便此处原本同色，拼接后的底图也可能已改变。
                            const bool different = fragment.redacted || before.pixels()[index] != after.pixels()[index];
                            fragment.pixels.push_back(after.pixels()[index]);
                            fragment.mask.push_back(static_cast<BYTE>(different));
                            changed |= different;
                        }
                    if (changed) mark->fragments.push_back(std::move(fragment));
                }
            }
            mappedStep.removed.assign(pixels.begin() + change.index, pixels.begin() + old);
            Splice(pixels, mappedStep, true);
            mapped.steps_.push_back(std::move(mappedStep));
            if (i < cursor_) ++mapped.cursor_;
        }
        // 重做分支已经映射完毕，只回退图层引用，最后一次性合成用户当前看到的版本。
        for (auto i = mapped.steps_.size(); i > mapped.cursor_; --i) Splice(pixels, mapped.steps_[i - 1], false);
        const auto hr = mapped.Rebuild(target, std::move(pixels));
        if (FAILED(hr)) return hr;
        result = std::move(mapped);
        return S_OK;
    } catch (...) { return E_OUTOFMEMORY; }
}

}  // namespace picolet
