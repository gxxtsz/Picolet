#pragma once

#include <picolet/desktop/hotkeys.h>
#include <picolet/desktop/startup.h>

namespace picolet {

// 指南只返回用户意图，由应用在对话框完全关闭后开始截图或打开设置，避免把指南截入成品。
// 用户选择“稍后”、按 Esc、关闭窗口或系统无法创建对话框时均返回 Dismiss。
enum class GuideAction { Dismiss, Capture, Settings };

// 仅在首次手动启动且当前用户尚未看过指南时返回 true。登录自启动直接跳过，
// 不读取或修改已看标记。此查询不会消费首次机会，可在托盘初始化成功后再显示指南。
bool ShouldShowGuide(bool autostart) noexcept;

// 在 UI 线程展示当前截图键、框选和复制方式。keys 与 result 分别是用户配置和本次全局键注册结果，
// 借此区分主动清空、被占用和注册失败。对话框不修改绑定或注册状态。
// first 仅在首次启动引导时传 true，且仅在对话框成功显示并关闭后记录已看。
// 后续因热键异常单独打开时传 false，避免意外跳过用户下一次手动启动时的引导。
GuideAction ShowCaptureGuide(HWND owner, const ShortcutBindings& keys, ShortcutResult result, bool first) noexcept;

// 打开通用及快捷键设置对话框。调用前暂停全局键，返回后由调用方恢复注册。
// 根据目标显示器工作区限制尺寸，顶部设置内容可滚动。提示、保存、取消和版本信息固定在底部。
// 使用 Tab 导航时自动显示焦点控件。录制期间由录制按钮接收翻页等按键，不滚动设置页。
// 已登记的启动命令和当前程序不一致时显示提醒，可打开详情核对、选择和复制完整的新旧路径。
// 此时保持开机自启动勾选并保存会替换旧登记，取消勾选并保存则删除它。系统是否允许启动仍由 Windows 决定。
// 只有点击保存才写入；快捷键提交失败时恢复原启动项，恢复失败会显示实际状态并保持对话框。
// 取消会丢弃未保存草稿。registration 及其借用根键必须活到模态对话框返回；测试可传隔离注册表。
// 返回 -1 表示无法打开对话框，其余值为结束对话框的控件编号。
INT_PTR ShowSettingsDialog(HINSTANCE instance, HWND owner, Hotkeys& hotkeys,
                          const StartupRegistration& registration = StartupRegistration{}) noexcept;

}  // namespace picolet
