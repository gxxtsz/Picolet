#pragma once

#include <picolet/capture/capture_edit.h>
#include <picolet/desktop/hotkeys.h>
#include <picolet/desktop/image_view.h>
#include <picolet/desktop/paint_buffer.h>
#include <picolet/desktop/toolbar.h>
#include <picolet/win32.h>

#include <array>

namespace picolet {

inline constexpr UINT kOverlayAction = WM_APP + 2;
// RecordGif 仅由普通截图工具栏在选区有效时投递，应用随后接管录制会话。
// Interrupt 只表示普通遮罩意外失焦。应用可暂存当前会话，主动放弃始终发送 Cancel。
// SaveAndCopy 使用同一份合成结果先保存再复制，不允许因取消或保存失败而访问剪贴板。
// Split 只从长图编辑器发出。文字已提交，控制窗口使用 Render 获取应用裁剪和标注后的原尺寸合成图。
// QuickSave 将裁剪并合成后的可见图片输出到用户配置的目录，不访问剪贴板。
enum class OverlayAction : WPARAM { Cancel, Copy, Save, Pin, LongCapture, RecordGif, Interrupt, SaveAndCopy, Split, QuickSave };

// 置顶遮罩和选区工具栏。调用方保有冻结帧，在关闭遮罩之前不能修改或释放它。
// 选区和标注使用桌面物理坐标，工具栏与尺寸标签各自按所在屏幕的 DPI 布局。
class SelectionOverlay {
public:
    static bool Register(HINSTANCE instance, HICON icon) noexcept;

    // 在冻结帧上开始一次会话，并复制本次会话的局部快捷键。anchor 是初始鼠标位置。
    // snapWindow 为本次窗口识别开关，关闭时即使单击也只进行自由框选。
    HRESULT Open(HINSTANCE instance, HWND owner, const DesktopFrame& frame, POINT anchor,
                 const ShortcutBindings& shortcuts, bool snapWindow = true) noexcept;

    // 仅接收本进程上次成功输出时的屏幕坐标。若原选区不能完整落在当前画面中则禁用复用。
    // 调用时必须已成功 Open，切换显示配置后不可再使用旧范围。
    void SetLastArea(RECT area) noexcept;
    // 在新冻结的桌面画面上选中上次范围，不复制旧像素或标注，不直接执行任何输出。
    // 范围已失效、正在拖动或编辑文字等情况下返回 false，当前编辑保持不变。
    bool ReuseLastArea() noexcept;

    // 在普通可调整窗口中编辑完整长图。frame 由应用持有，history 成功打开后才转移到本对象。
    // anchor 为原桌面选区，仅用于选择窗口所在显示器和贴图位置；图片坐标从 (0,0) 开始。
    // partial 为 true 表示用户主动只保留了可靠片段，窗口标题与初始提示会标明结果不完整。
    // 此状态只供界面使用，导出时不向图像写入提示内容。
    HRESULT OpenEditor(HINSTANCE instance, HWND owner, const DesktopFrame& frame, RECT anchor,
                       const ShortcutBindings& shortcuts, AnnotationHistory&& history, bool partial = false) noexcept;

    // 挂起普通遮罩，保留选区及历史。恢复时清除待处理标记，显示指定的中文状态。
    void Suspend() noexcept;
    void Resume(const wchar_t* status = nullptr) noexcept;

    // 读取不含标注的首帧，以及完成采集后迁移原历史。失败均保留原会话。
    HRESULT CaptureSeed(Image& result) const noexcept;
    HRESULT MapHistory(const SeedPlacement& placement, const DesktopFrame& target, AnnotationHistory& result) const noexcept;

    // 从应用消息循环转发属于遮罩或工具栏的键盘消息。返回 true 时无需再分发这条消息。
    // 编辑文字时保留原生输入控件行为，不将输入解释成截图命令。
    bool HandleKey(const MSG& message) noexcept;

    // 取消会话；若正显示系统保存对话框，先标记会话失效，由控制窗口在对话框返回后关闭。
    void Cancel() noexcept;
    void Close() noexcept;

    // 输出期间锁定选区及标注，允许应用把系统保存对话框设为遮罩的子窗口。
    // 取消保存或输出失败后调用 Retry，恢复界面并保留编辑内容。
    void BeginOutput() noexcept;
    void Retry(const wchar_t* status) noexcept;
    // 合成已应用选区内的原始像素和标注。长图裁剪预览中的临时范围不影响结果。
    HRESULT Render(Image& result) const noexcept;

    // 录制前只考察已提交且尚未撤销的标注。即使没有可转换的矩形，
    // 文字、箭头等也会触发确认和录后预览，避免误认为标注自动进入动图。
    bool HasAnnotations() const noexcept { return !history_.empty(); }
    // 取得与当前选区相交的遮挡候选，坐标相对录制区域左上角。提取失败必须终止录制。
    HRESULT GifMasks(std::vector<RECT>& masks) const noexcept { return history_.GifMasks(selection_, masks); }

    bool invalidated() const noexcept { return invalidated_; }
    HWND window() const noexcept { return window_; }
    const RECT& selection() const noexcept { return selection_; }

private:
    // 仅仓库内的绘制回归测试读取窗口脏区域和缓存状态，不向应用调用方增加接口。
    friend struct PaintTestAccess;
    enum class Drag { None, Create, Move, Resize, Mark, Pan, CropTop, CropBottom, CropLeft, CropRight,
                      Toolbar, Object, First, Last };
    struct CropGuides {
        RECT image{};
        LONG top = 0, bottom = 0, left = 0, right = 0;
        RECT topGrip{}, bottomGrip{}, leftGrip{}, rightGrip{};
    };
    struct CropHit {
        Drag edge = Drag::None;
        bool overview = false;
    };

    static LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) noexcept;
    static LRESULT CALLBACK TextProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
                                     UINT_PTR id, DWORD_PTR data) noexcept;
    LRESULT Handle(UINT message, WPARAM wparam, LPARAM lparam) noexcept;

    void Command(Shortcut shortcut) noexcept;
    // 标注工具切换时恢复该工具的上次选择。调整已选对象只写入标注历史，不改新笔画的默认值。
    void PressButton(ToolbarButton button) noexcept;
    // 从滑块读取画笔线宽或文字、序号的大小。拖动结束时才保存偏好，避免每个刻度都写注册表。
    void AdjustSize() noexcept;
    // 按工具分别记忆颜色、线宽、字号与填充。只记录样式，绝不记录画布坐标、文字或图片。
    void RememberToolStyle() noexcept;
    void RestoreToolStyle() noexcept;
    // 取消最内层交互。没有可退回的操作时，长图须明确确认才允许丢弃。
    void CancelCurrent() noexcept;
    // 新范围确定后才提交重选动作。若失败则还原旧选区和标注，剪贴板不变。
    void CommitReselection() noexcept;
    void PostAction(OverlayAction action) noexcept;
    void SelectFullscreen() noexcept;
    // 悬停命中只绘制候选边框。坐标与冻结画面一样使用虚拟桌面像素，拖动后立即取消候选。
    void HoverWindow(POINT point) noexcept;
    // 以客户区位置重新定位放大镜。普通遮罩偏移至虚拟屏幕坐标，长图按滚动和缩放逆变换，
    // 两者都只取最终合成的图像像素，不读取屏幕上的工具栏、选区边框和暗色遮罩。
    void UpdateLens(POINT client) noexcept;
    // 清除显示范围并使旧位置失效，保留用户在本次会话选择的开关状态。
    void HideLens() noexcept;
    // 在本次重绘的区域内绘制放大镜，图片本身、标注历史和导出结果均不受影响。
    void PaintLens(HDC dc) const noexcept;
    // 按方向键移动整个选区，resize 时只移动右边或下边。fast 对应每次十个物理像素。
    void NudgeSelection(UINT key, bool resize, bool fast) noexcept;
    // 应用已经校验的选区，保留现有标注位置。主动重选时统一交给重选历史处理。
    void ChooseArea(RECT selected) noexcept;
    void BeginDrag(POINT point) noexcept;
    // 坐标使用原图物理像素，shift 取自对应鼠标消息。预览和抬键提交共用相同约束。
    void UpdateDrag(POINT point, bool shift = false) noexcept;
    void EndDrag(POINT point, bool shift = false) noexcept;
    // 在选区内部将直线端点吸附到 45 度倍角，或将形状约束为等宽高。跨屏负坐标也适用。
    POINT ConstrainMark(POINT first, POINT point, EditTool tool) const noexcept;
    // 结束或取消工具栏拖动后，将预览切换回原生按钮，并同步更新最后一帧。
    void FinishToolbarDrag() noexcept;
    void AbortDrag() noexcept;
    unsigned HitEdges(POINT point) const noexcept;
    // 按当前工具创建草稿，序号从历史中推算。取消草稿不会占用序号。
    Annotation MakeMark(POINT point) const noexcept;
    // point 始终是用户点击的原图坐标。独立输入区仅用于编辑，不参与输出坐标及换行计算。
    // original 非空时加载已提交文字；所有输入仍作为草稿，提交前不改动原对象与历史。
    void BeginText(POINT point, const Annotation* original = nullptr) noexcept;
    // point 是原图坐标，仅当命中可编辑文字时启动原位编辑并返回 true。
    bool EditTextAt(POINT point) noexcept;
    // 对象命中从顶层向下查找。拖动全程保留初始笔画，以原图位移或箭头端点生成候选。
    // 未命中返回 false，交由普通选区调整或长图平移。取消时保留原图及重做分支。
    bool BeginObject(POINT point) noexcept;
    // 调整端点时可用 Shift 约束方向。平移整笔时不改变原形状。
    void UpdateObject(POINT point, bool shift) noexcept;
    void EndObject(bool commit) noexcept;
    bool ObjectDragging() const noexcept { return drag_ == Drag::Object || drag_ == Drag::First || drag_ == Drag::Last; }
    // 绘制选中轮廓与抓手。预览仅临时替换当前层，在所有上层遮挡之前合成，绝不写入历史。
    void PaintObject(HDC dc) const noexcept;
    // 按已提交分块叠绘后，再覆盖拖动或修改文字影响的分块。未变化的分块不在预览时复制。
    // 返回的视图只在下一次预览请求或结束编辑之前有效。
    std::span<const DesktopFrame> ObjectPatches() const noexcept;
    // 操作已选对象。置顶为 true，置底为 false。每次成功修改都单独进入撤销时间线。
    void RemoveObject() noexcept;
    void ReorderObject(bool front) noexcept;
    void ApplyObjectStyle() noexcept;
    // 在原图坐标 point 命中对象时显示操作菜单，返回 true 表示已消费右键。
    bool ObjectMenu(POINT point) noexcept;
    // 对象选中时显示对应工具参数，画布仍处于选择模式，避免拖动时创建新标注。
    EditTool VisibleTool() const noexcept;
    // 按成品的物理像素排版后，换算为普通截图或长图画布坐标。输入面板优先避开实际落点、
    // 首行和工具栏。输入法组词时只更新预览范围，不移动原生编辑框及候选窗口。
    void LayoutText() noexcept;
    // 在画布上标出真实文字起点或排版边界，再绘制独立输入面板的标题。仅用于窗口重绘，
    // 不改草稿内容、图层像素、撤销历史或输出。编辑结束后连同面板一起清除。
    void PaintTextGuide(HDC dc) const noexcept;
    // 输入面板和文字起点提示可能伸出截图选区。移动、提交及取消前后均须刷新这些区域。
    void InvalidateTextPanel() const noexcept;
    // 从原生编辑控件同步文字草稿并刷新落点预览。组合输入期间不允许提交或销毁输入框。
    void PreviewText() noexcept;
    // commit 决定提交还是放弃。组合输入未结束或提交失败时保留原生编辑器和定位提示。
    bool FinishText(bool commit) noexcept;
    // 字号和颜色只影响画布与最终成品，参数更新后同步重新测量定位角标。
    void UpdateTextStyle() noexcept;

    // 等待框选或拖动创建选区时，用桌面物理坐标 point 查找鼠标所在显示器。
    // 按该屏幕的 DPI 创建并缓存大号十字，切换光标后释放旧句柄，失败时使用常规十字。
    void SetSelectionCursor(POINT point) noexcept;
    // 根据画布命中位置或已捕获的拖动操作设置光标。point 使用桌面物理坐标。
    void SetCanvasCursor(POINT point) noexcept;
    // 窗口显示或选区状态变化后，按当前鼠标位置同步画布和工具栏光标。
    // 仅在命中遮罩客户区或工具栏控件时生效，非客户区的光标由系统处理。
    void RefreshCursor() noexcept;

    RECT ToClient(RECT rect) const noexcept;
    POINT MessagePoint() const noexcept;
    // 取得选区左上角所在显示器的客户区物理范围与 DPI，供尺寸标签单独布局。
    ToolbarArea DimensionScreen() const noexcept;
    void LayoutPanel() noexcept;
    void Status(const wchar_t* text) noexcept;
    // contentChanged 只在已提交的像素变化时为 true；草稿或工具切换不重建长图缩略图。
    void RepaintSelection(const RECT& previous, bool contentChanged = true) noexcept;

    // 马赛克草稿只影响原选区内的矩形。每次改变终点前后各标记一次，旧预览由底图重绘清除。
    RECT MosaicDraftArea() const noexcept;
    void InvalidateMosaicDraft() const noexcept;
    // 在已裁到选区的 DC 上叠绘草稿，马赛克只在草稿区域需要重绘时计算像素。
    void PaintDraft(HDC dc) const noexcept;
    void Paint() noexcept;
    // 在指定 DC 上绘制普通截图；底图、标注及标签由外层统一缓冲后提交。
    void PaintSelection(HDC dc) const noexcept;

    // 长图编辑专用布局、可见行绘制、缩放和 32 位滚动条同步；普通截图仍使用原有桌面坐标。
    void LayoutEditor() noexcept;
    void PaintEditor(HDC dc) noexcept;
    void DrawDocumentImage(HDC dc, const Image& image, RECT bounds) const noexcept;
    void UpdateScrollbars() noexcept;
    void ScrollEditor(int bar, UINT command) noexcept;
    bool ChangeView() noexcept;
    POINT ClientCursor() const noexcept;
    // 创建编辑器的缩放与裁剪控件。控件归编辑窗口所有，部分创建失败时由 Close 一并销毁。
    bool CreateEditorControls(HINSTANCE instance) noexcept;
    // 识别并分发编辑窗口的原生按钮，统一鼠标点击与键盘激活入口。
    bool IsEditorButton(HWND button) const noexcept;
    void PressEditorButton(HWND button) noexcept;
    // 将原图行或列在画布中居中，只调整对应的滚动轴，接近图像边界时限制滚动范围。
    void CenterDocumentRow(double row) noexcept;
    void CenterDocumentColumn(double column) noexcept;
    // before 为本次视图操作前的快照；仅刷新画布、定位框新旧范围及变化的缩放文字。
    // 此方法同步滚动条，但不重排工具栏、不重建缩略图；位置无变化时不触发刷新。
    void RefreshEditorView(const ImageViewport& before) noexcept;
    // 将原图可见范围映射为缩略图客户区定位框；空缩略图返回空矩形。
    RECT OverviewPosition(const ImageViewport& view) const noexcept;
    // 缩放文字在客户区中的物理像素范围，绘制及局部刷新使用同一矩形。
    RECT ZoomLabel() const noexcept;

    // 先提交正在编辑的文字，再在完整原图上预览。应用时将预览范围提交到 selection_。
    // 取消时使用原有选区。两种退出方式都恢复编辑控件，并按最终范围重算视图。
    void BeginCrop() noexcept;
    void EndCrop(bool apply) noexcept;
    void RefreshCropMode() noexcept;
    // bounds 为原图坐标的半开矩形，至少保留一行一列。只更新裁后尺寸与预览，
    // 不移动已有标注或修改裁掉的原始像素。应用时整次四边调整只进入一条撤销记录。
    void SetCropPreview(const RECT& bounds) noexcept;
    // 以客户区物理像素计算裁剪线和拖柄。缩略图的四枚拖柄各占一侧，即使缩略图极窄或裁剪线重合，
    // 仍可分别调节每条边。画布绘制与命中共用此几何。
    CropGuides CropGeometry(bool overview) const noexcept;
    CropHit HitCropGrip(POINT client) const noexcept;
    void PaintCropGuides(HDC dc, bool overview) const noexcept;
    // 鼠标捕获期间从按下点计算单轴位移。上下边传客户区 y，左右边传客户区 x，
    // 以画布缩放或缩略图对应轴的比例换算原图像素。取消或失去捕获时恢复本次拖动前的预览。
    static bool HorizontalCrop(Drag edge) noexcept { return edge == Drag::CropLeft || edge == Drag::CropRight; }
    bool IsCropDrag() const noexcept;
    void BeginCropDrag(CropHit hit, LONG clientAxis) noexcept;
    void UpdateCropDrag(LONG clientAxis) noexcept;
    void FinishCropDrag(bool commit) noexcept;

    HWND window_ = nullptr;
    HWND owner_ = nullptr;
    HWND textEdit_ = nullptr;
    PaintBuffer paintBuffer_;
    CaptureToolbar toolbar_;
    const DesktopFrame* frame_ = nullptr;
    ShortcutBindings shortcuts_{};
    Image dark_;
    AnnotationHistory history_;
    Annotation draft_;
    std::uint64_t selectedId_ = 0;  // 只保存稳定编号，撤销重做或切换工具时取消选择。
    mutable std::vector<DesktopFrame> objectPreview_;
    FontHandle textFont_;
    UINT textDpi_ = 0;
    RECT textPanel_{}, textBadge_{}, textGuide_{};  // 均为客户区坐标，仅编辑文字时有效。
    UniqueHandle<HCURSOR, DestroyCursor> crosshair_;
    UniqueHandle<HCURSOR, DestroyCursor> selectionCursor_;
    HMONITOR selectionCursorMonitor_ = nullptr;
    UINT selectionCursorDpi_ = 0;
    UINT dpi_ = USER_DEFAULT_SCREEN_DPI;
    RECT selection_{};
    RECT hoverWindow_{}, clickWindow_{}, lastArea_{};
    bool snapWindow_ = true;
    bool magnifier_ = false;
    RECT lens_{};
    UINT lensDpi_ = 96;
    POINT lensCursor_{}, samplePixel_{};
    // 非空时由调用方同步接收当前色值，用于隔离测试。正常路径仅在按下复制键时写系统剪贴板。
    HRESULT (*colorCopy_)(HWND, const wchar_t*) noexcept = nullptr;
    RECT original_{};
    RECT beforeReselect_{};  // 非空表示等待新选区，保留原标注直到提交成功。
    POINT anchor_{};
    POINT start_{};
    unsigned edges_ = EdgeNone;
    EditTool tool_ = EditTool::Select;
    EditTool shape_ = EditTool::Rectangle;
    Drag drag_ = Drag::None;
    ToolbarStyle style_;
    // 即使当前用户没有注册表写权限，也能在本次编辑中记住各工具的设置。
    std::array<std::optional<ToolbarStyle>, static_cast<std::size_t>(EditTool::Redact) + 1> styles_{};
    wchar_t historyStatus_[80]{};  // 供状态标签持有，直到下一次编辑或布局。
    const wchar_t* status_ = nullptr;
    bool activated_ = false;
    bool invalidated_ = false;
    bool pending_ = false;
    bool busy_ = false;
    bool closing_ = false;
    bool composingText_ = false;
    bool paletteOpen_ = false;
    bool toolbarHidden_ = false;  // 本次编辑临时隐藏，继续拖动选区或绘制时保持隐藏。
    bool menuActive_ = false;     // 原生菜单暂时接管输入，此时不挂起整次截图。
    POINT barOrigin_{};           // 拖动把手前的客户区坐标，用于取消和越界后准确回退。
    bool editorMode_ = false;
    bool suspended_ = false;
    ImageViewport viewport_;
    RECT overview_{};
    Image overviewImage_;
    HWND fitButton_ = nullptr, actualButton_ = nullptr;
    HWND cropButton_ = nullptr, applyCropButton_ = nullptr, cancelCropButton_ = nullptr, resetCropButton_ = nullptr;
    HWND cropSizeLabel_ = nullptr, splitButton_ = nullptr;
    FontHandle editorFont_;
    UINT editorFontDpi_ = 0;
    POINT panStart_{};
    double panX_ = 0, panY_ = 0;
    bool cropping_ = false, cropOverviewDrag_ = false;
    RECT cropPreview_{}, cropDragStart_{};
    LONG cropDragAxis_ = 0;
};

}  // namespace picolet
