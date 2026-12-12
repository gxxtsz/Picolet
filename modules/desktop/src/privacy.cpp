#include <picolet/desktop/privacy.h>
#include <picolet/resources/resources.h>
#include "settings_layout.h"
#include <cwchar>

namespace picolet {
namespace {
thread_local HWND activePrivacy = nullptr;

// 对小文件保留精确字节数，避免小于 5 KiB 的文件被误报为零占用。
void FormatUsage(wchar_t (&text)[48], std::uint64_t bytes) noexcept {
    if (bytes < 1024) std::swprintf(text, std::size(text), L"%llu 字节", static_cast<unsigned long long>(bytes));
    else if (bytes < 1048576) std::swprintf(text, std::size(text), L"%.2f KiB", static_cast<double>(bytes) / 1024.);
    else std::swprintf(text, std::size(text), L"%.2f MiB", static_cast<double>(bytes) / 1048576.);
}

// 对话框不参与清理和输出，选择后先退出系统模态循环，由控制窗口处理锁屏和所有权变化。
struct PrivacyPanel {
    bool enabled;
    std::size_t bytes;
    std::span<const PrivacyRow> rows;
    const GifStorage& gif;
    bool available;
    PrivacyChoice choice{};
    SettingsLayout layout{};

    // 列表与原始下标保持一一对应，插入失败时停止显示，避免用户误选其他图片。
    bool Fill(HWND dialog) noexcept {
        wchar_t text[180]{}, usage[48]{};
        FormatUsage(usage, bytes);
        CheckDlgButton(dialog, IDC_HISTORY_TOGGLE, enabled ? BST_CHECKED : BST_UNCHECKED);
        if (enabled) std::swprintf(text, std::size(text), L"已保留 %zu 张，共 %ls。仅保存最终画面，最新截图在最前。",
                                   rows.size(), usage);
        SetDlgItemTextW(dialog, IDC_HISTORY_STATUS, enabled ? text : L"默认关闭。开启后仅记录接下来成功复制、保存或贴到桌面的图片。");
        const HWND list = GetDlgItem(dialog, IDC_HISTORY_LIST);
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const auto image = rows[i].image.lock();
            if (!image) return false;
            const auto& time = rows[i].time;
            std::swprintf(text, std::size(text), L"%02d:%02d:%02d    %d × %d",
                          time.wHour, time.wMinute, time.wSecond, image->width(), image->height());
            if (SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text)) != static_cast<LRESULT>(i)) return false;
        }
        for (const int id : {IDC_HISTORY_COPY, IDC_HISTORY_SAVE, IDC_HISTORY_PIN, IDC_HISTORY_LIST, IDC_HISTORY_CLEAR})
            EnableWindow(GetDlgItem(dialog, id), !rows.empty());
        if (!rows.empty()) SendMessageW(list, LB_SETCURSEL, 0, 0);
        FormatUsage(usage, gif.bytes);
        if (available) std::swprintf(text, std::size(text), L"%zu 个文件，共 %ls", gif.count, usage);
        SetDlgItemTextW(dialog, IDC_GIF_USAGE, available ? text : L"无法读取临时目录，已暂停清理。");
        EnableWindow(GetDlgItem(dialog, IDC_GIF_CLEAR), available && gif.count > 0);
        MONITORINFO info{};
        info.cbSize = sizeof(info);
        return GetMonitorInfoW(MonitorFromWindow(dialog, MONITOR_DEFAULTTONEAREST), &info) &&
               layout.Initialize(dialog, info.rcWork, true);
    }

    std::size_t Index(HWND dialog) const noexcept {
        return static_cast<std::size_t>(SendDlgItemMessageW(dialog, IDC_HISTORY_LIST, LB_GETCURSEL, 0, 0));
    }

    // 直接按预览尺寸从合成图取样，避免为几万行的图分配第二张大图，或超过 GDI 拉伸高度限制。
    void Preview(HWND dialog, const DRAWITEMSTRUCT& draw) const noexcept {
        RECT box = draw.rcItem;
        FillRect(draw.hDC, &box, GetSysColorBrush(COLOR_WINDOW));
        const auto index = Index(dialog);
        auto image = index < rows.size() ? rows[index].image.lock() : nullptr;
        if (image) {
            const auto dest = FitImage(*image, box);
            Image sample;
            if (SUCCEEDED(sample.Resize(dest.right - dest.left, dest.bottom - dest.top))) {
                for (int y = 0; y < sample.height(); ++y) {
                    const auto sy = static_cast<std::size_t>(y) * image->height() / sample.height();
                    for (int x = 0; x < sample.width(); ++x) {
                        const auto sx = static_cast<std::size_t>(x) * image->width() / sample.width();
                        sample.pixels()[static_cast<std::size_t>(y) * sample.width() + x] =
                            image->pixels()[sy * image->width() + sx];
                    }
                }
                if (DrawImage(draw.hDC, sample, dest)) return;
            }
        }
        SetBkMode(draw.hDC, TRANSPARENT);
        SetTextColor(draw.hDC, GetSysColor(COLOR_WINDOWTEXT));
        DrawTextW(draw.hDC, image ? L"无法生成预览" : enabled ? L"暂无截图" : L"历史已关闭",
                  -1, &box, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    static INT_PTR CALLBACK Proc(HWND dialog, UINT message, WPARAM wp, LPARAM lp) noexcept {
        if (message == WM_INITDIALOG) {
            activePrivacy = dialog;
            SetWindowLongPtrW(dialog, DWLP_USER, lp);
            if (!reinterpret_cast<PrivacyPanel*>(lp)->Fill(dialog)) EndDialog(dialog, -1);
            return TRUE;
        }
        auto* self = reinterpret_cast<PrivacyPanel*>(GetWindowLongPtrW(dialog, DWLP_USER));
        if (!self) return FALSE;
        switch (message) {
        case WM_DESTROY:
            activePrivacy = nullptr;
            return FALSE;
        case WM_DPICHANGED:
            if (lp) self->layout.Fit(*reinterpret_cast<const RECT*>(lp), HIWORD(wp));
            return TRUE;
        case WM_DRAWITEM:
            if (wp != IDC_HISTORY_PREVIEW || !lp) return FALSE;
            self->Preview(dialog, *reinterpret_cast<const DRAWITEMSTRUCT*>(lp));
            return TRUE;
        case WM_COMMAND: {
            if (LOWORD(wp) == IDC_HISTORY_LIST && HIWORD(wp) == LBN_SELCHANGE) {
                InvalidateRect(GetDlgItem(dialog, IDC_HISTORY_PREVIEW), nullptr, FALSE);
                return TRUE;
            }
            if (HIWORD(wp) != BN_CLICKED) return FALSE;
            PrivacyAction action{};
            switch (LOWORD(wp)) {
            case IDC_HISTORY_TOGGLE: action = PrivacyAction::Toggle; break;
            case IDC_HISTORY_CLEAR: action = PrivacyAction::Clear; break;
            case IDC_HISTORY_COPY: action = PrivacyAction::Copy; break;
            case IDC_HISTORY_SAVE: action = PrivacyAction::Save; break;
            case IDC_HISTORY_PIN: action = PrivacyAction::Pin; break;
            case IDC_GIF_CLEAR: action = PrivacyAction::ClearGif; break;
            case IDCANCEL: case IDOK: break;
            default: return FALSE;
            }
            if (action != PrivacyAction::Close && !IsWindowEnabled(GetDlgItem(dialog, LOWORD(wp)))) return TRUE;
            self->choice = {action, self->Index(dialog)};
            EndDialog(dialog, IDOK);
            return TRUE;
        }
        }
        return FALSE;
    }
};
}  // namespace

PrivacyChoice ShowPrivacyDialog(HINSTANCE instance, HWND owner, bool enabled, std::size_t bytes,
                                std::span<const PrivacyRow> rows, const GifStorage& gif, bool available) noexcept {
    if (activePrivacy) return {};
    PrivacyPanel panel{enabled, bytes, rows, gif, available};
    return DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_PRIVACY), owner, PrivacyPanel::Proc,
                           reinterpret_cast<LPARAM>(&panel)) == IDOK ? panel.choice : PrivacyChoice{};
}

void ClosePrivacyDialog() noexcept {
    if (activePrivacy) EndDialog(activePrivacy, IDCANCEL);
}

}  // namespace picolet
