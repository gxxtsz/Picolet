#pragma once

#include <windows.h>

namespace picolet {

// 新增偏好统一保存在当前用户的独立版本子键，读写时不接触旧版快捷键、启动项或其他值。
// 名称必须是编译期确定的值名。读取缺失、被拒绝或类型错误时只返回调用方给出的默认值。
inline constexpr wchar_t kUserPreferencePath[] = L"Software\\Picolet\\Preferences\\v1";
inline DWORD ReadPreference(const wchar_t* name, DWORD fallback) noexcept {
    DWORD value = 0, size = sizeof(value);
    return RegGetValueW(HKEY_CURRENT_USER, kUserPreferencePath, name, RRF_RT_REG_DWORD,
                        nullptr, &value, &size) == ERROR_SUCCESS && size == sizeof(value) ? value : fallback;
}

// 一次提交一个完整的 DWORD。调用者负责先校验取值，再根据返回值更新界面，失败保留旧配置。
inline HRESULT WritePreference(const wchar_t* name, DWORD value) noexcept {
    return HRESULT_FROM_WIN32(RegSetKeyValueW(HKEY_CURRENT_USER, kUserPreferencePath, name,
                                               REG_DWORD, &value, sizeof(value)));
}

}  // namespace picolet
