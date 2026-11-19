#pragma once

#include <windows.h>
#include <algorithm>
#include <cmath>

namespace picolet {

// 编辑视口只管理几何关系，不持有图像或窗口。图片坐标始终是原始像素，滚动量是客户区像素。
// canvas 是客户区画布，image 是当前显示范围的像素尺寸，sourceOrigin 是该范围在原图中的起点。
struct ImageViewport {
    RECT canvas{};
    SIZE image{};
    POINT sourceOrigin{};
    double zoom = 1.0, scrollX = 0, scrollY = 0;

    // 返回当前显示范围左上角在客户区的位置；小于画布时居中，大于画布时允许滚动。
    POINT Origin() const noexcept {
        return {canvas.left + static_cast<LONG>(std::max(0.0, (canvas.right - canvas.left - image.cx * zoom) / 2) - scrollX),
                canvas.top + static_cast<LONG>(std::max(0.0, (canvas.bottom - canvas.top - image.cy * zoom) / 2) - scrollY)};
    }
    // 限制滚动范围；调整窗口大小、缩放或直接设置滚动量后均须调用。
    void Clamp() noexcept {
        scrollX = std::clamp(scrollX, 0.0, std::max(0.0, image.cx * zoom - (canvas.right - canvas.left)));
        scrollY = std::clamp(scrollY, 0.0, std::max(0.0, image.cy * zoom - (canvas.bottom - canvas.top)));
    }
    // 返回当前显示范围在原图中的半开矩形，供画布裁剪和缩略图采样共用。
    RECT SourceBounds() const noexcept {
        return {sourceOrigin.x, sourceOrigin.y, sourceOrigin.x + image.cx, sourceOrigin.y + image.cy};
    }
    // 切换到原图中的半开像素矩形。沿用缩放和原图在画布上的位置，再把滚动量限制到新范围内。
    void SetSourceBounds(const RECT& bounds) noexcept {
        const auto previous = Origin();
        const double offsetX = (sourceOrigin.x - bounds.left) * zoom;
        const double offsetY = (sourceOrigin.y - bounds.top) * zoom;
        sourceOrigin = {bounds.left, bounds.top};
        image = {bounds.right - bounds.left, bounds.bottom - bounds.top};
        scrollX = scrollY = 0;
        const auto origin = Origin();
        scrollX = origin.x - previous.x + offsetX;
        scrollY = origin.y - previous.y + offsetY;
        Clamp();
    }
    // 客户区鼠标位置转图片像素，不裁剪，调用方可区分图片外侧和图片内部。
    POINT ToImage(POINT point) const noexcept {
        const auto origin = Origin();
        return {sourceOrigin.x + static_cast<LONG>(std::floor((point.x - origin.x) / zoom)),
                sourceOrigin.y + static_cast<LONG>(std::floor((point.y - origin.y) / zoom))};
    }
    // 半开图片矩形映射到客户区；外侧取整以包含像素边缘，适合重绘和裁剪。
    RECT ToClient(RECT rect) const noexcept {
        const auto origin = Origin();
        return {origin.x + static_cast<LONG>(std::floor((rect.left - sourceOrigin.x) * zoom)),
                origin.y + static_cast<LONG>(std::floor((rect.top - sourceOrigin.y) * zoom)),
                origin.x + static_cast<LONG>(std::ceil((rect.right - sourceOrigin.x) * zoom)),
                origin.y + static_cast<LONG>(std::ceil((rect.bottom - sourceOrigin.y) * zoom))};
    }
    // 当前可见的原图矩形；用于只传输可见行，避免 GDI 绘制超高图片时溢出。
    RECT Visible() const noexcept {
        const auto first = ToImage({canvas.left, canvas.top});
        const auto last = ToImage({canvas.right, canvas.bottom});
        const auto bounds = SourceBounds();
        return {std::clamp(first.x, bounds.left, bounds.right), std::clamp(first.y, bounds.top, bounds.bottom),
                std::clamp(last.x + 1, bounds.left, bounds.right), std::clamp(last.y + 1, bounds.top, bounds.bottom)};
    }
    // 以客户区 anchor 对应的图片点为缩放锚点；触及滚动边缘时服从可见范围约束。
    void ZoomAt(double value, POINT anchor) noexcept {
        const auto oldOrigin = Origin();
        const double x = (anchor.x - oldOrigin.x) / zoom, y = (anchor.y - oldOrigin.y) / zoom;
        zoom = std::clamp(value, 0.05, 4.0);
        scrollX = scrollY = 0;
        const auto origin = Origin();
        scrollX = origin.x + x * zoom - anchor.x;
        scrollY = origin.y + y * zoom - anchor.y;
        Clamp();
    }
    // 适应宽度最多放大到 100%，并回到图片顶部。
    void FitWidth() noexcept {
        zoom = image.cx ? std::clamp(double(canvas.right - canvas.left) / image.cx, 0.05, 1.0) : 1.0;
        scrollX = scrollY = 0;
    }
};

}  // namespace picolet
