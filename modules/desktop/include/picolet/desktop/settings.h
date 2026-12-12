#pragma once

#include <picolet/desktop/hotkeys.h>
#include <picolet/desktop/startup.h>

namespace picolet {

// 从当前用户独立的 v1 偏好设置读取贴图右键行为，不创建注册表键，也不访问快捷键配置。
// 只有明确开启时才直接关闭贴图。未设置、格式不正确或读取失败时返回 false，右键显示菜单。
bool ReadPinRightClickClose() noexcept;

// 保存当前用户的贴图右键行为。true 写入兼容开关，false 移除该值并恢复默认菜单。
// 不改动同一键中的其他偏好。返回 S_OK 表示保存成功，失败时保留原生注册表错误码。
HRESULT WritePinRightClickClose(bool enabled) noexcept;

// 独立保留各设置的写入和恢复结果，界面不可把回滚失败误报为“原设置已保留”。
struct SettingsCommitResult {
    HRESULT startup = S_OK;
    HRESULT pin = S_OK;
    ShortcutResult shortcut;
    HRESULT rollback = S_OK;
    HRESULT pinRollback = S_OK;
    bool succeeded() const noexcept {
        return SUCCEEDED(startup) && SUCCEEDED(pin) && shortcut.error == ShortcutError::None &&
               SUCCEEDED(rollback) && SUCCEEDED(pinRollback);
    }
};

// 同一界面线程内先验证整组快捷键，再改启动项和贴图偏好，最后提交变更的快捷键。
// enabled 为空表示启动项未变、读取失败或不可编辑，必须跳过该设置；executable 仅在开启时使用。
// pinRightClickClose 只在用户更改复选框后传入。未更改时完全跳过，写入后若快捷键失败则恢复原行为。
// applyShortcuts 必须符合 Hotkeys::Apply 的约定：失败不改变已保存快捷键，且不抛异常。
// 启动项真正改变后才需要回滚；原始类型、原始字节及不存在状态全部恢复。回滚错误单独交付界面。
// 使用回调把快捷键原有提交逻辑保留在其所有者内，也让测试可以模拟写入失败而不修改真实快捷键。
template <typename ApplyShortcuts>
SettingsCommitResult CommitSettings(const StartupRegistration& registration, std::optional<bool> enabled,
                                    std::wstring_view executable, const ShortcutBindings& current,
                                    const ShortcutBindings& requested, ApplyShortcuts&& applyShortcuts,
                                    std::optional<bool> pinRightClickClose = std::nullopt) noexcept {
    SettingsCommitResult result;
    result.shortcut = ValidateBindings(requested);
    if (result.shortcut.error != ShortcutError::None) return result;
    StartupValue before;
    if (enabled) {
        result.startup = registration.SetEnabled(*enabled, executable, &before);
        if (FAILED(result.startup)) return result;
    }
    const bool pinBefore = pinRightClickClose && ReadPinRightClickClose();
    const bool changePin = pinRightClickClose && *pinRightClickClose != pinBefore;
    if (changePin) result.pin = WritePinRightClickClose(*pinRightClickClose);
    if (SUCCEEDED(result.pin) && requested != current) result.shortcut = applyShortcuts(requested);
    if (FAILED(result.pin) || result.shortcut.error != ShortcutError::None) {
        if (changePin && SUCCEEDED(result.pin)) result.pinRollback = WritePinRightClickClose(pinBefore);
        if (enabled && result.startup == S_OK) result.rollback = registration.Restore(before);
    }
    return result;
}

}  // namespace picolet
