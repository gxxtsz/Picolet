#pragma once

#include "history.h"
#include <algorithm>
#include <picolet/desktop/privacy.h>

namespace picolet {

// 向对话框提供历史的只读视图。只传时间和最终合成图的弱引用，不传原始桌面、标注或文件路径。
// 返回后按下标重新查找，任何会话清理都优先于用户发出的操作。
inline PrivacyChoice ShowPrivacy(HINSTANCE instance, HWND owner, const ScreenshotHistory& history,
                                 const GifStorage& gif, bool available) noexcept {
    std::array<PrivacyRow, 10> rows{};
    const auto count = std::min(rows.size(), history.size());
    for (std::size_t i = 0; i < count; ++i) {
        const auto* item = history.Get(i);
        rows[i] = {item->time, item->image};
    }
    return ShowPrivacyDialog(instance, owner, history.enabled(), history.bytes(),
                             std::span(rows).first(count), gif, available);
}

}  // namespace picolet
