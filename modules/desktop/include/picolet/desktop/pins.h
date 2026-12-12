#pragma once

#include <picolet/capture/image.h>

#include <memory>
#include <vector>

namespace picolet {

// 贴图请求控制窗口重新编辑。WPARAM 是只读合成图指针，LPARAM 是对应的贴图窗口句柄。
// 控制窗口必须先用 Owns 核对两者，再在同步消息返回前复制原图，不得长期保留借用指针。
inline constexpr UINT kEditPin = WM_APP + 16;

// 右键菜单和 WM_COMMAND 使用同一组操作。复制、保存、重新编辑都读取原尺寸合成图，
// 当前显示倍率、桌面位置、阅读范围和半透明阴影都不影响传给输出接口的像素。
// ToggleReading 在整图贴图和固定阅读视窗之间切换。FitWidth 进入阅读视窗，适应宽度并回到开头。
// ActualSize 在阅读视窗以中心为锚恢复 100%，普通贴图则恢复原尺寸。超长图用视窗展示原尺寸。
enum class PinCommand : UINT { Copy = 6201, Save, Edit, ActualSize, Close, ToggleReading, FitWidth };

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

    // 销毁所有仍打开的窗口并释放原图。可重复调用。
    void CloseAll() noexcept;

private:
    struct Pin;
    std::vector<std::unique_ptr<Pin>> pins_;
};

}  // namespace picolet
