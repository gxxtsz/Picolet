#pragma once

#include <picolet/capture/image.h>

#include <algorithm>
#include <cstdint>
#include <span>

namespace picolet {

// 预览使用客户区物理坐标。调用方拖动时也应先用 FitImage 取得实际图框，
// 再按图框高度换算行号，避免宽图上下留白使鼠标落点与分割线错位。
// active 是 cuts 内的下标，越界表示不选中。淡绿色带表示下一段向上重复的像素范围。
inline void DrawSplitPreview(HDC dc, RECT client, const Image& image, std::span<const int> cuts,
                             std::size_t active, int overlap, bool focus) noexcept {
    if (!dc || IsRectEmpty(&client)) return;
    const int saved = SaveDC(dc);
    if (!saved) return;
    IntersectClipRect(dc, client.left, client.top, client.right, client.bottom);
    const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
    const auto fill = [&](RECT rect, COLORREF color) {
        SetDCBrushColor(dc, color);
        FillRect(dc, &rect, brush);
    };
    constexpr COLORREF green = RGB(0, 116, 81), slate = RGB(72, 95, 118), white = RGB(255, 255, 255);
    fill(client, RGB(239, 243, 247));
    const auto box = FitImage(image, client);
    const int width = box.right - box.left, height = box.bottom - box.top;
    const auto at = [&](int row) { return box.top + MulDiv(row, height, image.height()); };
    Image thumb;
    if (!image.empty() && thumb.Resize(width, height) == S_OK) {
        // GDI 对极长位图的整图缩放可能失败。只按小图大小分配像素，每格取四个样本，
        // 兼顾细笔画和拖动速度。乘法提升到 64 位，避免十万行长图换算时溢出。
        const auto sample = [](int pixel, int offset, int original, int scaled) {
            return static_cast<std::size_t>((4LL * pixel + offset) * original / (4LL * scaled));
        };
        const auto source = image.pixels();
        auto target = thumb.pixels();
        for (int y = 0; y < height; ++y) {
            const auto a = sample(y, 1, image.height(), height) * image.width();
            const auto b = sample(y, 3, image.height(), height) * image.width();
            for (int x = 0; x < width; ++x) {
                const auto l = sample(x, 1, image.width(), width), r = sample(x, 3, image.width(), width);
                std::uint32_t rb = 0, g = 0;
                for (const auto pixel : {source[a + l], source[a + r], source[b + l], source[b + r]}) {
                    rb += pixel & 0x00ff00ffu;
                    g += pixel & 0x0000ff00u;
                }
                target[y * width + x] = 0xff000000u | ((rb >> 2) & 0x00ff00ffu) | ((g >> 2) & 0x0000ff00u);
            }
        }
        // 相邻重叠区可能相交。每一行只混色一次，极大的重叠数也不重复遍历已处理的区域。
        LONG painted = box.top;
        if (overlap > 0) for (const int cut : cuts) {
            if (cut <= 0 || cut >= image.height()) continue;
            const LONG end = at(cut);
            const LONG start = std::max(painted, std::min(end - 1, at(std::max(0, cut - overlap))));
            if (start >= end) continue;
            fill({client.left, start, client.right, end}, RGB(198, 233, 222));
            for (LONG y = start - box.top; y < end - box.top; ++y) {
                for (auto& pixel : target.subspan(y * width, width)) {
                    constexpr std::uint32_t tint = 0xff21bd8cu;
                    pixel = 0xff000000u | ((((pixel & 0xff00ffu) * 3 + (tint & 0xff00ffu)) >> 2) & 0xff00ffu) |
                            ((((pixel & 0xff00u) * 3 + (tint & 0xff00u)) >> 2) & 0xff00u);
                }
            }
            painted = end;
        }
        DrawImage(dc, thumb, box);

        // 选中线最后绘制。同一屏幕行只画一次，密集分界保留细线并减少互相遮盖的手柄。
        SelectObject(dc, brush);
        SelectObject(dc, GetStockObject(DC_PEN));
        const int unit = std::max(1, MulDiv(2, client.right - client.left, 180));
        LONG lastGrip = client.top - 8 * unit, lastLine = client.top - 1;
        const auto line = [&](std::size_t i, bool selected) {
            if (cuts[i] <= 0 || cuts[i] >= image.height()) return;
            const LONG y = at(cuts[i]);
            if (!selected && y == lastLine) return;
            lastLine = y;
            const auto color = selected ? green : slate;
            const LONG top = y - (selected ? unit / 2 : 0);
            const LONG bottom = top + (selected ? unit : 1);
            if (selected) fill({client.left, top - 1, client.right, bottom + 1}, white);
            fill({client.left, top, client.right, bottom}, color);
            if (!selected && y < lastGrip + 8 * unit) return;
            lastGrip = y;
            const LONG radius = (selected ? 3 : 2) * unit;
            const LONG length = (selected ? 9 : 6) * unit;
            for (const LONG left : {client.left, client.right - length}) {
                SetDCBrushColor(dc, color);
                SetDCPenColor(dc, white);
                RoundRect(dc, left, y - radius, left + length, y + radius + 1, 3 * unit, 3 * unit);
                for (const int offset : {-1, 1})
                    fill({left + 2 * unit, y + offset * unit, left + length - 2 * unit, y + offset * unit + 1}, white);
            }
        };
        for (std::size_t i = 0; i < cuts.size(); ++i) if (i != active) line(i, false);
        if (active < cuts.size()) line(active, true);
    }
    SetDCBrushColor(dc, focus ? green : RGB(175, 186, 198));
    FrameRect(dc, &client, brush);
    if (focus) {
        InflateRect(&client, -1, -1);
        FrameRect(dc, &client, brush);
    }
    RestoreDC(dc, saved);
}

// 局部预览以原图分界 y 为中心，横向完整显示原图宽度。靠近首尾时允许留白，
// 不移动中心线去指示另一行。虚线间隙保留原图，方便辨认是否压住了文字笔画。
// 没有有效内部分界时显示图片中部，不绘制虚线。
inline void DrawSplitDetail(HDC dc, RECT client, const Image& image, int y) noexcept {
    if (!dc || IsRectEmpty(&client)) return;
    const int saved = SaveDC(dc);
    if (!saved) return;
    IntersectClipRect(dc, client.left, client.top, client.right, client.bottom);
    const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
    SetDCBrushColor(dc, RGB(239, 243, 247));
    FillRect(dc, &client, brush);
    if (!image.empty()) {
        const int width = client.right - client.left;
        const int middle = client.top + (client.bottom - client.top) / 2;
        const bool selected = y > 0 && y < image.height();
        if (!selected) y = image.height() / 2;
        // 只交给 GDI 覆盖可见范围的原始条带，按适宽比例向两侧各多取一行，消除取整缝隙。
        const auto rows = (static_cast<std::int64_t>(client.bottom - middle) * image.width()) / width + 1;
        const auto start = static_cast<int>(std::max<std::int64_t>(0, y - rows));
        const auto end = static_cast<int>(std::min<std::int64_t>(image.height(), y + rows));
        const RECT display{client.left, middle - MulDiv(y - start, width, image.width()),
                           client.right, middle + MulDiv(end - y, width, image.width())};
        SetStretchBltMode(dc, HALFTONE);
        SetBrushOrgEx(dc, 0, 0, nullptr);
        DrawImageSection(dc, image, {0, start, image.width(), end}, display);
        if (selected) {
            const int unit = std::max(1, MulDiv(2, width, 175));
            for (LONG x = client.left; x < client.right; x += 5 * unit) {
                RECT dash{x, middle - 1, x + 2 * unit, middle + 2};
                SetDCBrushColor(dc, RGB(255, 255, 255));
                FillRect(dc, &dash, brush);
                InflateRect(&dash, 0, -1);
                SetDCBrushColor(dc, RGB(0, 116, 81));
                FillRect(dc, &dash, brush);
            }
        }
    }
    SetDCBrushColor(dc, RGB(175, 186, 198));
    FrameRect(dc, &client, brush);
    RestoreDC(dc, saved);
}

}  // namespace picolet
