#pragma once

#include <picolet/win32.h>

namespace picolet {

// 托盘一级菜单的贴图命令。编号供主窗口分发，和单张贴图自身的右键菜单命令分开。
enum PinTrayCommand : UINT { TrayExcludePins = 2450, TrayHidePins, TrayRestorePins };

// 按打开菜单时的贴图状态向 tray 末尾追加可用命令，不创建子菜单或分隔线。
// visible 表示至少一张贴图可见，restorable 表示有隐藏或启用了鼠标穿透的贴图。
// 两种状态可以同时成立。两者都为假时无需添加任何条目，原菜单保持不变。
// tray 由调用方持有。任一条目追加失败即返回 false，调用方应弃用本次未完成的菜单。
inline bool AppendPinCommands(HMENU tray, bool visible, bool restorable) noexcept {
    if (visible && (!AppendMenuW(tray, MF_STRING, TrayExcludePins, L"截图时排除贴图") ||
                    !AppendMenuW(tray, MF_STRING, TrayHidePins, L"隐藏所有贴图"))) return false;
    return !restorable || AppendMenuW(tray, MF_STRING, TrayRestorePins, L"恢复贴图并取消穿透");
}

}  // namespace picolet
