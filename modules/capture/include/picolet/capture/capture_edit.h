#pragma once

#include <picolet/capture/image.h>
#include <picolet/capture/scroll_stitcher.h>

#include <memory>
#include <span>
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

enum class EditTool { Select, Rectangle, Ellipse, Line, Arrow, Pen, Text, Mosaic, Pixels, Number, Highlighter, Redact };

// 迁移已有标注时保存的不可变像素片段。mask 为零的像素保留底图，避免覆盖标注以外的正文。
// 一笔可以有多个片段，但仍只占一条撤销记录；Pixels 是内部工具，不出现在工具栏中。
struct AnnotationPixels {
    RECT bounds{};
    std::vector<std::uint32_t> pixels;
    std::vector<BYTE> mask;
    // 专用遮挡矩形映射后仍需覆盖整个片段，包括与底图颜色相同的像素。
    bool redacted = false;
};

// 一笔已经提交或仍在编辑的标注。坐标和线宽使用物理像素；clip 是创建时的选区，
// 防止移走或放大选区后，在原来不可绘制的地方露出笔画。filled 只用于矩形和椭圆，
// 为 true 时使用 color 填满形状。Redact 始终以不透明纯色覆盖 first 至 last 的矩形，含两个端点。
// Pen 和 Highlighter 共用包含首尾点的 path，空路径或单点按 first 画点。荧光笔宽度直接使用
// width 像素，同一笔自交处只混色一次。Number 的圆心是 first，半径为 max(10, ceil(2*textSize/3))。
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
    // 0 表示尚未提交。首次提交自动分配会话内唯一编号，修改、调层、撤销和长图迁移都保留编号。
    std::uint64_t id = 0;
    // 序号标注须在提交前赋予正整数。普通标注保持 0，迁移后的只读序号保留原值以便继续编号。
    int number = 0;
};

// 返回文字草稿在原图上的排版外框，使用与成品相同的字号、换行宽度和裁剪范围。
// 坐标是与 first、clip 一致的半开物理像素范围，允许负坐标，未应用视口滚动、缩放或 DPI 转换。
// 外框包含字体自身的留白。空文字用一个“中”字标示首行起点，无法测量时按一个字号估算宽高，
// 完全落在 clip 外则返回空矩形。起点提示仅供界面定位，不参与标注提交、命中检测或导出。
RECT AnnotationTextBounds(const Annotation& mark) noexcept;

// 在已有像素之上绘制尚未提交的标注；origin 为设备上下文 (0, 0) 对应的桌面坐标。
// 马赛克通常使用像素预览，无法生成预览时可用本函数画出虚线边界。
void DrawAnnotationDraft(HDC dc, const Annotation& mark, POINT origin) noexcept;

// 按实际操作顺序保存当前会话的标注、重选和已应用的裁剪。冻结帧由调用方持有，所有方法在同一 UI 线程调用。
class AnnotationHistory {
public:
    // 新增一笔，成功后在传入的 mark.id 写回新编号，即使传入旧对象的副本也不会复用其编号。
    // 成功后才丢弃可重做的标注，失败时保留原游标和图像。
    HRESULT Commit(const DesktopFrame& frame, Annotation&& mark) noexcept;

    // 当前已应用的最大序号加一，没有序号时返回 1。撤销、删除和重选后按现存对象计算，
    // 不预留重做分支中的编号，不重排已有序号。达到 int 的上限时保持最大值，避免溢出。
    int NextNumber() const noexcept;

    // 只查询当前选区已应用的对象。查询结果借用历史内部存储，调用方跨操作只保存编号，
    // 下次使用前重新查询。对象不存在、已删除或已撤销时返回空指针，Bounds 返回空矩形。
    const Annotation* Find(std::uint64_t id) const noexcept;
    RECT Bounds(std::uint64_t id) const noexcept;

    // 从最上层向下检查 point 周围各方向 tolerance 个物理像素。空心形状内部、透明文字背景、
    // 已裁掉的笔画和迁移片段的透明区域不命中。迁移的 Pixels 能命中，但仅供提示，禁止编辑。
    const Annotation* HitTest(POINT point, int tolerance) const noexcept;

    // 拖动或改字时在原层级临时替换 replacement.id。只输出受影响区域，包含擦去旧笔画的底图块。
    // 编号为零的文字代表首次输入，在最上层试排，按提交时的原图字号换行，供长图按当前缩放显示。
    // 调用方先绘制 patches() 再覆盖这些预览块。空文字临时隐藏原文字，成功才替换输出，不修改历史。
    HRESULT Preview(const DesktopFrame& frame, const Annotation& replacement, std::vector<DesktopFrame>& patches) const noexcept;

    // 根据 mark.id 整笔替换位置、内容或样式，保留层级。label 必须是贯穿历史生命周期的静态中文动作名。
    // 修改、删除、调层均作为一步撤销。编号无效返回 E_INVALIDARG，编辑只读像素返回 E_ACCESSDENIED。
    HRESULT Replace(const DesktopFrame& frame, Annotation&& mark, const wchar_t* label) noexcept;
    HRESULT Remove(const DesktopFrame& frame, std::uint64_t id) noexcept;
    // front 为 true 时置顶，false 时置底。已经处于目标位置返回 S_FALSE，不清除重做分支。
    HRESULT Reorder(const DesktopFrame& frame, std::uint64_t id, bool front) noexcept;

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
    bool empty() const noexcept { return marks_.empty(); }
    bool can_undo() const noexcept { return cursor_ != 0; }
    bool can_redo() const noexcept { return cursor_ < steps_.size(); }

    // 返回下一步对应的中文动作名称，不带“撤销”或“重做”前缀。无对应动作时返回空字符串。
    const wchar_t* UndoLabel() const noexcept;
    const wchar_t* RedoLabel() const noexcept;

    // 已合成的局部画面按冻结帧物理坐标分块，块间不重叠。返回视图只在下一次编辑前有效。
    // 直接按 bounds 叠绘到原图上；单纯缩放、移动选区或应用裁剪不会重建这些分块。
    std::span<const DesktopFrame> patches() const noexcept { return patches_; }

    // 读取已提交标注与底图合成后的一个不透明 BGRA 像素，供缩略图等稀疏采样使用。
    // point 与 frame.bounds 同坐标，支持负屏幕坐标。底图无效或点越界返回 0，不分配图像。
    std::uint32_t PixelAt(const DesktopFrame& frame, POINT point) const noexcept;

    // 从冻结帧及与选区相交的合成块提取原尺寸图片。成功才替换 result，不含任何界面元素。
    HRESULT Render(const DesktopFrame& frame, const RECT& selection, Image& result) const noexcept;

    // 从已应用的专用遮挡、马赛克和实心矩形中提取 GIF 固定遮挡范围。selection 为当前录制区域的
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
    // 对象各版本只保存一份。当前图层和历史均共享不可变对象，撤销不保存任何冻结帧或合成图副本。
    using Mark = std::shared_ptr<const Annotation>;
    using Layers = std::vector<Mark>;
    enum class Action { Mark, Crop, Reselect };
    struct Step {
        const wchar_t* label;
        Action action = Action::Mark;
        RECT before{}, after{};
        // 从 index 开始，用 inserted 替换 removed，撤销时反向替换。普通修改各存一个引用，
        // 调层只保存受影响范围的顺序，重选则移走整个当前图层列表。
        std::size_t index = 0;
        Layers removed{}, inserted{};
        std::uint64_t reordered = 0;  // 单独调层时，只有被移动对象覆盖的区域可能改变。
    };
    std::vector<Step> steps_;
    std::size_t cursor_ = 0;
    std::uint64_t nextId_ = 1;
    std::size_t IndexOf(std::uint64_t id) const noexcept;
    static void Splice(Layers& layers, const Step& step, bool forward);
    HRESULT Apply(const DesktopFrame& frame, const Step& step, bool forward) noexcept;
    HRESULT Record(const DesktopFrame& frame, Step&& step) noexcept;
    // 先在独立容器完成全部脏块的重建，成功后再移动未改动块并交换图层引用，失败不影响旧画面。
    HRESULT Rebuild(const DesktopFrame& frame, Layers&& layers, std::uint64_t reordered = 0) noexcept;
    HRESULT BuildChanges(const DesktopFrame& frame, std::span<const Mark> layers, std::uint64_t reordered,
                         const Annotation* replacement, std::vector<DesktopFrame>& changes) const;
    Layers marks_;
    std::vector<DesktopFrame> patches_;
};

// 创建文字标注所用的字体。返回值由调用方用 DeleteObject 或 FontHandle 释放。
HFONT CreateAnnotationFont(int pixelSize) noexcept;

}  // namespace picolet
