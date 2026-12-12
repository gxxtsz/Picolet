#pragma once

#include "pixel_color.h"

#include <picolet/capture/capture_edit.h>
#include <picolet/win32.h>

#include <algorithm>
#include <cstdlib>
#include <span>

namespace picolet {

// client、work 和 avoid 均使用遮罩客户区的物理像素坐标，允许负坐标，空障碍物会被忽略。
// 优先把浮窗放在指针右下方，四周至少保留 16 DIP 便于观察取色点。若工作区没有完整的
// 236×240 DIP 空间能同时避开指针、工具栏和提示，则返回空矩形，调用方可暂时停用取色。
inline RECT PlaceMagnifier(POINT client, RECT work, std::span<const RECT> avoid, UINT dpi) noexcept {
    const LONG width = Dip(236, dpi), height = Dip(240, dpi), gap = Dip(16, dpi);
    if (gap <= 0 || work.right - work.left < width || work.bottom - work.top < height) return {};
    const RECT pointer{client.x - gap, client.y - gap, client.x + gap + 1, client.y + gap + 1};
    RECT best{};
    LONG distance = 0;
    const auto consider = [&](LONG x, LONG y) {
        x = std::clamp(x, work.left, work.right - width);
        y = std::clamp(y, work.top, work.bottom - height);
        const RECT box{x, y, x + width, y + height};
        RECT overlap{};
        if (IntersectRect(&overlap, &box, &pointer)) return;
        const LONG score = std::abs(x + width / 2 - client.x) + std::abs(y + height / 2 - client.y);
        if (!IsRectEmpty(&best) && score >= distance) return;
        for (const auto& item : avoid)
            if (IntersectRect(&overlap, &item, &box)) return;
        best = box;
        distance = score;
    };
    for (const LONG x : {pointer.right, pointer.left - width}) {
        for (const LONG y : {pointer.bottom, pointer.top - height}) {
            consider(x, y);
            if (!IsRectEmpty(&best)) return best;
        }
    }
    // 常用四角均被挡时，候选框可以沿横纵两轴平移至工作区或任一障碍边界。
    // 组合不同障碍的两条边，能找到两栏之间的狭缝，无须逐像素遍历整块屏幕。
    const auto column = [&](LONG x) {
        for (const LONG y : {client.y - height / 2, pointer.top - height, pointer.bottom,
                             work.top, work.bottom - height}) consider(x, y);
        for (const auto& item : avoid) {
            if (IsRectEmpty(&item)) continue;
            consider(x, item.top - height);
            consider(x, item.bottom);
        }
    };
    for (const LONG x : {client.x - width / 2, pointer.left - width, pointer.right,
                         work.left, work.right - width}) column(x);
    for (const auto& item : avoid) {
        if (IsRectEmpty(&item)) continue;
        column(item.left - width);
        column(item.right);
    }
    return best;
}

// 在遮罩的绘制缓冲 dc 中绘制 PlaceMagnifier 返回的矩形，遵守调用方已有的裁剪区。
// pixel 和可选的 clip 均使用 frame.bounds 所在的原图物理坐标，不经过画布缩放或插值。
// 每格只读取一个合成后的像素，包含已提交的马赛克和标注。长图裁剪外和图像外均显示棋盘格，
// 不读取被裁掉的内容。中心不在有效区域时跳过整窗。此函数不修改截图、历史或剪贴板。
inline void DrawMagnifier(HDC dc, RECT box, UINT dpi, const DesktopFrame& frame,
                          const AnnotationHistory& history, POINT pixel, const RECT* clip = nullptr) noexcept {
    if (!dc || IsRectEmpty(&box) || !PtInRect(&frame.bounds, pixel) || (clip && !PtInRect(clip, pixel))) return;
    const int saved = SaveDC(dc);
    if (!saved) return;
    IntersectClipRect(dc, box.left, box.top, box.right, box.bottom);
    const auto dip = [dpi](int value) { return Dip(value, dpi); };
    const auto rect = [&](int left, int top, int right, int bottom) {
        return RECT{box.left + dip(left), box.top + dip(top), box.left + dip(right), box.top + dip(bottom)};
    };
    const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
    const auto fill = [&](RECT area, COLORREF color) {
        SetDCBrushColor(dc, color);
        FillRect(dc, &area, brush);
    };
    const auto rounded = [&](RECT area, int radius, COLORREF color, COLORREF edge) {
        SetDCBrushColor(dc, color);
        SetDCPenColor(dc, edge);
        RoundRect(dc, area.left, area.top, area.right, area.bottom, dip(radius * 2), dip(radius * 2));
    };
    const auto toRgb = [](std::uint32_t value) { return RGB(value >> 16, value >> 8, value); };
    SelectObject(dc, brush);
    SelectObject(dc, GetStockObject(DC_PEN));
    rounded(box, 12, RGB(25, 30, 40), RGB(106, 119, 139));
    constexpr COLORREF grid = RGB(43, 51, 64);
    fill(rect(13, 11, 223, 157), grid);

    // 采用奇数行列，让指针对应唯一的中心格。分别缩放每个边界，在分数 DPI 下避免累积误差。
    const auto color = history.PixelAt(frame, pixel);
    for (int row = -4; row <= 4; ++row) {
        for (int col = -6; col <= 6; ++col) {
            const POINT source{pixel.x + col, pixel.y + row};
            const int x = 110 + col * 16, y = 76 + row * 16;
            auto cell = rect(x, y, x + 16, y + 16);
            --cell.right;
            --cell.bottom;
            COLORREF sample = ((row + col) & 1) ? RGB(77, 86, 101) : RGB(58, 66, 80);
            if (PtInRect(&frame.bounds, source) && (!clip || PtInRect(clip, source)))
                sample = toRgb((row == 0 && col == 0) ? color : history.PixelAt(frame, source));
            fill(cell, sample);
        }
    }
    // 黑白双线在深浅两色上均有对比度。四段准星止于中心框外，保留正中像素的真实颜色。
    constexpr COLORREF white = RGB(249, 251, 255);
    constexpr COLORREF ink = RGB(9, 13, 20);
    const auto outline = [&](RECT area, COLORREF edge, int thickness) {
        SetDCBrushColor(dc, edge);
        for (int i = 0; i < thickness; ++i) {
            FrameRect(dc, &area, brush);
            InflateRect(&area, -1, -1);
        }
    };
    for (auto arm : {rect(91, 83, 108, 85), rect(128, 83, 145, 85),
                     rect(117, 57, 119, 74), rect(117, 94, 119, 111)}) {
        const RECT inner = arm;
        InflateRect(&arm, 1, 1);
        fill(arm, ink);
        fill(inner, white);
    }
    outline(rect(107, 73, 129, 95), ink, dip(1));
    outline(rect(108, 74, 128, 94), white, dip(2));
    outline(rect(110, 76, 126, 92), ink, dip(1));

    rounded(rect(14, 164, 52, 202), 6, toRgb(color), RGB(159, 170, 185));
    fill(rect(14, 209, 222, 210), RGB(57, 66, 81));
    SetBkMode(dc, TRANSPARENT);
    const auto label = [&](RECT area, const wchar_t* text, COLORREF tint, UINT align) {
        SetTextColor(dc, tint);
        DrawTextW(dc, text, -1, &area, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | align);
    };
    const FontHandle code(CreateFontW(-dip(18), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                      FIXED_PITCH, L"Consolas"));
    const FontHandle ui(CreateUiFont(dpi));
    if (code) SelectObject(dc, code.get());
    label(rect(64, 161, 225, 184), PixelColorText(color, false).data(), white, DT_LEFT);
    if (ui) SelectObject(dc, ui.get());
    label(rect(64, 183, 225, 204), PixelColorText(color, true).data(), RGB(202, 213, 229), DT_LEFT);
    label(rect(4, 210, 232, 238), L"C 复制 HEX · Shift+C 复制 RGB", RGB(167, 220, 248), DT_CENTER);
    RestoreDC(dc, saved);
}

}  // namespace picolet
