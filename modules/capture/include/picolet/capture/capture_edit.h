#pragma once

#include <picolet/capture/image.h>
#include <picolet/capture/scroll_stitcher.h>

#include <string>
#include <vector>

namespace picolet {

// 拖动边和角使用同一组位标志；例如左上角同时设置 EdgeLeft 和 EdgeTop。
enum SelectionEdge : unsigned { EdgeNone = 0, EdgeLeft = 1, EdgeTop = 2, EdgeRight = 4, EdgeBottom = 8 };

// 输入和输出均为桌面物理像素的半开矩形。移动保持尺寸，碰到虚拟桌面边缘时停止。
RECT MoveSelection(RECT selection, POINT delta, const RECT& bounds) noexcept;

// 只移动指定边缘；对边保持不动，宽和高最小为一个像素。越界时裁到桌面边界。
RECT ResizeSelection(RECT selection, unsigned edges, POINT delta, const RECT& bounds) noexcept;

// 按鼠标位置选取单台显示器的完整物理范围（含任务栏），并裁到冻结帧的边界。
RECT SelectMonitor(POINT cursor, const RECT& bounds) noexcept;

enum class EditTool { Select, Rectangle, Ellipse, Line, Arrow, Pen, Text, Mosaic, Pixels };

// 迁移已有标注时保存的不可变像素片段。mask 为零的像素保留底图，避免覆盖标注以外的正文。
// 一笔可以有多个片段，但仍只占一条撤销记录；Pixels 是内部工具，不出现在工具栏中。
struct AnnotationPixels {
    RECT bounds{};
    std::vector<std::uint32_t> pixels;
    std::vector<BYTE> mask;
};

// 一笔已经提交或仍在编辑的标注。坐标和线宽使用物理像素；clip 是创建时的选区，
// 防止移走或放大选区后，在原来不可绘制的地方露出笔画。filled 只用于矩形和椭圆，
// 为 true 时使用 color 填满形状。直线使用 first、last 和当时的线宽及颜色。
struct Annotation {
    EditTool tool = EditTool::Select;
    RECT clip{};
    POINT first{};
    POINT last{};
    COLORREF color = RGB(239, 68, 68);
    int width = 4;
    int textSize = 24;
    bool filled = false;
    std::vector<POINT> path;
    std::wstring text;
    std::vector<AnnotationPixels> fragments;
};

// 在已有像素之上绘制尚未提交的标注；origin 为设备上下文 (0, 0) 对应的桌面坐标。
// 马赛克通常使用像素预览，无法生成预览时可用本函数画出虚线边界。
void DrawAnnotationDraft(HDC dc, const Annotation& mark, POINT origin) noexcept;

// 按实际操作顺序保存当前会话的标注、重选和已应用的裁剪。冻结帧由调用方持有，所有方法在同一 UI 线程调用。
class AnnotationHistory {
public:
    // 提交一笔并重建合成图。成功后才丢弃可重做的标注，失败时保留原游标和图像。
    HRESULT Commit(const DesktopFrame& frame, Annotation&& mark) noexcept;

    // 仅在应用裁剪时记录原图坐标中的前后范围，不记录预览拖动，也不复制截图。
    // 调用方保证两个范围均在原图内。restore 表示应用“恢复整图”。空范围返回 E_INVALIDARG，
    // 范围不变返回 S_FALSE，均保留重做分支。返回 S_OK 后调用方再更新界面选区。
    HRESULT CommitCrop(RECT before, RECT after, bool restore = false) noexcept;

    // 普通截图完成重新框选后调用。before 为原选区，after 为新选区，均为同一冻结桌面上的非空物理像素范围。
    // 每次重选开启一段空白的标注历史，即使范围相同也会隐藏旧标注。仅记录范围和笔画索引，
    // 不复制冻结图或合成图。空范围或分配失败时保留原有历史，调用方应恢复重选前的范围。
    HRESULT Reselect(RECT before, RECT after) noexcept;

    // 每次只撤销或重做一个动作。标注操作不改选区；裁剪操作只写回范围，不重新合成标注。
    // 重选操作同步恢复对应范围和该段的标注。遇到裁剪或重选而未传选区时返回 E_POINTER，不跳过该步。
    // 已到历史边界时返回 S_FALSE，合成失败时保留当前历史、选区和图像。
    HRESULT Undo(const DesktopFrame& frame, RECT* selection = nullptr) noexcept;
    HRESULT Redo(const DesktopFrame& frame, RECT* selection = nullptr) noexcept;

    // 结束会话时清除所有选区的操作（含重做分支），释放合成图。
    void Clear() noexcept;

    // empty 只判断当前选区这一段是否没有已应用的标注，仍可能有可撤销的裁剪或重选。
    bool empty() const noexcept { return applied_ == segmentStart_; }
    bool can_undo() const noexcept { return cursor_ != 0; }
    bool can_redo() const noexcept { return cursor_ < steps_.size(); }

    // 返回下一步对应的中文动作名称，不带“撤销”或“重做”前缀。无对应动作时返回空字符串。
    const wchar_t* UndoLabel() const noexcept;
    const wchar_t* RedoLabel() const noexcept;

    // 已合成的局部画面；遮罩可按桌面坐标叠绘到原图上，缩放或移动选区时不重新合成。
    const DesktopFrame& patch() const noexcept { return patch_; }

    // 从冻结帧及同一块合成像素提取原尺寸图片。成功才替换 result，不含任何界面元素。
    HRESULT Render(const DesktopFrame& frame, const RECT& selection, Image& result) const noexcept;

    // 从已应用的马赛克和实心矩形中提取 GIF 固定遮挡范围。selection 为当前录制区域的
    // 桌面物理坐标，允许负坐标。先按绘制时的裁剪区和当前选区取交集，再转换为相对
    // 录制区域左上角的半开像素矩形。只返回几何范围，不携带底图像素或标注颜色。
    // 成功返回 S_OK 并替换 masks，没有有效遮挡时结果为空。失败保留原结果，调用方须停止录制准备。
    HRESULT GifMasks(const RECT& selection, std::vector<RECT>& masks) const noexcept;

    // 从已合成画面裁出物理坐标 area，按提交时的分块规则生成马赛克草稿。
    // area 由调用方限制在笔画的选区内，本方法再裁到冻结帧边缘。
    // 只有返回 S_OK 时才替换 result。无交集时返回 S_FALSE，调用不会修改标注历史。
    HRESULT RenderMosaicDraft(const DesktopFrame& frame, const RECT& area, Image& result) const noexcept;

    // 只将当前选区这一段的标注历史（含段内重做分支及原动作名称）映射到长图，不跨重选边界。
    // sourceRect 是首帧的桌面物理矩形，placement 描述
    // 固定头、正文和固定尾的位置。逐笔保存像素差异，保证跨段文字和马赛克的原始效果。
    // target 使用图片局部坐标，必须从 (0,0) 开始；所有转换成功后才替换 result，源历史不变。
    HRESULT MapToLongImage(const DesktopFrame& source, const RECT& sourceRect, const SeedPlacement& placement,
                           const DesktopFrame& target, AnnotationHistory& result) const noexcept;

private:
    // 标注按绘制顺序只保存一份。cursor_ 统计已应用的全部动作，applied_ 只统计其中的标注。
    enum class Action { Mark, Crop, Reselect };
    struct Step {
        const wchar_t* label;
        Action action = Action::Mark;
        RECT before{}, after{};
        std::size_t previousStart = 0;  // 重选前这一段的首笔索引，撤销重选时用来恢复标注。
    };
    std::vector<Step> steps_;
    std::size_t cursor_ = 0;

    // 合成 [first, end) 中的标注和可选的候选笔画。成功后才更新历史索引和重做分支。
    HRESULT Rebuild(const DesktopFrame& frame, std::size_t first, std::size_t end,
                    const Annotation* pending = nullptr) noexcept;

    std::vector<Annotation> marks_;
    std::size_t segmentStart_ = 0;  // 当前选区仅显示 [segmentStart_, applied_) 中的标注。
    std::size_t applied_ = 0;
    DesktopFrame patch_;
};

// 创建文字标注所用的字体。返回值由调用方用 DeleteObject 或 FontHandle 释放。
HFONT CreateAnnotationFont(int pixelSize) noexcept;

}  // namespace picolet
