#include <picolet/desktop/toolbar.h>

#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cstdlib>
#include <cwchar>
#include <initializer_list>
#include <limits>

namespace picolet {
namespace {

using Button = ToolbarButton;
using Gdiplus::Color;
using Gdiplus::Graphics;
using Gdiplus::GraphicsPath;
using Gdiplus::Pen;
using Gdiplus::PointF;
using Gdiplus::RectF;
using Gdiplus::SolidBrush;

constexpr int kControlBase = 4000;
constexpr auto Index(Button button) noexcept { return static_cast<std::size_t>(button); }
constexpr bool IsSwatch(Button button) noexcept { return button >= Button::Red && button <= Button::Black; }
constexpr bool IsShape(EditTool tool) noexcept {
    return tool == EditTool::Rectangle || tool == EditTool::Ellipse || tool == EditTool::Line;
}
// 同一个原生滑块随工具切换数值含义。绘制标签、原生控件名和悬停提示使用同一组名称。
constexpr bool UsesTextSize(EditTool tool) noexcept {
    return tool == EditTool::Text || tool == EditTool::Number;
}
constexpr const wchar_t* SizeName(EditTool tool) noexcept {
    switch (tool) {
    case EditTool::Text: return L"字号";
    case EditTool::Number: return L"大小";
    case EditTool::Highlighter: return L"笔宽";
    default: return L"粗细";
    }
}

struct ControlSpec {
    const wchar_t* name;
    Shortcut shortcut = Shortcut::Count;
    Hotkey fallback{}; // 没有可配置按键的命令，在此键未被占用时附带快捷键提示。
};

constexpr std::array<ControlSpec, Index(Button::Count)> kControls{{
    {L"调整选区"}, {L"重选"}, {L"全屏", Shortcut::Fullscreen},
    {L"长截图", Shortcut::LongCapture}, {L"录制 GIF"},
    {L"形状"}, {L"箭头"}, {L"画笔"}, {L"文字"}, {L"马赛克"},
    {L"自动编号"}, {L"荧光笔"}, {L"实心遮挡"},
    {L"撤销", Shortcut::Undo}, {L"重做", Shortcut::Redo},
    {L"贴图", Shortcut::Pin}, {L"另存为 PNG", Shortcut::Save}, {L"取消", Shortcut::Cancel},
    {L"完成并复制", Shortcut::Copy}, {L"更多操作"}, {L"保存并复制", Shortcut::Count, kSaveAndCopyHotkey},
    {L"快速保存", Shortcut::Count, kQuickSaveHotkey},
    {L"矩形"}, {L"椭圆"}, {L"直线"}, {L"描边"}, {L"实心"},
    {L"粗细或字号"}, {L"标注颜色"}, {L"红色"}, {L"黄色"}, {L"绿色"}, {L"蓝色"}, {L"白色"}, {L"黑色"},
    {L"输入选区宽高…", Shortcut::Count, kExactSizeHotkey}, {L"复用上次选区", Shortcut::Count, kReuseAreaHotkey},
    {L"自动识别窗口"}, {L"像素放大镜", Shortcut::Count, kMagnifierHotkey},
}};

Color Opaque(COLORREF color) noexcept {
    return Color(255, GetRValue(color), GetGValue(color), GetBValue(color));
}

RectF Box(RECT rect) noexcept {
    return {static_cast<float>(rect.left), static_cast<float>(rect.top),
            static_cast<float>(rect.right - rect.left), static_cast<float>(rect.bottom - rect.top)};
}

void Smooth(Graphics& graphics) noexcept {
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
}

void Rounded(Graphics& graphics, const RectF& rect, float radius, COLORREF color,
             const COLORREF* outline = nullptr) noexcept {
    if (rect.Width <= 0.0f || rect.Height <= 0.0f) return;
    const float d = std::min({2.0f * radius, rect.Width, rect.Height});
    const float right = rect.X + rect.Width - d;
    const float bottom = rect.Y + rect.Height - d;
    GraphicsPath path;
    path.AddArc(rect.X, rect.Y, d, d, 180.0f, 90.0f);
    path.AddArc(right, rect.Y, d, d, 270.0f, 90.0f);
    path.AddArc(right, bottom, d, d, 0.0f, 90.0f);
    path.AddArc(rect.X, bottom, d, d, 90.0f, 90.0f);
    path.CloseFigure();
    const SolidBrush fill(Opaque(color));
    graphics.FillPath(&fill, &path);
    if (outline) {
        const Pen border(Opaque(*outline), 1.0f);
        graphics.DrawPath(&border, &path);
    }
}

// 图标均在 24×24 的逻辑画布内定义。实际尺寸随显示器 DPI 缩放，线端保持圆润。
void Glyph(Graphics& g, Button button, RECT rect, UINT dpi, COLORREF ink, COLORREF swatch,
           COLORREF recordingDot, COLORREF border) noexcept {
    const float w = static_cast<float>(rect.right - rect.left);
    const float h = static_cast<float>(rect.bottom - rect.top);
    const float extent = std::min({static_cast<float>(Dip(24, dpi)), w - 2.0f, h - 2.0f});
    if (extent <= 0) return;
    const auto saved = g.Save();
    g.TranslateTransform(rect.left + (w - extent) / 2.0f, rect.top + (h - extent) / 2.0f);
    g.ScaleTransform(extent / 24.0f, extent / 24.0f);
    Pen pen(Opaque(ink), 1.8f);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    pen.SetLineJoin(Gdiplus::LineJoinRound);
    const SolidBrush fill(Opaque(ink));
    const auto line = [&](std::initializer_list<PointF> points) {
        g.DrawLines(&pen, points.begin(), static_cast<int>(points.size()));
    };
    switch (button) {
    case Button::Select:
        line({{4, 12}, {20, 12}});
        line({{12, 4}, {12, 20}});
        line({{9, 7}, {12, 4}, {15, 7}});
        line({{9, 17}, {12, 20}, {15, 17}});
        line({{7, 9}, {4, 12}, {7, 15}});
        line({{17, 9}, {20, 12}, {17, 15}});
        break;
    case Button::Reselect:
        line({{5, 3}, {5, 18}, {21, 18}});
        line({{3, 6}, {18, 6}, {18, 21}});
        break;
    case Button::Fullscreen:
        line({{4, 9}, {4, 4}, {9, 4}});
        line({{15, 4}, {20, 4}, {20, 9}});
        line({{20, 15}, {20, 20}, {15, 20}});
        line({{9, 20}, {4, 20}, {4, 15}});
        break;
    case Button::LongCapture:
        line({{7, 3}, {4, 3}, {4, 21}, {7, 21}});
        line({{17, 3}, {20, 3}, {20, 21}, {17, 21}});
        line({{12, 4}, {12, 20}});
        line({{9, 7}, {12, 4}, {15, 7}});
        line({{9, 17}, {12, 20}, {15, 17}});
        break;
    case Button::RecordGif: {
        const SolidBrush recording(Opaque(recordingDot));
        g.DrawEllipse(&pen, 4, 4, 16, 16);
        g.FillEllipse(&recording, 8, 8, 8, 8);
        break;
    }
    case Button::Shapes:
        line({{6, 16}, {4, 16}, {4, 4}, {16, 4}, {16, 6}});
        g.DrawEllipse(&pen, 9, 9, 12, 12);
        break;
    case Button::Arrow:
        line({{4, 20}, {20, 4}, {12, 4}});
        line({{20, 4}, {20, 12}});
        break;
    case Button::Pen:
        line({{4, 19}, {5, 14}, {16, 3}, {21, 8}, {10, 19}, {4, 19}});
        line({{13, 6}, {18, 11}});
        line({{4, 22}, {20, 22}});
        break;
    case Button::Text:
        line({{4, 20}, {12, 4}, {20, 20}});
        line({{7, 14}, {17, 14}});
        break;
    case Button::Mosaic:
        g.DrawRectangle(&pen, 4, 4, 16, 16);
        g.FillRectangle(&fill, 4, 4, 8, 8);
        g.FillRectangle(&fill, 12, 12, 8, 8);
        break;
    case Button::Number:
        g.DrawEllipse(&pen, 3, 3, 18, 18);
        line({{9, 10}, {12, 7.5f}, {12, 16}});
        line({{9, 16}, {15, 16}});
        break;
    case Button::Highlighter:
        // 宽斜头与画笔尖头区分，底部的笔迹在选中时显示实际高亮颜色。
        line({{5, 12}, {15, 2}, {21, 8}, {11, 18}, {5, 12}});
        line({{7, 14}, {4, 17}, {9, 17}, {10, 16}});
        line({{8, 9}, {14, 15}});
        Rounded(g, {3, 20, 18, 3}, 1.0f, swatch, &border);
        break;
    case Button::Redact:
        // 在两行文字之间显示不透明色块，与马赛克的棋盘格形成独立轮廓。
        line({{4, 5}, {17, 5}});
        Rounded(g, {2, 8, 20, 8}, 1.5f, swatch, &ink);
        line({{4, 19}, {12, 19}});
        break;
    case Button::Undo:
    case Button::Redo:
        if (button == Button::Redo) {
            g.TranslateTransform(24.0f, 0.0f);
            g.ScaleTransform(-1.0f, 1.0f);
        }
        line({{9, 4}, {4, 9}, {9, 14}});
        g.DrawBezier(&pen, 4, 9, 26, 6, 24, 23, 12, 20);
        break;
    case Button::Pin:
        line({{7, 4}, {17, 4}, {15, 10}, {19, 14}, {5, 14}, {9, 10}, {7, 4}});
        line({{12, 14}, {12, 22}});
        break;
    case Button::Save:
        line({{12, 3}, {12, 15}});
        line({{7, 11}, {12, 16}, {17, 11}});
        line({{4, 16}, {4, 21}, {20, 21}, {20, 16}});
        break;
    case Button::Cancel:
        line({{5, 5}, {19, 19}});
        line({{19, 5}, {5, 19}});
        break;
    case Button::Copy:
        line({{3, 12}, {9, 18}, {21, 6}});
        break;
    case Button::More:
        for (int x : {3, 10, 17}) g.FillEllipse(&fill, x, 10, 4, 4);
        break;
    case Button::Rectangle:
        g.DrawRectangle(&pen, 4, 5, 16, 14);
        break;
    case Button::Ellipse:
        g.DrawEllipse(&pen, 4, 4, 16, 16);
        break;
    case Button::Line:
        line({{4, 20}, {20, 4}});
        break;
    case Button::Outline:
        g.DrawRectangle(&pen, 7, 7, 10, 10);
        break;
    case Button::Solid:
        g.FillRectangle(&fill, 6, 6, 12, 12);
        break;
    case Button::Color:
        Rounded(g, {0, 5, 13, 14}, 2.5f, swatch, &border);
        line({{17, 10}, {20, 13}, {23, 10}});
        break;
    default:
        break;
    }
    g.Restore(saved);
}

bool Active(Button button, const ToolbarView& view) noexcept {
    switch (button) {
    case Button::Select: return view.tool == EditTool::Select;
    case Button::Shapes: return IsShape(view.tool);
    case Button::Rectangle: return view.tool == EditTool::Rectangle;
    case Button::Ellipse: return view.tool == EditTool::Ellipse;
    case Button::Line: return view.tool == EditTool::Line;
    case Button::Arrow: return view.tool == EditTool::Arrow;
    case Button::Pen: return view.tool == EditTool::Pen;
    case Button::Text: return view.tool == EditTool::Text;
    case Button::Mosaic: return view.tool == EditTool::Mosaic;
    case Button::Number: return view.tool == EditTool::Number;
    case Button::Highlighter: return view.tool == EditTool::Highlighter;
    case Button::Redact: return view.tool == EditTool::Redact;
    case Button::Outline: return !view.style.filled;
    case Button::Solid: return view.style.filled;
    case Button::Color: return view.paletteOpen;
    case Button::SnapWindow: return view.snapWindow;
    case Button::Magnifier: return view.magnifier;
    default: return IsSwatch(button) && Index(button) - Index(Button::Red) == view.style.color;
    }
}

Button ToolButton(EditTool tool) noexcept {
    switch (tool) {
    case EditTool::Arrow: return Button::Arrow;
    case EditTool::Pen: return Button::Pen;
    case EditTool::Text: return Button::Text;
    case EditTool::Mosaic: return Button::Mosaic;
    case EditTool::Number: return Button::Number;
    case EditTool::Highlighter: return Button::Highlighter;
    case EditTool::Redact: return Button::Redact;
    default: return Button::Shapes;
    }
}

// 把常用控件先按组放入一行。组本身比屏幕更宽时，逐个控件折行以保持可点。
struct Rows {
    LONG limit;
    LONG height;
    LONG gap;
    LONG x = 0, y = 0, width = 0;

    void Group(LONG nextWidth, LONG separation, RECT& divider) noexcept {
        if (!x) return;
        if (x + separation + nextWidth > limit) {
            x = 0;
            y += height + gap;
            return;
        }
        const LONG middle = x + separation / 2;
        divider = {middle, y + height / 5, middle + 1, y + height * 4 / 5};
        x += separation - gap;
    }

    void Add(RECT& box, LONG itemWidth) noexcept {
        itemWidth = std::min(itemWidth, limit);
        if (x && x + gap + itemWidth > limit) {
            x = 0;
            y += height + gap;
        }
        if (x) x += gap;
        box = {x, y, x + itemWidth, y + height};
        x += itemWidth;
        width = std::max(width, x);
    }

    LONG Height() const noexcept { return width ? y + height : 0; }
};

RECT Place(const RECT& work, LONG left, LONG top, LONG width, LONG height) noexcept {
    width = std::min(width, work.right - work.left);
    height = std::min(height, work.bottom - work.top);
    left = std::clamp(left, work.left, work.right - width);
    top = std::clamp(top, work.top, work.bottom - height);
    return {left, top, left + width, top + height};
}

// 先尝试工具旁的理想位置，空间不足时检查已有面板的四边和工作区边缘。
// 所有候选都先限制在当前屏幕内，只移动新展开的面板，已经定位的主栏不参与重排。
RECT PlaceFree(const RECT& work, LONG left, LONG top, LONG width, LONG height, LONG gap,
               std::initializer_list<RECT> obstacles) noexcept {
    const auto clear = [&](const RECT& candidate) {
        RECT overlap{};
        for (const auto& obstacle : obstacles)
            if (IntersectRect(&overlap, &obstacle, &candidate)) return false;
        return true;
    };
    const RECT ideal = Place(work, left, top, width, height);
    if (clear(ideal)) return ideal;
    RECT closest{};
    auto distance = (std::numeric_limits<std::int64_t>::max)();
    const auto consider = [&](LONG x, LONG y) {
        const RECT candidate = Place(work, x, y, width, height);
        const auto cost = std::abs(std::int64_t(candidate.left) - ideal.left) +
                          std::abs(std::int64_t(candidate.top) - ideal.top);
        if (cost < distance && clear(candidate)) {
            closest = candidate;
            distance = cost;
        }
    };
    const auto row = [&](LONG y) {
        consider(left, y);
        consider(work.left, y);
        consider(work.right - width, y);
        for (const auto& rect : obstacles) {
            if (IsRectEmpty(&rect)) continue;
            consider(rect.left - gap - width, y);
            consider(rect.right + gap, y);
        }
    };
    row(top);
    row(work.top);
    row(work.bottom - height);
    for (const auto& rect : obstacles) {
        if (IsRectEmpty(&rect)) continue;
        row(rect.top - gap - height);
        row(rect.bottom + gap);
    }
    return closest;
}

void Offset(RECT& rect, LONG x, LONG y) noexcept {
    if (!IsRectEmpty(&rect)) OffsetRect(&rect, x, y);
}

LONG TextWidth(HWND window, HFONT font, const wchar_t* text) noexcept {
    HDC dc = GetDC(window);
    if (!dc) return 0;
    const auto previous = font ? SelectObject(dc, font) : nullptr;
    SIZE measured{};
    GetTextExtentPoint32W(dc, text, lstrlenW(text), &measured);
    if (previous) SelectObject(dc, previous);
    ReleaseDC(window, dc);
    return measured.cx;
}

void Caption(HDC dc, RECT rect, const wchar_t* value, COLORREF color, UINT alignment) noexcept {
    if (IsRectEmpty(&rect)) return;
    SetTextColor(dc, color);
    DrawTextW(dc, value, -1, &rect, alignment | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
}

// 始终在控件边界内绘制实线。内侧留一条底色，使选中或主操作使用同一突出色时也能认出焦点。
void FocusRing(HDC dc, RECT rect, UINT dpi, COLORREF focus, COLORREF surface) noexcept {
    const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
    const int width = std::max(2, Dip(2, dpi));
    const auto previous = SetDCBrushColor(dc, focus);
    for (int i = 0; i < width && !IsRectEmpty(&rect); ++i) {
        FrameRect(dc, &rect, brush);
        InflateRect(&rect, -1, -1);
    }
    SetDCBrushColor(dc, surface);
    if (!IsRectEmpty(&rect)) FrameRect(dc, &rect, brush);
    SetDCBrushColor(dc, previous);
}

}  // namespace

CaptureToolbar::Colors CaptureToolbar::ContrastColors(COLORREF background, COLORREF text, COLORREF highlight,
                                                     COLORREF highlightedText, COLORREF disabled) noexcept {
    Colors colors;
    colors.surface = background;
    colors.ink = colors.muted = colors.border = colors.alert = text;
    colors.disabled = disabled;
    colors.primary = colors.active = colors.focus = highlight;
    colors.onPrimary = highlightedText;
    colors.hover = colors.down = text;
    colors.contrast = true;
    return colors;
}

void CaptureToolbar::RefreshContrast() noexcept {
    HIGHCONTRASTW contrast{};
    contrast.cbSize = sizeof(contrast);
    if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) &&
        (contrast.dwFlags & HCF_HIGHCONTRASTON)) {
        colors_ = ContrastColors(GetSysColor(COLOR_WINDOW), GetSysColor(COLOR_WINDOWTEXT),
                                 GetSysColor(COLOR_HIGHLIGHT), GetSysColor(COLOR_HIGHLIGHTTEXT),
                                 GetSysColor(COLOR_GRAYTEXT));
    } else colors_ = {};
    if (!parent_) return;
    InvalidateSurfaces();
    for (const HWND control : controls_)
        if (control && IsWindowVisible(control)) InvalidateRect(control, nullptr, FALSE);
}

bool CaptureToolbar::Create(HWND parent, HINSTANCE instance, const ShortcutBindings& shortcuts) noexcept {
    parent_ = parent;
    RefreshContrast();
    moreHotkey_ = CanUseToolbarHotkey(shortcuts, kMoreHotkey);
    tooltip_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE, TOOLTIPS_CLASSW, nullptr,
                               WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP, 0, 0, 0, 0,
                               parent, nullptr, instance, nullptr);
    if (!tooltip_) return false;
    for (std::size_t i = 0; i < controls_.size(); ++i) {
        const auto button = static_cast<Button>(i);
        const auto& spec = kControls[i];
        const bool slider = button == Button::Size;
        const auto id = reinterpret_cast<HMENU>(kControlBase + i);
        controls_[i] = CreateWindowExW(0, slider ? TRACKBAR_CLASSW : L"BUTTON", spec.name,
            WS_CHILD | WS_TABSTOP | (slider ? TBS_NOTICKS : BS_OWNERDRAW), 0, 0, 0, 0, parent, id, instance, nullptr);
        if (!controls_[i]) return false;
        if (slider) {
            SendMessageW(controls_[i], TBM_SETLINESIZE, 0, 1);
        }
        // 两类控件都完整自绘，统一抑制提前擦背景；滑块仍保留系统键盘及拖动行为。
        if (!SetWindowSubclass(controls_[i], ButtonProc, 1, reinterpret_cast<DWORD_PTR>(this))) return false;
        wchar_t key[96]{};
        if (spec.fallback.key) {
            if (CanUseToolbarHotkey(shortcuts, spec.fallback)) FormatHotkey(spec.fallback, key);
        } else if (spec.shortcut != Shortcut::Count) {
            const auto binding = shortcuts[ShortcutIndex(spec.shortcut)];
            if (binding.key) FormatHotkey(binding, key);
        }
        auto& label = tooltipText_[i];
        if (*key) std::swprintf(label.data(), label.size(), L"%ls（%ls）", spec.name, key);
        else lstrcpynW(label.data(), spec.name, static_cast<int>(label.size()));
        // 保留原控件名，悬停和折叠菜单额外说明作用范围与输出去向。
        const auto explain = [&](const wchar_t* text) {
            const auto end = std::wcslen(label.data());
            lstrcpynW(label.data() + end, text, static_cast<int>(label.size() - end));
        };
        if (button == Button::LongCapture) explain(L" · 滚动拼接选区内的内容");
        if (button == Button::RecordGif) explain(L" · 录制选区内的动态画面");
        if (button == Button::Number) explain(L" · 单击依次添加序号");
        if (button == Button::Highlighter) explain(L" · 拖动添加半透明笔迹");
        if (button == Button::Redact) explain(L" · 拖出不透明矩形遮住内容");
        if (button == Button::Copy) explain(L" · 将带标注的图片复制到剪贴板");
        if (button == Button::Cancel) explain(L" · 取消当前操作，或放弃本次截图");
        if (i == Index(Button::Undo)) undoTip_ = label;
        if (i == Index(Button::Redo)) redoTip_ = label;
        TOOLINFOW tip{};
        tip.cbSize = sizeof(tip);
        tip.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
        tip.hwnd = parent;
        tip.uId = reinterpret_cast<UINT_PTR>(controls_[i]);
        tip.lpszText = label.data();
        if (!SendMessageW(tooltip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tip))) return false;
    }
    const Hotkey fullscreen = shortcuts[ShortcutIndex(Shortcut::Fullscreen)];
    if (fullscreen.key) {
        wchar_t key[96]{};
        FormatHotkey(fullscreen, key);
        std::swprintf(hintText_, std::size(hintText_), L"拖拽选择区域　·　全屏 %ls", key);
    } else {
        lstrcpynW(hintText_, L"拖拽选择区域", static_cast<int>(std::size(hintText_)));
    }
    // 开始提示与尺寸标签分别使用不同的文本，重选后仍能显示配置中的全屏键。
    return true;
}

void CaptureToolbar::UpdateTip(ToolbarButton button, const wchar_t* text) noexcept {
    auto& label = tooltipText_[Index(button)];
    if (!lstrcmpW(label.data(), text)) return;
    lstrcpynW(label.data(), text, static_cast<int>(label.size()));
    TOOLINFOW tip{};
    tip.cbSize = sizeof(tip);
    tip.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    tip.hwnd = parent_;
    tip.uId = reinterpret_cast<UINT_PTR>(controls_[Index(button)]);
    tip.lpszText = label.data();
    SendMessageW(tooltip_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&tip));
}

void CaptureToolbar::HistoryTips(const wchar_t* undo, const wchar_t* redo) noexcept {
    const auto update = [&](Button button, const auto& base, const wchar_t* action) {
        std::array<wchar_t, 128> text{};
        std::swprintf(text.data(), text.size(), L"%ls%ls%ls", base.data(), *action ? L" · " : L"", action);
        UpdateTip(button, text.data());
    };
    update(Button::Undo, undoTip_, undo);
    update(Button::Redo, redoTip_, redo);
}

void CaptureToolbar::Close() noexcept {
    if (tooltip_) DestroyWindow(std::exchange(tooltip_, nullptr));
    for (auto& control : controls_) if (control) DestroyWindow(std::exchange(control, nullptr));
    hovered_ = parent_ = nullptr;
    font_.reset();
    copyTextWidth_ = 0;
    dimensionFont_.reset();
    main_ = options_ = palette_ = dimension_ = status_ = sizeLabel_ = valueLabel_ = {};
    separators_.fill({});
    controlBounds_.fill({});
    grip_ = {};
    manualPosition_.reset();
    overflow_.fill(false);
    layoutValid_ = dragging_ = false;
    dimensionWidth_ = 0;
    controlPaintBuffer_.Reset();
}

void CaptureToolbar::InvalidateSurfaces(bool barsOnly) const noexcept {
    for (auto rect : {main_, options_, palette_, barsOnly ? RECT{} : dimension_, barsOnly ? RECT{} : status_}) {
        if (IsRectEmpty(&rect)) continue;
        InflateRect(&rect, 2, 2);
        InvalidateRect(parent_, &rect, FALSE);
    }
}

void CaptureToolbar::SetDragging(bool dragging) noexcept {
    if (dragging_ == dragging) return;
    dragging_ = dragging;
    layoutValid_ = false;
    if (!dragging) return;
    SendMessageW(tooltip_, TTM_POP, 0, 0);
    hovered_ = nullptr;
    // 隐藏后原来的子窗口矩形不再被 WS_CLIPCHILDREN 排除。由父窗口一次补齐底图和图标。
    for (const auto control : controls_) {
        if (GetWindowLongPtrW(control, GWL_STYLE) & WS_VISIBLE)
            SetWindowPos(control, nullptr, 0, 0, 0, 0, SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE |
                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
    }
    InvalidateSurfaces(true);
}

void CaptureToolbar::Hide() noexcept {
    layoutValid_ = false;
    InvalidateSurfaces();
    SendMessageW(tooltip_, TTM_POP, 0, 0);
    for (const auto control : controls_) ShowWindow(control, SW_HIDE);
    hovered_ = nullptr;
    grip_ = {};
    overflow_.fill(false);
    main_ = options_ = palette_ = dimension_ = status_ = sizeLabel_ = valueLabel_ = {};
    separators_.fill({});
}

void CaptureToolbar::MoveBy(POINT delta) noexcept {
    if (view_.document || IsRectEmpty(&grip_) || (!delta.x && !delta.y)) return;
    const auto& work = lastWork_.bounds;
    manualPosition_ = POINT{
        static_cast<LONG>(std::clamp<std::int64_t>(std::int64_t(main_.left) + delta.x, work.left, work.right)),
        static_cast<LONG>(std::clamp<std::int64_t>(std::int64_t(main_.top) + delta.y, work.top, work.bottom))
    };
    layoutValid_ = false;
}

bool CaptureToolbar::OverlapsBars(const RECT& rect) const noexcept {
    RECT overlap{};
    return IntersectRect(&overlap, &rect, &main_) || IntersectRect(&overlap, &rect, &options_) ||
           IntersectRect(&overlap, &rect, &palette_);
}

void CaptureToolbar::LayoutDimension(const ToolbarArea& screen, const RECT& selection) noexcept {
    const UINT dpi = screen.dpi;
    RECT next{};
    wchar_t text[128]{};
    const bool fontChanged = dimensionDpi_ != dpi || !dimensionFont_;
    if (!IsRectEmpty(&selection) && !IsRectEmpty(&screen.bounds)) {
        if (fontChanged) dimensionFont_.reset(CreateUiFont(dpi));
        std::swprintf(text, std::size(text), L"%ld × %ld 像素",
                      selection.right - selection.left, selection.bottom - selection.top);
        if (fontChanged || !dimensionWidth_ || lstrcmpW(text, dimensionText_))
            dimensionWidth_ = TextWidth(parent_, dimensionFont_.get(), text) + Dip(16, dpi);
        const LONG height = Dip(24, dpi), gap = Dip(6, dpi);
        const LONG above = selection.top - gap - height;
        next = Place(screen.bounds, selection.left, above, dimensionWidth_, height);
        if (above < screen.bounds.top || OverlapsBars(next)) {
            const LONG inset = std::min(gap, selection.bottom - selection.top - 1);
            next = PlaceFree(screen.bounds, selection.left, selection.top + inset, dimensionWidth_, height,
                             gap, {main_, options_, palette_});
        }
    }
    if (EqualRect(&dimension_, &next) && !lstrcmpW(text, dimensionText_) && !fontChanged) return;
    if (!IsRectEmpty(&dimension_)) InvalidateRect(parent_, &dimension_, FALSE);
    dimension_ = next;
    dimensionDpi_ = dpi;
    lstrcpynW(dimensionText_, text, static_cast<int>(std::size(dimensionText_)));
    if (!IsRectEmpty(&dimension_)) InvalidateRect(parent_, &dimension_, FALSE);
    layoutValid_ = false;
}

void CaptureToolbar::Layout(const ToolbarArea& workArea, const ToolbarArea& labelScreen, const RECT& selection,
                            const ToolbarView& view, const wchar_t* status) noexcept {
    if (IsRectEmpty(&workArea.bounds)) {
        Hide();
        return;
    }
    const auto sameView = [](const ToolbarView& a, const ToolbarView& b) {
        return a.tool == b.tool && a.style.width == b.style.width && a.style.textSize == b.style.textSize &&
            a.style.color == b.style.color && a.style.filled == b.style.filled && a.canUndo == b.canUndo &&
            a.canRedo == b.canRedo && a.paletteOpen == b.paletteOpen && a.document == b.document &&
            a.imageSize.cx == b.imageSize.cx && a.imageSize.cy == b.imageSize.cy &&
            a.snapWindow == b.snapWindow && a.reuseArea == b.reuseArea && a.magnifier == b.magnifier;
    };
    wchar_t nextStatus[128]{};
    lstrcpynW(nextStatus, status ? status : L"", static_cast<int>(std::size(nextStatus)));
    if (layoutValid_ && sameView(view_, view) && EqualRect(&lastWork_.bounds, &workArea.bounds) &&
        lastWork_.dpi == workArea.dpi && EqualRect(&lastLabelScreen_.bounds, &labelScreen.bounds) &&
        lastLabelScreen_.dpi == labelScreen.dpi && EqualRect(&lastSelection_, &selection) &&
        !lstrcmpW(nextStatus, statusText_)) return;
    const bool viewChanged = !layoutValid_ || !sameView(view_, view) || dpi_ != workArea.dpi;
    const bool documentChanged = (!dragging_ && !layoutValid_) || view_.document != view.document;
    const auto previousStatus = status_;
    InvalidateSurfaces(dragging_ && !IsRectEmpty(&selection));
    if (!dragging_) SendMessageW(tooltip_, TTM_POP, 0, 0);
    const UINT dpi = workArea.dpi;
    if (dpi_ != dpi || !font_) {
        dpi_ = dpi;
        font_.reset(CreateUiFont(dpi_));
        copyTextWidth_ = std::max<LONG>(Dip(26, dpi), TextWidth(parent_, font_.get(), L"复制"));
    }
    view_ = view;
    main_ = options_ = palette_ = status_ = sizeLabel_ = valueLabel_ = {};
    // 选区不随工具栏移动，保留尺寸标签旧位置供 LayoutDimension 按需更新。
    if (!dragging_ || IsRectEmpty(&selection)) dimension_ = {};
    separators_.fill({});
    lstrcpynW(statusText_, status ? status : L"", static_cast<int>(std::size(statusText_)));

    RECT work = workArea.bounds;
    InflateRect(&work, -std::min<LONG>(Dip(8, dpi), (work.right - work.left - 1) / 2),
                -std::min<LONG>(Dip(8, dpi), (work.bottom - work.top - 1) / 2));
    const LONG available = work.right - work.left;
    const LONG pad = std::min<LONG>(Dip(5, dpi), (available - 1) / 2);
    const LONG gap = Dip(6, dpi);
    const LONG inner = available - 2 * pad;
    const LONG spacing = Dip(2, dpi);
    const LONG dividerGap = Dip(13, dpi);
    const LONG gripWidth = view.document ? 0L : std::min<LONG>(Dip(18, dpi), std::max(1L, inner / 9));
    const LONG mainButton = Dip(36, dpi);
    // 优先保留文字。通常同时显示对钩和“复制”，极窄工作区省略对钩，仍留出文字左右边距。
    const LONG fullCopy = std::max<LONG>(Dip(76, dpi), copyTextWidth_ + Dip(42, dpi));
    const LONG compactCopy = std::max<LONG>(Dip(44, dpi), copyTextWidth_ + Dip(12, dpi));
    const LONG actionRoom = inner - (gripWidth ? gripWidth + spacing : 0) - dividerGap - spacing;
    const LONG copyWidth = actionRoom >= fullCopy + 2 * mainButton ? fullCopy : compactCopy;
    const LONG buttonWidth = std::clamp<LONG>((actionRoom - copyWidth) / 2, Dip(28, dpi), mainButton);
    const LONG optionButton = Dip(32, dpi);
    const bool selected = !IsRectEmpty(&selection);
    std::array<RECT, kCount> boxes{};
    // 折叠的控件数量只取决于可用宽度和会话类型。切换工具、展开颜色或撤销不会使主按钮跳行。
    constexpr Button collapseOrder[]{
        Button::Reselect, Button::Redo, Button::Fullscreen, Button::Number, Button::Highlighter,
        Button::RecordGif, Button::LongCapture, Button::Pin, Button::Pen, Button::Mosaic,
        Button::Redact, Button::Undo, Button::Shapes, Button::Save,
        Button::Text, Button::Arrow, Button::Select, Button::Cancel
    };
    Rows main{inner, mainButton, spacing};
    overflow_.fill(false);
    // 有选区的截图和长图编辑都保留“更多”，组合输出始终在其中，不改变原有保存图标的行为。
    overflow_[Index(Button::SaveAndCopy)] = selected;
    overflow_[Index(Button::QuickSave)] = selected;
    overflow_[Index(Button::Magnifier)] = true;
    for (const auto command : {Button::ExactSize, Button::ReuseArea, Button::SnapWindow})
        overflow_[Index(command)] = !view.document;
    std::array<wchar_t, 128> more{};
    const auto* summary = view.document ? L"保存并复制、快速保存、像素放大镜" :
        selected ? L"保存并复制、快速保存、选区设置、像素放大镜" : L"输入宽高、复用选区、识别窗口、像素放大镜";
    std::swprintf(more.data(), more.size(), L"更多操作%ls · %ls", moreHotkey_ ? L"（F10）" : L"", summary);
    UpdateTip(Button::More, more.data());
    const auto layoutMain = [&] {
        main = Rows{inner, mainButton, spacing};
        boxes.fill({});
        separators_.fill({});
        grip_ = {};
        if (gripWidth) main.Add(grip_, gripWidth);
        const auto group = [&](Button first, Button last, std::size_t index) {
            LONG count = 0;
            for (auto i = Index(first); i <= Index(last); ++i) if (!overflow_[i]) ++count;
            if (!count) return;
            const LONG width = count * buttonWidth + (count - 1) * spacing +
                               (first == Button::Copy ? copyWidth - buttonWidth : 0);
            if (index && main.x > gripWidth) main.Group(width, dividerGap, separators_[index - 1]);
            for (auto i = Index(first); i <= Index(last); ++i)
                if (!overflow_[i]) main.Add(boxes[i], i == Index(Button::Copy) ? copyWidth : buttonWidth);
        };
        if (selected) {
            group(Button::Select, view.document ? Button::Select : Button::RecordGif, 0);
            group(Button::Shapes, Button::Redact, 1);
            group(Button::Undo, Button::Redo, 2);
            group(Button::Pin, Button::Save, 3);
            group(Button::Cancel, Button::Cancel, 4);
            group(Button::Copy, Button::More, 5);
        } else {
            main.Add(boxes[Index(Button::Fullscreen)], buttonWidth);
            main.Add(boxes[Index(Button::Cancel)], buttonWidth);
            if (!view.document) main.Add(boxes[Index(Button::More)], buttonWidth);
        }
    };
    layoutMain();
    for (const auto button : collapseOrder) {
        if (!selected || main.Height() <= mainButton) break;
        if (IsRectEmpty(&boxes[Index(button)])) continue;
        overflow_[Index(button)] = true;
        layoutMain();
    }
    // 窄屏仍有标注槽位时，优先显示当前工具。仅在同组等宽替换，保证复制、取消和更多始终在原位。
    const auto tool = ToolButton(view.tool);
    if (selected && view.tool != EditTool::Select && overflow_[Index(tool)]) {
        for (auto i = Index(Button::Redact); i >= Index(Button::Shapes); --i) {
            if (overflow_[i]) continue;
            overflow_[i] = true;
            overflow_[Index(tool)] = false;
            layoutMain();
            break;
        }
    }

    Rows options{inner, optionButton, spacing};
    const bool shapes = IsShape(view.tool);
    const bool fillControls = shapes && view.tool != EditTool::Line;
    const bool hasOptions = selected && (shapes || view.tool == EditTool::Arrow || view.tool == EditTool::Pen ||
                                        UsesTextSize(view.tool) || view.tool == EditTool::Highlighter ||
                                        view.tool == EditTool::Redact);
    const bool hasSize = hasOptions && view.tool != EditTool::Redact && (!fillControls || !view.style.filled);
    if (hasOptions) {
        if (shapes) {
            for (auto i = Index(Button::Rectangle); i <= Index(Button::Line); ++i) options.Add(boxes[i], optionButton);
        }
        if (fillControls) {
            options.Group(2 * optionButton + spacing, dividerGap, separators_[5]);
            options.Add(boxes[Index(Button::Outline)], optionButton);
            options.Add(boxes[Index(Button::Solid)], optionButton);
        }
        if (hasSize) {
            const LONG sizeWidth = Dip(34, dpi);
            const LONG valueWidth = Dip(25, dpi);
            const LONG sliderWidth = std::clamp<LONG>(inner - sizeWidth - valueWidth - 2 * spacing,
                                                      Dip(50, dpi), Dip(122, dpi));
            options.Group(sizeWidth + sliderWidth + valueWidth + spacing * 2, dividerGap, separators_[6]);
            options.Add(sizeLabel_, sizeWidth);
            options.Add(boxes[Index(Button::Size)], sliderWidth);
            options.Add(valueLabel_, valueWidth);
        }
        options.Add(boxes[Index(Button::Color)], Dip(42, dpi));
    }

    Rows palette{inner, Dip(26, dpi), spacing};
    if (hasOptions && view.paletteOpen) {
        for (auto i = Index(Button::Red); i <= Index(Button::Black); ++i) palette.Add(boxes[i], palette.height);
    }
    const LONG tagHeight = Dip(24, dpi);
    const LONG mainHeight = main.Height() + 2 * pad;
    const LONG mainWidth = main.width + 2 * pad;
    const LONG optionHeight = hasOptions ? options.Height() + 2 * pad : 0;
    const LONG paletteHeight = palette.width ? palette.Height() + 2 * pad : 0;
    // 先独立定位主栏，参数区再选择朝向。向上时也只为主栏本身预留高度。
    const bool below = work.bottom - selection.bottom >= mainHeight + gap;
    const bool above = !below && selection.top - work.top >= mainHeight + gap;
    LONG desiredTop = work.top + tagHeight + gap;
    if (selected) desiredTop = below ? selection.bottom + gap : (above ? selection.top : selection.bottom) - gap - mainHeight;
    POINT origin{selected ? selection.right - mainWidth : (work.left + work.right - mainWidth) / 2, desiredTop};
    if (view.document) origin = {work.left, work.top + gap};
    else if (manualPosition_) origin = *manualPosition_;
    main_ = Place(work, origin.x, origin.y, mainWidth, mainHeight);
    Offset(grip_, main_.left + pad, main_.top + pad);
    if (hasOptions) {
        const auto& activeBox = boxes[Index(overflow_[Index(tool)] ? Button::More : tool)];
        const LONG roomBelow = work.bottom - main_.bottom;
        const LONG roomAbove = main_.top - work.top;
        // 预留一行色板，避免点开颜色时参数栏和颜色按钮突然交换方向。
        const LONG desiredSpace = 2 * gap + optionHeight + palette.height + 2 * pad;
        const bool downward = view.document ||
            ((roomBelow >= desiredSpace && roomAbove >= desiredSpace)
                ? main_.top >= selection.top : roomBelow >= roomAbove);
        options_ = PlaceFree(work, main_.left + activeBox.left,
                             downward ? main_.bottom + gap : main_.top - gap - optionHeight,
                             options.width + 2 * pad, optionHeight, gap, {main_});
        if (paletteHeight && !IsRectEmpty(&options_)) {
            const auto& colorBox = boxes[Index(Button::Color)];
            palette_ = PlaceFree(work, options_.left + colorBox.right - palette.width,
                                 downward ? options_.bottom + gap : options_.top - gap - paletteHeight,
                                 palette.width + 2 * pad, paletteHeight, gap, {main_, options_});
        }
    }
    for (std::size_t i = 0; i < separators_.size(); ++i) {
        const auto& area = i < 5 ? main_ : options_;
        if (IsRectEmpty(&area)) separators_[i] = {};
        else Offset(separators_[i], area.left + pad, area.top + pad);
    }
    if (IsRectEmpty(&options_)) sizeLabel_ = valueLabel_ = {};
    Offset(sizeLabel_, options_.left + pad, options_.top + pad);
    Offset(valueLabel_, options_.left + pad, options_.top + pad);

    if (selected) {
        if (view.document) {
            if (!dimensionFont_ || dimensionDpi_ != labelScreen.dpi) dimensionFont_.reset(CreateUiFont(labelScreen.dpi));
            dimensionDpi_ = labelScreen.dpi;
            dimensionWidth_ = 0;
            std::swprintf(dimensionText_, std::size(dimensionText_), L"%ld × %ld 像素", view.imageSize.cx, view.imageSize.cy);
            const LONG top = std::max({main_.bottom, options_.bottom, palette_.bottom}) + gap;
            dimension_ = PlaceFree(work, work.left + gap, top, Dip(220, dpi), tagHeight, gap, {main_, options_, palette_});
        } else LayoutDimension(labelScreen, selection);
    } else {
        dimensionFont_.reset();
        dimensionDpi_ = dpi;
        if (view.snapWindow && available >= Dip(340, dpi))
            std::swprintf(dimensionText_, std::size(dimensionText_), L"单击选窗口　·　%ls", hintText_);
        else lstrcpynW(dimensionText_, hintText_, static_cast<int>(std::size(dimensionText_)));
        const LONG width = TextWidth(parent_, font_.get(), dimensionText_) + Dip(16, dpi);
        dimension_ = PlaceFree(work, (work.left + work.right - width) / 2, main_.top - gap - tagHeight,
                               width, tagHeight, gap, {main_});
    }
    if (*statusText_) {
        const LONG width = TextWidth(parent_, font_.get(), statusText_) + Dip(16, dpi);
        const bool alongside = dimension_.right + gap + width <= work.right;
        status_ = PlaceFree(work, alongside ? dimension_.right + gap : dimension_.left,
                            alongside ? dimension_.top : dimension_.bottom + gap,
                            width, tagHeight, gap, {main_, options_, palette_, dimension_});
    }

    if (bool(IsWindowEnabled(controls_[Index(Button::Undo)])) != view.canUndo) EnableWindow(controls_[Index(Button::Undo)], view.canUndo);
    if (documentChanged) SetWindowTextW(controls_[Index(Button::Select)], view.document ? L"移动视图" : L"调整选区");
    UpdateTip(Button::Select, view.document ? L"移动视图" : L"调整选区");
    if (bool(IsWindowEnabled(controls_[Index(Button::Redo)])) != view.canRedo) EnableWindow(controls_[Index(Button::Redo)], view.canRedo);
    const auto reuse = controls_[Index(Button::ReuseArea)];
    if (bool(IsWindowEnabled(reuse)) != view.reuseArea) EnableWindow(reuse, view.reuseArea);
    if (hasSize) {
        const bool text = UsesTextSize(view.tool);
        const HWND slider = controls_[Index(Button::Size)];
        value_ = text ? view.style.textSize : view.style.width;
        const wchar_t* name = SizeName(view.tool);
        if (lstrcmpW(tooltipText_[Index(Button::Size)].data(), name)) {
            SetWindowTextW(slider, name);
            UpdateTip(Button::Size, name);
        }
        const int minimum = text ? ToolbarStyle::kMinTextSize : ToolbarStyle::kMinWidth;
        const int maximum = text ? ToolbarStyle::kMaxTextSize : ToolbarStyle::kMaxWidth;
        if (SendMessageW(slider, TBM_GETRANGEMIN, 0, 0) != minimum || SendMessageW(slider, TBM_GETRANGEMAX, 0, 0) != maximum)
            SendMessageW(slider, TBM_SETRANGE, FALSE, MAKELPARAM(minimum, maximum));
        if (SendMessageW(slider, TBM_GETPOS, 0, 0) != value_) SendMessageW(slider, TBM_SETPOS, TRUE, value_);
    }
    for (std::size_t i = 0; i < controls_.size(); ++i) {
        RECT box = boxes[i];
        if (IsRectEmpty(&box)) {
            if (GetWindowLongPtrW(controls_[i], GWL_STYLE) & WS_VISIBLE) ShowWindow(controls_[i], SW_HIDE);
            controlBounds_[i] = {};
            continue;
        }
        const auto& area = i < Index(Button::Rectangle) ? main_ : i < Index(Button::Red) ? options_ : palette_;
        OffsetRect(&box, area.left + pad, area.top + pad);
        if (!IntersectRect(&box, &box, &area)) {
            if (GetWindowLongPtrW(controls_[i], GWL_STYLE) & WS_VISIBLE) ShowWindow(controls_[i], SW_HIDE);
            controlBounds_[i] = {};
            continue;
        }
        if (dragging_) {
            controlBounds_[i] = box;
            continue;
        }
        const bool moved = !EqualRect(&controlBounds_[i], &box);
        const bool shown = (GetWindowLongPtrW(controls_[i], GWL_STYLE) & WS_VISIBLE) != 0;
        if (moved || !shown) SetWindowPos(controls_[i], nullptr, box.left, box.top, box.right - box.left, box.bottom - box.top,
                                        SWP_NOACTIVATE | SWP_NOZORDER | SWP_SHOWWINDOW);
        controlBounds_[i] = box;
        if (moved || !shown || viewChanged) InvalidateRect(controls_[i], nullptr, FALSE);
    }
    if (dragging_ && !EqualRect(&previousStatus, &status_)) {
        if (!IsRectEmpty(&previousStatus)) InvalidateRect(parent_, &previousStatus, FALSE);
        if (!IsRectEmpty(&status_)) InvalidateRect(parent_, &status_, FALSE);
    }
    InvalidateSurfaces(dragging_ && !IsRectEmpty(&selection));
    lastWork_ = workArea;
    lastLabelScreen_ = labelScreen;
    lastSelection_ = selection;
    layoutValid_ = true;
}

int CaptureToolbar::Bottom() const noexcept {
    return std::max({main_.bottom, options_.bottom, palette_.bottom, dimension_.bottom, status_.bottom});
}

bool CaptureToolbar::Overlaps(const RECT& box) const noexcept {
    RECT hit{};
    for (const auto& panel : {main_, options_, palette_, dimension_, status_})
        if (IntersectRect(&hit, &panel, &box)) return true;
    return false;
}

bool CaptureToolbar::Contains(POINT client) const noexcept {
    return PtInRect(&main_, client) || PtInRect(&options_, client) || PtInRect(&palette_, client);
}

std::optional<ToolbarButton> CaptureToolbar::Clicked(WPARAM command, LPARAM sender) const noexcept {
    const auto id = LOWORD(command);
    if (HIWORD(command) != BN_CLICKED || id < kControlBase || id >= kControlBase + kCount) return std::nullopt;
    const auto index = id - kControlBase;
    const auto button = static_cast<Button>(index);
    if (button == Button::Size || !sender || controls_[index] != reinterpret_cast<HWND>(sender)) return std::nullopt;
    if (button >= Button::ExactSize && (!overflow_[index] || !IsWindowEnabled(controls_[index]))) return std::nullopt;
    if (button != Button::More) return button;

    // 复用正式按钮的名称、快捷键、当前状态和禁用条件。对同一命令只走一次遮罩分发。
    const MenuHandle menu(CreatePopupMenu());
    RECT rect{};
    if (!menu || !GetWindowRect(controls_[index], &rect)) return std::nullopt;
    const auto append = [&](std::size_t i) {
        UINT flags = MF_STRING;
        if (!IsWindowEnabled(controls_[i])) flags |= MF_GRAYED;
        if (Active(static_cast<Button>(i), view_)) flags |= MF_CHECKED;
        AppendMenuW(menu.get(), flags, kControlBase + i, tooltipText_[i].data());
    };
    // 主栏折叠项归入相应功能组。首组的第一项固定为“保存并复制”，没有可见项的组不加分隔线。
    const auto group = [&](std::initializer_list<Button> buttons) {
        bool first = true;
        for (const auto command : buttons) {
            const auto i = Index(command);
            if (!overflow_[i]) continue;
            if (first && GetMenuItemCount(menu.get()) > 0) AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
            append(i);
            first = false;
        }
    };
    group({Button::SaveAndCopy, Button::QuickSave, Button::Pin, Button::Save});
    group({Button::ExactSize, Button::ReuseArea, Button::SnapWindow, Button::Magnifier});
    group({Button::Select, Button::Reselect, Button::Fullscreen, Button::LongCapture, Button::RecordGif});
    group({Button::Shapes, Button::Arrow, Button::Pen, Button::Text, Button::Mosaic,
           Button::Number, Button::Highlighter, Button::Redact});
    group({Button::Undo, Button::Redo});
    group({Button::Cancel});
    if (GetMenuItemCount(menu.get()) <= 0) return std::nullopt;
    SendMessageW(tooltip_, TTM_POP, 0, 0);
    TPMPARAMS params{sizeof(TPMPARAMS), rect};
    const UINT choice = TrackPopupMenuEx(menu.get(), TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_RIGHTALIGN,
                                         rect.right, rect.bottom, parent_, &params);
    if (choice < kControlBase || choice >= kControlBase + kCount || !overflow_[choice - kControlBase] ||
        !IsWindowEnabled(controls_[choice - kControlBase]))
        return std::nullopt;
    return static_cast<Button>(choice - kControlBase);
}

bool CaptureToolbar::IsButton(HWND window) const noexcept {
    return window && !IsSlider(window) && std::ranges::find(controls_, window) != controls_.end();
}

bool CaptureToolbar::IsSlider(HWND window) const noexcept {
    return window && window == controls_[Index(Button::Size)];
}

int CaptureToolbar::SliderValue() const noexcept {
    return static_cast<int>(SendMessageW(controls_[Index(Button::Size)], TBM_GETPOS, 0, 0));
}

void CaptureToolbar::SetValue(int value) noexcept {
    if (value_ == value) return;
    value_ = value;
    if (UsesTextSize(view_.tool)) view_.style.textSize = value;
    else view_.style.width = value;
    if (!IsRectEmpty(&valueLabel_)) InvalidateRect(parent_, &valueLabel_, FALSE);
}

LRESULT CALLBACK CaptureToolbar::ButtonProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
                                           UINT_PTR id, DWORD_PTR data) noexcept {
    auto& self = *reinterpret_cast<CaptureToolbar*>(data);
    if (message == WM_ERASEBKGND) return 1;
    if (message == WM_MOUSEMOVE && self.hovered_ != window) {
        const HWND previous = std::exchange(self.hovered_, window);
        if (previous) InvalidateRect(previous, nullptr, FALSE);
        TRACKMOUSEEVENT tracking{sizeof(tracking), TME_LEAVE, window, 0};
        TrackMouseEvent(&tracking);
        InvalidateRect(window, nullptr, FALSE);
    } else if (message == WM_MOUSELEAVE && self.hovered_ == window) {
        self.hovered_ = nullptr;
        InvalidateRect(window, nullptr, FALSE);
    } else if (message == WM_SETFOCUS || message == WM_KILLFOCUS) {
        // 滑块由父窗口完整自绘，同样需要在焦点转移时刷新。
        InvalidateRect(window, nullptr, FALSE);
    } else if (message == WM_NCDESTROY) {
        RemoveWindowSubclass(window, ButtonProc, id);
    }
    return DefSubclassProc(window, message, wparam, lparam);
}

void CaptureToolbar::Paint(HDC dc) const noexcept {
    if (IsRectEmpty(&main_) && IsRectEmpty(&dimension_)) return;
    {
        Graphics graphics(dc);
        Smooth(graphics);
        for (const auto* rect : {&main_, &options_, &palette_, &status_, &dimension_}) {
            if (IsRectEmpty(rect)) continue;
            auto box = Box(*rect);
            box.Inflate(-0.5f, -0.5f);
            const UINT dpi = rect == &dimension_ ? dimensionDpi_ : dpi_;
            Rounded(graphics, box, static_cast<float>(Dip(10, dpi)), colors_.surface, &colors_.border);
        }
        const SolidBrush divider(Opaque(colors_.border));
        for (const auto& rect : separators_) {
            if (!IsRectEmpty(&rect)) graphics.FillRectangle(&divider, Box(rect));
        }
        if (!IsRectEmpty(&grip_)) {
            const SolidBrush dots(Opaque(colors_.muted));
            const int size = std::max(2, Dip(3, dpi_));
            const int pitch = Dip(6, dpi_);
            const int left = (grip_.left + grip_.right - pitch - size) / 2;
            const int top = (grip_.top + grip_.bottom - size) / 2 - pitch;
            for (int row = 0; row < 3; ++row)
                for (int column = 0; column < 2; ++column)
                    graphics.FillEllipse(&dots, left + column * pitch, top + row * pitch, size, size);
        }
    }
    const auto previous = font_ ? SelectObject(dc, font_.get()) : nullptr;
    const int oldMode = SetBkMode(dc, TRANSPARENT);
    const auto oldText = GetTextColor(dc);
    if (!IsRectEmpty(&dimension_)) {
        const auto previousLabel = dimensionFont_ ? SelectObject(dc, dimensionFont_.get()) : nullptr;
        RECT text = dimension_;
        InflateRect(&text, -Dip(8, dimensionDpi_), 0);
        Caption(dc, text, dimensionText_, colors_.ink, DT_CENTER);
        if (previousLabel) SelectObject(dc, previousLabel);
    }
    RECT statusText = status_;
    InflateRect(&statusText, -Dip(8, dpi_), 0);
    Caption(dc, statusText, statusText_, colors_.ink, DT_LEFT);
    Caption(dc, sizeLabel_, SizeName(view_.tool), colors_.muted, DT_CENTER);
    wchar_t number[12]{};
    std::swprintf(number, std::size(number), L"%d", value_);
    Caption(dc, valueLabel_, number, colors_.ink, DT_CENTER);
    SetTextColor(dc, oldText);
    SetBkMode(dc, oldMode);
    if (previous) SelectObject(dc, previous);
    if (dragging_) PaintDragControls(dc);
}

void CaptureToolbar::PaintDragControls(HDC dc) const noexcept {
    for (std::size_t i = 0; i < controls_.size(); ++i) {
        const auto& box = controlBounds_[i];
        if (IsRectEmpty(&box) || !RectVisible(dc, &box)) continue;
        const int saved = SaveDC(dc);
        if (!saved) continue;
        // 与原生按钮收到的 DC 一样，以控件左上角为原点，同时保留父窗口的局部更新偏移。
        OffsetViewportOrgEx(dc, box.left, box.top, nullptr);
        if (i == Index(Button::Size)) {
            NMCUSTOMDRAW draw{};
            draw.hdr.hwndFrom = controls_[i];
            draw.hdr.code = NM_CUSTOMDRAW;
            draw.dwDrawStage = CDDS_PREPAINT;
            draw.hdc = dc;
            DrawSlider(draw.hdr);
        } else {
            DRAWITEMSTRUCT draw{};
            draw.CtlType = ODT_BUTTON;
            draw.CtlID = kControlBase + static_cast<UINT>(i);
            draw.hwndItem = controls_[i];
            draw.itemState = IsWindowEnabled(controls_[i]) ? 0 : ODS_DISABLED;
            draw.hDC = dc;
            draw.rcItem = {0, 0, box.right - box.left, box.bottom - box.top};
            DrawButton(draw);
        }
        RestoreDC(dc, saved);
    }
}

bool CaptureToolbar::DrawButton(const DRAWITEMSTRUCT& item) const noexcept {
    if (item.CtlID < kControlBase || item.CtlID >= kControlBase + kCount || !IsButton(item.hwndItem)) return false;
    const auto button = static_cast<Button>(item.CtlID - kControlBase);
    const bool enabled = !(item.itemState & ODS_DISABLED);
    const bool active = Active(button, view_);
    const bool pressed = enabled && (item.itemState & ODS_SELECTED);
    const bool hovered = enabled && item.hwndItem == hovered_;
    const bool copy = button == Button::Copy;
    const bool primary = copy && enabled;
    const bool focused = (item.itemState & ODS_FOCUS) || GetFocus() == item.hwndItem;
    COLORREF ink = !enabled ? colors_.disabled : button == Button::Cancel ? colors_.alert : colors_.ink;
    COLORREF shade = pressed ? colors_.down : hovered ? colors_.hover : colors_.active;
    if (colors_.contrast) {
        // 高对比度主题的每种底色只搭配其系统指定的文字色，避免深底黑字或浅底白字。
        if (pressed || hovered) ink = colors_.surface;
        else if (primary || active) ink = colors_.onPrimary;
    } else if (primary) {
        shade = pressed ? RGB(0, 78, 47) : hovered ? RGB(0, 97, 58) : colors_.primary;
        ink = colors_.onPrimary;
    } else if (button == Button::Cancel && (hovered || pressed)) {
        shade = pressed ? RGB(255, 209, 209) : RGB(255, 233, 234);
    }
    RECT glyph = item.rcItem, title = item.rcItem;
    const LONG width = title.right - title.left;
    const bool withCheck = copy && width >= copyTextWidth_ + Dip(36, dpi_);
    if (withCheck) {
        glyph.left += (width - copyTextWidth_ - Dip(26, dpi_)) / 2;
        glyph.right = glyph.left + Dip(21, dpi_);
        title.left = glyph.right + Dip(5, dpi_);
    }
    BufferedPaint drawing(controlPaintBuffer_, item.hDC, item.rcItem);
    const auto dc = drawing.dc();
    const auto previousBrush = SetDCBrushColor(dc, colors_.surface);
    FillRect(dc, &item.rcItem, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    SetDCBrushColor(dc, previousBrush);
    {
        Graphics graphics(dc);
        Smooth(graphics);
        if (primary || active || pressed || hovered) {
            auto background = Box(item.rcItem);
            background.Inflate(-1.0f, -1.0f);
            Rounded(graphics, background, static_cast<float>(Dip(6, dpi_)), shade);
        }
        if (IsSwatch(button)) {
            auto swatch = Box(item.rcItem);
            swatch.Inflate(-static_cast<float>(Dip(5, dpi_)), -static_cast<float>(Dip(5, dpi_)));
            Rounded(graphics, swatch, static_cast<float>(Dip(3, dpi_)),
                    kToolbarColors[Index(button) - Index(Button::Red)], colors_.contrast ? &ink : &colors_.border);
        } else if (!copy || withCheck) {
            auto swatch = kToolbarColors[view_.style.color];
            if (button == Button::Highlighter || button == Button::Redact) {
                // 未激活时不借用其它工具的颜色。高对比度主题依赖系统前景色辨识图标，
                // 参数栏中的独立色块仍准确反映导出所用的颜色。
                if (colors_.contrast) swatch = ink;
                else if (!active) swatch = button == Button::Highlighter ? kToolbarColors[1] : kToolbarColors[5];
            }
            Glyph(graphics, button, glyph, dpi_, ink, swatch,
                  colors_.contrast ? ink : colors_.alert, colors_.contrast ? ink : colors_.border);
        }
    }
    if (copy) {
        const auto previousFont = font_ ? SelectObject(dc, font_.get()) : nullptr;
        const auto oldText = GetTextColor(dc);
        const int oldMode = SetBkMode(dc, TRANSPARENT);
        Caption(dc, title, L"复制", ink, withCheck ? DT_LEFT : DT_CENTER);
        SetTextColor(dc, oldText);
        SetBkMode(dc, oldMode);
        if (previousFont) SelectObject(dc, previousFont);
    }
    if (focused) FocusRing(dc, item.rcItem, dpi_, colors_.focus, colors_.surface);
    return true;
}

std::optional<LRESULT> CaptureToolbar::DrawSlider(const NMHDR& item) const noexcept {
    if (!IsSlider(item.hwndFrom) || item.code != NM_CUSTOMDRAW) return std::nullopt;
    const auto& draw = reinterpret_cast<const NMCUSTOMDRAW&>(item);
    if (draw.dwDrawStage != CDDS_PREPAINT) return CDRF_DODEFAULT;
    RECT client{}, channel{}, thumb{};
    GetClientRect(item.hwndFrom, &client);
    SendMessageW(item.hwndFrom, TBM_GETCHANNELRECT, 0, reinterpret_cast<LPARAM>(&channel));
    SendMessageW(item.hwndFrom, TBM_GETTHUMBRECT, 0, reinterpret_cast<LPARAM>(&thumb));
    BufferedPaint drawing(controlPaintBuffer_, draw.hdc, client);
    const auto dc = drawing.dc();
    const auto previousBrush = SetDCBrushColor(dc, colors_.surface);
    FillRect(dc, &client, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    SetDCBrushColor(dc, previousBrush);
    {
        Graphics graphics(dc);
        Smooth(graphics);
        const auto track = Box(channel);
        const auto grip = Box(thumb);
        const float center = static_cast<float>(client.bottom) / 2.0f;
        const auto height = static_cast<float>(Dip(4, dpi_));
        Rounded(graphics, {track.X, center - height / 2.0f, track.Width, height},
                height / 2.0f, colors_.border);
        const auto size = std::min({grip.Width, grip.Height, static_cast<float>(Dip(15, dpi_))});
        const auto x = grip.X + (grip.Width - size) / 2.0f;
        const auto thumbBorder = colors_.contrast ? colors_.ink : colors_.focus;
        const auto thumbColor = colors_.contrast || hovered_ == item.hwndFrom ? colors_.focus : colors_.surface;
        Rounded(graphics, {x, center - size / 2.0f, size, size}, size / 2.0f, thumbColor, &thumbBorder);
    }
    if (GetFocus() == item.hwndFrom) FocusRing(dc, client, dpi_, colors_.focus, colors_.surface);
    return CDRF_SKIPDEFAULT;
}

}  // namespace picolet
