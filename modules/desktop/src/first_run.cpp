#include <picolet/desktop/shortcut_dialog.h>

#include <commctrl.h>

#include <cwchar>
#include <iterator>

namespace picolet {
namespace {

constexpr wchar_t kPreferences[] = L"Software\\Picolet\\Preferences\\v1";
constexpr wchar_t kGuideSeen[] = L"CaptureGuideSeen";
constexpr int kCapture = 1101;
constexpr int kSettings = 1102;

}  // namespace

bool ShouldShowGuide(bool autostart) noexcept {
    if (autostart) return false;
    DWORD seen = 0, size = sizeof(seen);
    const auto status = RegGetValueW(HKEY_CURRENT_USER, kPreferences, kGuideSeen, RRF_RT_REG_DWORD,
                                     nullptr, &seen, &size);
    return status != ERROR_SUCCESS || size != sizeof(seen) || seen != 1;
}

GuideAction ShowCaptureGuide(HWND owner, const ShortcutBindings& keys, ShortcutResult result, bool first) noexcept {
    const auto capture = keys[ShortcutIndex(Shortcut::Capture)];
    const auto copy = keys[ShortcutIndex(Shortcut::Copy)];
    wchar_t captureName[96]{}, copyName[96]{};
    FormatHotkey(capture, captureName);
    FormatHotkey(copy, copyName);

    // 主动取消绑定后，托盘仍然可用。不能把“没有注册”一律解释为其他应用抢占。
    wchar_t headline[160]{};
    const wchar_t* advice = L"右键单击托盘图标可打开设置，更换截图快捷键。";
    const bool failed = capture.key && result.error != ShortcutError::None;
    if (!capture.key) {
        std::swprintf(headline, std::size(headline), L"截图快捷键未设置");
        advice = L"可以继续使用托盘截图，也可以在设置中为“开始截图”指定按键。";
    } else if (failed) {
        std::swprintf(headline, std::size(headline), result.error == ShortcutError::Occupied
            ? L"截图快捷键 %ls 已被占用" : L"截图快捷键 %ls 注册失败", captureName);
        advice = L"请打开设置，更换“开始截图”的按键并保存。";
    } else {
        std::swprintf(headline, std::size(headline), L"按 %ls 开始截图", captureName);
        if (IsRiskyCaptureKey(capture))
            advice = L"这个单键在其他程序中也会触发截图，可能打断输入。建议在设置中改用组合键。";
        else if (capture == Hotkey{0, VK_F1})
            advice = L"如果常用 F1 查看帮助，可以右键单击托盘图标，在设置中更换快捷键。";
    }

    wchar_t content[384]{};
    std::swprintf(content, std::size(content),
        L"关闭引导后，左键单击系统托盘中的 Picolet 图标即可截图。图标可能在任务栏的隐藏图标区域。\n\n"
        L"拖动鼠标框选区域，%ls%ls%ls\n\n%ls",
        copy.key ? L"按 " : L"点击工具栏的复制按钮。", copy.key ? copyName : L"",
        copy.key ? L" 即可复制图片。" : L"", advice);
    constexpr TASKDIALOG_BUTTON buttons[]{{kCapture, L"立即截图"}, {kSettings, L"打开设置"}, {IDCANCEL, L"稍后"}};
    TASKDIALOGCONFIG dialog{};
    dialog.cbSize = sizeof(dialog);
    dialog.hwndParent = owner;
    dialog.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION;
    dialog.pszWindowTitle = L"Picolet · 截图指南";
    dialog.pszMainIcon = failed || IsRiskyCaptureKey(capture) ? TD_WARNING_ICON : TD_INFORMATION_ICON;
    dialog.pszMainInstruction = headline;
    dialog.pszContent = content;
    dialog.cButtons = static_cast<UINT>(std::size(buttons));
    dialog.pButtons = buttons;
    dialog.nDefaultButton = failed ? kSettings : kCapture;
    int selected = IDCANCEL;
    if (FAILED(TaskDialogIndirect(&dialog, &selected, nullptr, nullptr))) return GuideAction::Dismiss;

    // 引导标记使用独立值，不重新保存快捷键或其他偏好。写入失败也不阻断已选择的操作。
    if (first) {
        constexpr DWORD seen = 1;
        RegSetKeyValueW(HKEY_CURRENT_USER, kPreferences, kGuideSeen, REG_DWORD, &seen, sizeof(seen));
    }
    if (selected == kCapture) return GuideAction::Capture;
    if (selected == kSettings) return GuideAction::Settings;
    return GuideAction::Dismiss;
}

}  // namespace picolet
