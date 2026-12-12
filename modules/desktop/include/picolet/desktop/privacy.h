#pragma once

#include <picolet/capture/image.h>
#include <picolet/desktop/gif_clipboard.h>
#include <memory>
#include <span>

namespace picolet {

// 列表按最新在前排列。窗口只持有弱引用，主程序收到锁屏通知清空历史后不能再次访问图片。
struct PrivacyRow {
    SYSTEMTIME time;
    std::weak_ptr<const Image> image;
};

enum class PrivacyAction { Close, Copy, Save, Pin, ClearGif, Toggle, Clear };
struct PrivacyChoice {
    PrivacyAction action = PrivacyAction::Close;
    std::size_t index = 0;  // 只有复制、保存和贴图使用行号。收到结果后主窗口要重新核对有效性。
};

// 借用本次会话的统计、历史列表和临时文件占用，不修改任何设置或文件。available 仅表示
// 临时文件状态能否读取，失败时禁用该项清理。创建失败或按 Esc 返回 Close。只在 UI 线程调用。
PrivacyChoice ShowPrivacyDialog(HINSTANCE instance, HWND owner, bool enabled, std::size_t bytes,
                                std::span<const PrivacyRow> rows, const GifStorage& gif, bool available) noexcept;

// 在锁屏、注销或退出时关闭当前线程的隐私对话框，放弃尚未执行的操作，无窗口时无副作用。
void ClosePrivacyDialog() noexcept;

}  // namespace picolet
