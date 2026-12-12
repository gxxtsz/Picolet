#pragma once

#include "pin_shadow.h"
#include <picolet/desktop/image_view.h>
#include <picolet/win32.h>

namespace picolet {

// available 已经扣除贴图四周阴影，使用桌面物理坐标，可位于主屏左侧。
// 保留常规竖图的整图缩放方式。只有纵横比达到 2.5，且按屏宽缩小后仍高于可用高度的
// 1.5 倍时才自动切换。窄图不放大计算，避免短小条形图片误入阅读模式。
inline bool PreferPinReader(SIZE image, RECT available) noexcept {
    if (image.cx <= 0 || image.cy < 2.5 * image.cx || IsRectEmpty(&available)) return false;
    const auto scale = std::min(1.0, double(available.right - available.left) / image.cx);
    return image.cy * scale > 1.5 * (available.bottom - available.top);
}

// 创建固定大小的阅读视口，不分配整张长图的显示位图。canvas 是带阴影的窗口客户区内的
// 正文矩形，底部另外预留 34 个逻辑像素给阅读进度。初始适宽且从第一行开始。
// 图像或可用区域无效、没有正文空间时返回空画布，调用方不得据此创建窗口。
inline ImageViewport MakePinReader(SIZE image, RECT available, UINT dpi) noexcept {
    ImageViewport view;
    if (image.cx <= 0 || image.cy <= 0 || IsRectEmpty(&available)) return view;
    const LONG room = available.bottom - available.top - Dip(34, dpi);
    if (room <= 0) return view;
    const LONG limit = std::max(1, MulDiv(available.right - available.left, 7, 10));
    const LONG width = std::min(limit, std::max<LONG>(image.cx, Dip(240, dpi)));
    const LONG height = std::max(1, MulDiv(room, 4, 5));
    view.image = image;
    view.canvas = {kPinShadowInset, kPinShadowInset, kPinShadowInset + width, kPinShadowInset + height};
    view.FitWidth();
    return view;
}

// 处理阅读模式下的 WM_MOUSEWHEEL，client 为指针客户区坐标，modifiers 只传 MK_* 标记。
// 触摸板的细分滚动量保留为浮点数。Ctrl 缩放优先于 Shift 横向滚动，指针位于状态条或
// 阴影时取最近的正文位置作为缩放中心。始终限制在原图范围内，视窗大小不随手势变化。
inline void ReadPinWheel(ImageViewport& view, POINT client, int delta, UINT modifiers, UINT dpi) noexcept {
    if (!delta || IsRectEmpty(&view.canvas)) return;
    const double steps = double(delta) / WHEEL_DELTA;
    if (modifiers & MK_CONTROL) {
        const auto& box = view.canvas;
        client.x = std::clamp(client.x, box.left, box.right - 1);
        client.y = std::clamp(client.y, box.top, box.bottom - 1);
        view.ZoomAt(view.zoom * std::pow(1.2, steps), client);
    } else {
        auto& offset = (modifiers & MK_SHIFT) ? view.scrollX : view.scrollY;
        offset -= steps * Dip(90, dpi);
        view.Clamp();
    }
}

}  // namespace picolet
