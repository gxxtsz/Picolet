#pragma once

#include <picolet/capture/image.h>

#include <cstddef>
#include <memory>
#include <vector>

namespace picolet {

// 贴图请求控制窗口重新编辑。WPARAM 是只读合成图指针，LPARAM 是对应的贴图窗口句柄。
// 控制窗口必须先用 Owns 核对两者，再在同步消息返回前复制原图，不得长期保留借用指针。
inline constexpr UINT kEditPin = WM_APP + 16;

// 贴图进入鼠标穿透后异步通知控制窗口，可由托盘提示恢复入口。两个消息参数均为零。
// 不借用贴图地址或窗口句柄，即使贴图已关闭也可以安全处理通知。
inline constexpr UINT kPinPassThrough = WM_APP + 18;

// 右键菜单和 WM_COMMAND 使用同一组操作。复制、保存、重新编辑都读取原尺寸合成图，
// 当前显示倍率、桌面位置、阅读范围和半透明阴影都不影响传给输出接口的像素。
// ToggleReading 在整图贴图和固定阅读视窗之间切换。FitWidth 进入阅读视窗，适应宽度并回到开头。
// ActualSize 在阅读视窗以中心为锚恢复 100%，普通贴图则恢复原尺寸。超长图用视窗展示原尺寸。
// Opacity 系列按不透明度设置整个分层窗口。ToggleLock 防止移动和缩放，仍允许上下左右阅读。
// TogglePassThrough 将鼠标交给下方窗口，必须保留可从托盘调用的 RestoreAll 入口。
enum class PinCommand : UINT {
    Copy = 6201, Save, Edit, ActualSize, Close, ToggleReading, FitWidth,
    Opacity100, Opacity75, Opacity50, Opacity25, ToggleLock, TogglePassThrough
};

// 管理本次进程中的所有贴图。每张贴图持有自己的原尺寸合成图，移动和缩放不修改像素。
// 必须在创建主控制窗口的 UI 线程操作；窗口可单独关闭，退出时由管理器统一清理。
class PinWindows {
public:
    PinWindows() noexcept;
    ~PinWindows();

    static bool Register(HINSTANCE instance, HICON icon) noexcept;

    // 把 image 移入新的置顶窗口，初始位置靠近选区，优先让图片与原选区对齐。
    // 窗口四边各预留 12 个物理像素绘制渐变阴影。普通贴图等比缩小到工作区内，滚轮缩放整张贴图。
    // 高宽比至少为 2.5 且按宽度适配后仍超过可用高度 1.5 倍的图片自动使用阅读视窗。
    // 阅读时滚轮上下浏览、Shift+滚轮左右浏览、Ctrl+滚轮围绕指针缩放，拖动仍移动整个窗口。
    // 分层位图提交成功后才显示窗口。创建失败时返回 HRESULT 并清理窗口，截图会话可重新生成合成图后重试。
    HRESULT Open(HINSTANCE instance, HWND owner, Image&& image, const RECT& selection) noexcept;

    // 仅比较窗口句柄与贴图持有的图像地址，不解引用消息传入的指针。
    // 两个参数必须同时属于同一个尚未销毁的贴图，空值、已关闭窗口或交叉配对都返回 false。
    bool Owns(const Image* image, HWND pin) const noexcept;

    // 返回仍持有原图的贴图总数，包括批量隐藏、临时排除和正在重新编辑的原贴图。
    std::size_t Count() const noexcept;
    // 包括可见但处于穿透状态的贴图。没有可见贴图时，托盘可以禁用“隐藏全部”。
    bool HasVisible() const noexcept;
    // 是否有用户主动隐藏或正在穿透的可见贴图需要恢复。截图临时排除期间不可提前恢复。
    bool CanRestore() const noexcept;
    // 只隐藏当前可见的贴图。不收回图像、不改变各窗口的位置、倍率、锁定和穿透状态。
    void HideAll() noexcept;
    // 重新显示批量隐藏的贴图，并让穿透窗口重新接收鼠标。保留锁定和不透明度，
    // 不显示为重新编辑单独隐藏的原贴图，也不打断进行中的截图排除。
    void RestoreAll() noexcept;

    // 本次截图开始前传 true，同步隐藏此刻可见的贴图。任何一张未能隐藏时回滚本批并返回失败，
    // 调用方须终止采集。成功后由调用方等待桌面合成完成，再读取屏幕。
    // 在采集结束、取消或失败后传 false，仅恢复本批，保留原有穿透状态、主动隐藏状态和后续新贴图。
    // 每个方向均可重复调用，不嵌套计数。若恢复失败，仍可通过托盘再次恢复未显示的窗口。
    HRESULT Exclude(bool enabled) noexcept;

    // 销毁所有仍打开的窗口并释放原图。可重复调用。
    void CloseAll() noexcept;

private:
    friend struct PinTestAccess;
    // UpdateLayeredWindow 的整体 Alpha 不由 GetLayeredWindowAttributes 返回。隔离测试读取
    // 已成功提交的混合参数，避免更改桌面或对真实屏幕取色。无效或已关闭窗口返回 0。
    BYTE Opacity(HWND window) const noexcept;
    struct Pin;
    std::vector<std::unique_ptr<Pin>> pins_;
    bool excluding_ = false;
};

}  // namespace picolet
