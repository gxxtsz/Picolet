#pragma once

#include <picolet/capture/capture_edit.h>
#include <picolet/desktop/hotkeys.h>
#include <picolet/win32.h>
#include <picolet/desktop/paint_buffer.h>

#include <commctrl.h>

#include <array>
#include <optional>

namespace picolet {

// 可见控件的顺序即 Tab 顺序。SaveAndCopy、QuickSave 和 Magnifier 在两种模式下都由“更多”菜单提供。
// ExactSize、ReuseArea 和 SnapWindow 仅用于普通截图。菜单沿用主栏的按钮命令分发。
// 主栏、参数栏和色板中的按钮都由同一个遮罩窗口接收命令。
enum class ToolbarButton : std::size_t {
    Select, Reselect, Fullscreen, LongCapture, RecordGif, Shapes, Arrow, Pen, Text, Mosaic, Number, Highlighter, Redact,
    Undo, Redo, Pin, Save, Cancel, Copy, More,
    SaveAndCopy, QuickSave, Rectangle, Ellipse, Line, Outline, Solid, Size, Color, Red, Yellow, Green, Blue, White, Black,
    ExactSize, ReuseArea, SnapWindow, Magnifier, Count
};

// 便捷按键仅在没有占用时使用。工具栏提示与遮罩的按键分发共用同一判断，
// 保留所有已配置命令的优先级。发生冲突时用户仍可通过“更多”执行对应操作。
inline constexpr Hotkey kSaveAndCopyHotkey{MOD_CONTROL | MOD_SHIFT, 'S'};
// 快速保存只作用于已框选的合成图，无需占用额外的系统全局快捷键。
inline constexpr Hotkey kQuickSaveHotkey{MOD_CONTROL | MOD_ALT, 'S'};
inline constexpr Hotkey kExactSizeHotkey{MOD_CONTROL, 'D'};
inline constexpr Hotkey kReuseAreaHotkey{MOD_CONTROL, 'R'};
inline constexpr Hotkey kMagnifierHotkey{0, 'M'};
inline constexpr Hotkey kMoreHotkey{0, VK_F10};
inline bool CanUseToolbarHotkey(const ShortcutBindings& shortcuts, Hotkey key) noexcept {
    for (const auto& binding : shortcuts)
        if (binding == key) return false;
    return true;
}
inline bool CanUseSaveAndCopyHotkey(const ShortcutBindings& shortcuts) noexcept {
    return CanUseToolbarHotkey(shortcuts, kSaveAndCopyHotkey);
}

inline constexpr std::array<COLORREF, 6> kToolbarColors{
    RGB(239, 68, 68), RGB(250, 204, 21), RGB(74, 222, 128),
    RGB(59, 130, 246), RGB(255, 255, 255), RGB(15, 23, 42)
};

// 线宽和字号使用导出图片的物理像素，工具栏本身的缩放不会改变这些值。
// 编号的大小复用 textSize，由绘制层按字号计算圆形尺寸。荧光笔的 width 已是完整笔宽，
// 不再按画笔线宽乘倍数。实心遮挡仅使用 color，始终不透明，不受形状的 filled 状态影响。
struct ToolbarStyle {
    static constexpr int kMinWidth = 1;
    static constexpr int kMaxWidth = 24;
    static constexpr int kMinTextSize = 12;
    static constexpr int kMaxTextSize = 72;

    int width = 4;
    int textSize = 24;
    std::size_t color = 0;
    bool filled = false;
};

// 布局所需的会话状态。由遮罩管理选区、历史和标注草稿，工具栏只负责显示与输入。
struct ToolbarView {
    EditTool tool = EditTool::Select;
    ToolbarStyle style;
    bool canUndo = false;
    bool canRedo = false;
    bool paletteOpen = false;
    bool document = false;  // 长图编辑时固定主栏，Select 用作移动视图，隐藏重选、全屏、长截图和 GIF 录制。
    SIZE imageSize{};       // 文档模式尺寸标签使用原图像素，不随预览缩放。
    bool snapWindow = true; // 普通截图中“自动识别窗口”的勾选状态，切换由遮罩处理。
    bool reuseArea = false; // 存在可复用的历史范围时启用相应菜单命令，工具栏不保存任何截图坐标。
    bool magnifier = false; // 当前是否启用像素放大镜。指针暂离图像时保留勾选，以便返回图像后继续取色。
};

// 显示区域使用遮罩客户区的物理坐标，dpi 只决定此处的界面尺寸和字体。
struct ToolbarArea {
    RECT bounds;
    UINT dpi;
};

// 截图遮罩内的原生子控件与自绘界面。矩形、鼠标坐标和绘图 DC 均使用遮罩客户区的物理像素。
// 必须在所属 UI 线程上使用，Create 后由遮罩转发 WM_DRAWITEM、WM_NOTIFY 和 WM_HSCROLL。
class CaptureToolbar {
public:
    // 创建隐藏控件和提示窗。快捷键显示文本会复制到本对象，不依赖调用方的存储期。
    bool Create(HWND parent, HINSTANCE instance, const ShortcutBindings& shortcuts) noexcept;
    void Close() noexcept;
    // 创建时读取一次系统高对比度主题。父窗收到 WM_SETTINGCHANGE 或 WM_SYSCOLORCHANGE
    // 后也应调用本方法。只更新工具栏、滑块和标签配色，不改变历史、画笔颜色或焦点。
    void RefreshContrast() noexcept;
    // 返回借用的“更多”按钮句柄，供遮罩将键盘入口和鼠标点击汇入同一命令路径。
    // 尚未创建或已关闭时为空。隐藏工具栏时控件仍存在，触发前须检查其可见和启用状态。
    HWND MoreButton() const noexcept { return controls_[static_cast<std::size_t>(ToolbarButton::More)]; }
    // 在布局前更新两枚历史按钮的操作说明，保留用户配置的快捷键。
    // 传入空串表示没有可用动作。函数立即复制文字，不保留传入指针。
    void HistoryTips(const wchar_t* undo, const wchar_t* redo) noexcept;

    // work 是主栏所在显示器的工作区，labelScreen 是选区左上角所在显示器的范围。
    // 空选区时显示全屏、取消、更多和开始提示。status 是可选的即时提示，本方法会复制文本。
    void Layout(const ToolbarArea& work, const ToolbarArea& labelScreen, const RECT& selection,
                const ToolbarView& view, const wchar_t* status) noexcept;

    // 只更新尺寸标签及其前后绘制区域，不移动或显示子控件。空选区会清除标签。
    // screen 决定标签的缩放和可见边界，显示的宽高始终取自 selection 的物理像素。
    void LayoutDimension(const ToolbarArea& screen, const RECT& selection) noexcept;

    // 隐藏两级工具栏、色板和所有标签。拖动选区时可再单独调用 LayoutDimension。
    void Hide() noexcept;
    // 只有主栏、参数栏和色板接收点击。尺寸、状态标签允许鼠标穿透到选区和画布。
    bool Contains(POINT client) const noexcept;
    // 返回当前主栏、参数栏、色板、尺寸和状态标签的客户区物理矩形快照，隐藏项为空。
    // 放大镜需要避开所有可见元素，包括允许鼠标穿透、不会被 Contains 命中的标签。
    std::array<RECT, 5> Obstacles() const noexcept { return {main_, options_, palette_, dimension_, status_}; }
    // 普通截图的主栏左侧是拖柄，隐藏期间和文档编辑时始终返回 false。
    bool IsGrip(POINT client) const noexcept { return PtInRect(&grip_, client) != FALSE; }
    // 返回最近一次布局实际采用的左上角，供拖动开始时记录锚点、取消拖动时恢复原位。
    POINT Position() const noexcept { return {main_.left, main_.top}; }
    // 以当前主栏位置加上客户区物理像素增量，下一次 Layout 将其限制在工作区内。
    // 临时隐藏或切换标注工具保留手动位置，Close 清除。文档工具栏始终固定在顶部。
    void MoveBy(POINT delta) noexcept;
    // 拖动时将按钮和滑块并入父窗口的离屏画面，不单独移动原生子窗口。
    // 仅在取得鼠标捕获后启用。松手或取消时关闭，并立即调用 Layout 恢复可交互控件。
    void SetDragging(bool dragging) noexcept;
    // 检查客户区中的候选输入框是否盖住可操作的面板和提示，供文字编辑浮窗避让。
    bool Overlaps(const RECT& box) const noexcept;

    // 文档模式下工具栏和状态标签的最低边缘，供编辑器把画布放在控件下方。
    int Bottom() const noexcept;

    // 判断消息是否由本工具栏的控件发出。
    // 点击“更多”时按当前会话列出组合输出、选区设置和窄屏折叠项。选中返回原命令编号，
    // 取消菜单、没有可用历史时请求复用、或收到过期的选区设置命令均返回空值。
    std::optional<ToolbarButton> Clicked(WPARAM command, LPARAM sender) const noexcept;
    bool IsButton(HWND window) const noexcept;
    bool IsSlider(HWND window) const noexcept;
    // 文字和自动编号的滑块返回字号，荧光笔与其余有线宽的工具返回实际笔宽。
    // SetValue 仅同步当前工具的数值标签和布局缓存，使拖动期间不会重排参数栏。
    int SliderValue() const noexcept;
    void SetValue(int value) noexcept;

    // 绘制底板、标签和各控件。返回空值表示消息应交给窗口的默认处理。
    void Paint(HDC dc) const noexcept;
    bool DrawButton(const DRAWITEMSTRUCT& item) const noexcept;
    std::optional<LRESULT> DrawSlider(const NMHDR& item) const noexcept;

private:
    // 绘制测试核对无变化布局及标签的脏区域；不增加应用侧可调用接口。
    friend struct PaintTestAccess;
    // 默认配色与系统高对比度共用同一绘制路径。色板样本始终表示真实的导出颜色。
    struct Colors {
        COLORREF surface = RGB(255, 255, 255), ink = RGB(22, 24, 27), muted = RGB(96, 101, 111);
        COLORREF border = RGB(213, 218, 225), disabled = RGB(149, 155, 165), alert = RGB(201, 38, 48);
        COLORREF primary = RGB(0, 119, 71), onPrimary = RGB(255, 255, 255);
        COLORREF hover = RGB(227, 238, 252), active = RGB(209, 226, 249), down = RGB(190, 214, 246);
        COLORREF focus = RGB(13, 73, 168);
        bool contrast = false;
    };
    // 按系统背景、正文、突出色、突出色上的文字、禁用文字构造配色。
    // 将映射与读系统设置分开，隔离窗口可验证不同主题，无需改变用户的桌面配色。
    static Colors ContrastColors(COLORREF background, COLORREF text, COLORREF highlight,
                                 COLORREF highlightedText, COLORREF disabled) noexcept;
    static constexpr auto kCount = static_cast<std::size_t>(ToolbarButton::Count);
    static LRESULT CALLBACK ButtonProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
                                       UINT_PTR id, DWORD_PTR data) noexcept;
    // 使面板和圆角外沿失效。拖动时固定标签由布局方法单独更新，避免其扩大重绘范围。
    void InvalidateSurfaces(bool barsOnly = false) const noexcept;
    // 按当前布局绘制暂时隐藏的工具栏子控件。复用控件自身的绘制逻辑和滑块位置。
    void PaintDragControls(HDC dc) const noexcept;
    // 同步“更多”菜单与系统悬停提示的动态文案。原生提示控件可能复制字符串，更新缓冲后
    // 还须通知它刷新。相同文本跳过通知，避免鼠标移动期间反复重启提示计时。
    void UpdateTip(ToolbarButton button, const wchar_t* text) noexcept;
    // 判断标签候选位置是否会被工具栏、参数栏或色板占用。
    bool OverlapsBars(const RECT& rect) const noexcept;

    HWND parent_ = nullptr;
    Colors colors_;
    bool moreHotkey_ = false;
    LONG copyTextWidth_ = 0;
    std::array<wchar_t, 128> undoTip_{}, redoTip_{};
    HWND tooltip_ = nullptr;
    HWND hovered_ = nullptr;
    std::array<HWND, kCount> controls_{};
    std::array<std::array<wchar_t, 128>, kCount> tooltipText_{};
    FontHandle font_;
    FontHandle dimensionFont_;
    // 控件由父窗口同步回调绘制，缓冲可复用；const 绘制方法只修改绘图资源。
    mutable PaintBuffer controlPaintBuffer_;
    UINT dpi_ = USER_DEFAULT_SCREEN_DPI;
    UINT dimensionDpi_ = USER_DEFAULT_SCREEN_DPI;
    ToolbarView view_;
    RECT main_{}, options_{}, palette_{}, dimension_{}, status_{}, sizeLabel_{}, valueLabel_{};
    RECT grip_{};
    std::optional<POINT> manualPosition_;
    std::array<bool, kCount> overflow_{};
    std::array<RECT, 7> separators_{}; // 前五条分隔主栏中的操作组，后两条分隔形状和样式参数。
    wchar_t hintText_[128]{};
    wchar_t dimensionText_[128]{};
    wchar_t statusText_[128]{};
    int value_ = 4;
    int dimensionWidth_ = 0;
    bool layoutValid_ = false, dragging_ = false;
    ToolbarArea lastWork_{}, lastLabelScreen_{};
    RECT lastSelection_{};
    std::array<RECT, kCount> controlBounds_{};
};

}  // namespace picolet
