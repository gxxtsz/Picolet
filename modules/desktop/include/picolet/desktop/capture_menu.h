#pragma once

#include <picolet/win32.h>

#include <cwchar>
#include <iterator>

namespace picolet {

// 托盘截图方式子菜单回传的命令，由应用协调倒计时、冻结新画面及打开快速保存设置。
enum CaptureTrayCommand : UINT { TrayDelayThree = 2550, TrayDelayFive, TrayRepeatArea, TrayQuickOptions };

// 将“截图方式”附加到调用方的 tray。lastArea 为上次成功输出时的桌面物理坐标，
// 空范围时禁用重复命令。仅在全部构建成功后转移子菜单所有权，失败不影响原菜单。
inline bool AppendCaptureModes(HMENU tray, RECT lastArea) noexcept {
    MenuHandle modes(CreatePopupMenu());
    const bool valid = !IsRectEmpty(&lastArea);
    wchar_t repeat[80]{};
    if (valid) std::swprintf(repeat, std::size(repeat), L"重复上次区域\t%ld × %ld",
                             lastArea.right - lastArea.left, lastArea.bottom - lastArea.top);
    if (!modes || !AppendMenuW(modes.get(), MF_STRING, TrayDelayThree, L"3 秒后截图") ||
        !AppendMenuW(modes.get(), MF_STRING, TrayDelayFive, L"5 秒后截图") ||
        !AppendMenuW(modes.get(), MF_STRING | (valid ? MF_ENABLED : MF_GRAYED), TrayRepeatArea,
                     valid ? repeat : L"重复上次区域（暂无记录）") ||
        !AppendMenuW(modes.get(), MF_SEPARATOR, 0, nullptr) ||
        !AppendMenuW(modes.get(), MF_STRING, TrayQuickOptions, L"快速保存设置…") ||
        !AppendMenuW(tray, MF_POPUP, reinterpret_cast<UINT_PTR>(modes.get()), L"截图方式")) return false;
    modes.release();
    return true;
}

}  // namespace picolet
