#pragma once

#include <picolet/desktop/quick_save.h>

namespace picolet {

// 在界面线程显示不抢焦点的倒计时，seconds 范围为 1 至 60。等待期间继续分发窗口消息，
// 允许切换到目标应用和展开菜单。不会向桌面注入输入，也不更改全局快捷键或执行截图。
// S_OK 表示时间已到且浮窗已销毁，调用者应等待合成器刷新后再取帧。Esc、点击取消、
// 锁屏或退出返回 S_FALSE。参数无效、无法显示窗口等错误返回失败的 HRESULT。
HRESULT ShowCaptureCountdown(HINSTANCE instance, HWND owner, unsigned seconds) noexcept;

// 在已初始化 COM 的界面线程编辑快速保存目录和命名模板。预览只展开文件名，不创建文件。
// 仅在确认并成功写入当前用户设置后更新 options 并返回 S_OK。校验或写入失败可在原窗口
// 继续修正。取消或锁屏返回 S_FALSE，窗口创建失败返回错误，两者均保留原 options。
HRESULT EditQuickSave(HINSTANCE instance, HWND owner, QuickSaveOptions& options) noexcept;

// 由同一界面线程在锁屏、注销或退出时调用。取消正在等待的倒计时或设置窗口，包括由
// 设置窗口打开的文件夹选择器。无活动窗口时可以安全地重复调用。
void CancelCaptureOptions() noexcept;

}  // namespace picolet
