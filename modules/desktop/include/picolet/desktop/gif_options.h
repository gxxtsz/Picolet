#pragma once

#include <picolet/desktop/preferences.h>
#include <picolet/win32.h>

namespace picolet {

// 一次录制启动时的快照。countdown 以秒计，scale 指宽高分别缩放到的百分比。
// preview 仅决定无标注时的默认行为。存在标注或固定遮挡的录制始终先检查再输出。
struct GifOptions {
    unsigned countdown = 0;
    unsigned scale = 100;
    bool cursor = true;
    bool preview = false;

    // 拒绝不支持的值，避免损坏的配置意外扩大输出或产生无限倒计时。
    constexpr bool valid() const noexcept {
        return (countdown == 0 || countdown == 3 || countdown == 5) &&
               (scale == 100 || scale == 75 || scale == 50);
    }
};

// 低八位记录秒数，其次八位记录缩放比例，位 16、17 分别记录指针、预览。
// 选项放在同一值中，任意字段损坏都恢复为原始录制方式，不改写用户数据。
inline GifOptions ReadGifOptions() noexcept {
    const DWORD raw = ReadPreference(L"GifOptions", 0);
    const GifOptions options{raw & 255U, (raw >> 8) & 255U, (raw & 65536U) != 0, (raw & 131072U) != 0};
    return !(raw >> 18) && options.valid() ? options : GifOptions{};
}

// 菜单命令连续排列以便使用原生单选标记。分组间的分隔线不占用命令编号。
enum GifCommand : UINT { GifNow = 2300, GifThree, GifFive, GifFull, GifMedium, GifHalf, GifCursor, GifPreviewFirst };

// 将录制设置子菜单交给父菜单管理，显示下次开始录制使用的配置。创建失败自动释放本次资源。
inline bool AppendGifOptions(HMENU parent, const GifOptions& options) noexcept {
    MenuHandle menu(CreatePopupMenu());
    if (!menu) return false;
    const auto add = [&](UINT id, const wchar_t* label, bool checked = false) {
        return AppendMenuW(menu.get(), MF_STRING | (checked ? MF_CHECKED : 0), id, label);
    };
    if (!add(GifNow, L"立即开始") || !add(GifThree, L"倒计时 3 秒") || !add(GifFive, L"倒计时 5 秒") ||
        !AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr) ||
        !add(GifFull, L"原始尺寸 100%") || !add(GifMedium, L"缩放到 75%") || !add(GifHalf, L"缩放到 50%") ||
        !AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr) ||
        !add(GifCursor, L"录入鼠标指针", options.cursor) || !add(GifPreviewFirst, L"停止后总是预览", options.preview))
        return false;
    CheckMenuRadioItem(menu.get(), GifNow, GifFive,
                       options.countdown == 5 ? GifFive : options.countdown == 3 ? GifThree : GifNow, MF_BYCOMMAND);
    CheckMenuRadioItem(menu.get(), GifFull, GifHalf,
                       options.scale == 50 ? GifHalf : options.scale == 75 ? GifMedium : GifFull, MF_BYCOMMAND);
    if (!AppendMenuW(parent, MF_POPUP, reinterpret_cast<UINT_PTR>(menu.get()), L"GIF 录制设置")) return false;
    menu.release();
    return true;
}

// command 为刚刚选中的子菜单命令。只更改一个选项，下次录制时生效；非法命令不写注册表。
inline HRESULT ApplyGifOption(UINT command) noexcept {
    auto options = ReadGifOptions();
    switch (command) {
    case GifNow: options.countdown = 0; break;
    case GifThree: options.countdown = 3; break;
    case GifFive: options.countdown = 5; break;
    case GifFull: options.scale = 100; break;
    case GifMedium: options.scale = 75; break;
    case GifHalf: options.scale = 50; break;
    case GifCursor: options.cursor = !options.cursor; break;
    case GifPreviewFirst: options.preview = !options.preview; break;
    default: return E_INVALIDARG;
    }
    return WritePreference(L"GifOptions", options.countdown | (options.scale << 8) |
                           (options.cursor ? 65536U : 0U) | (options.preview ? 131072U : 0U));
}

}  // namespace picolet
