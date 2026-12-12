#include <picolet/desktop/split_dialog.h>
#include <picolet/resources/resources.h>
#include "settings_layout.h"
#include "split_preview.h"
#include <commctrl.h>
#include <shobjidl.h>
#include <windowsx.h>
#include <algorithm>
#include <cwchar>
#include <limits>

namespace picolet {
namespace {
thread_local HWND planning = nullptr;
thread_local IFileOpenDialog* choosing = nullptr;

// 左侧概览只改变分界行，不对原图做缩放回写。右侧输入框按一开始计数的上一段末行显示，
// 数值正好等于从零开始的下一段首行，从而无需在 UI 与导出之间转换或多加一行。
struct SplitPanel {
    const Image& image;
    HWND dialog = nullptr;
    SettingsLayout layout{};
    std::vector<int> cuts{};
    int height = 1600, overlap = 0;
    bool avoid = true;
    std::size_t active = 0;
    int dragStart = 0, dragY = 0;

    HWND Control(int id) const noexcept { return GetDlgItem(dialog, id); }

    // 粘贴也必须逐字符检查，拒绝负值、后缀和超出 int 的数字。
    int Read(int id) const noexcept {
        const int count = GetWindowTextLengthW(Control(id));
        wchar_t text[12]{};
        if (count <= 0 || count > 10 || GetDlgItemTextW(dialog, id, text, 12) != static_cast<UINT>(count)) return -1;
        long long value = 0;
        for (int n = 0; n < count; ++n) {
            if (text[n] < L'0' || text[n] > L'9') return -1;
            value = value * 10 + text[n] - L'0';
        }
        return value > std::numeric_limits<int>::max() ? -1 : static_cast<int>(value);
    }

    void Refresh() const noexcept {
        wchar_t status[128]{};
        if (cuts.empty()) {
            SetDlgItemTextW(dialog, IDC_SPLIT_ROW, L"");
            std::swprintf(status, std::size(status), L"整图共 %d 行，将输出 1 张 PNG。调小目标高度可增加分段。", image.height());
        } else {
            SetDlgItemInt(dialog, IDC_SPLIT_ROW, cuts[active], FALSE);
            std::swprintf(status, std::size(status), L"第 %zu / %zu 条分割线，共 %zu 张 PNG。\n从第二段起向上重叠 %d 行。", active + 1, cuts.size(), cuts.size() + 1, overlap);
        }
        SetDlgItemTextW(dialog, IDC_SPLIT_STATUS, status);
        EnableWindow(Control(IDC_SPLIT_ROW), !cuts.empty());
        EnableWindow(Control(IDC_SPLIT_PREVIOUS), active > 0);
        EnableWindow(Control(IDC_SPLIT_NEXT), active + 1 < cuts.size());
        for (int id : {IDC_SPLIT_PREVIEW, IDC_SPLIT_DETAIL}) InvalidateRect(Control(id), nullptr, FALSE);
    }

    int Lower() const noexcept { return active ? cuts[active - 1] + 1 : 1; }
    int Upper() const noexcept { return (active + 1 < cuts.size() ? cuts[active + 1] : image.height()) - 1; }

    // 改动目标高度或自动避让策略时才自动重算。单独修改重叠行数保留所有手动分割线。
    bool Apply(bool reset) noexcept {
        const int next = Read(IDC_SPLIT_HEIGHT);
        const int extra = Read(IDC_SPLIT_OVERLAP);
        const bool autoCut = IsDlgButtonChecked(dialog, IDC_SPLIT_AVOID) == BST_CHECKED;
        const auto error = [&](int id, const wchar_t* hint) {
            SetDlgItemTextW(dialog, IDC_SPLIT_STATUS, hint);
            SetFocus(Control(id));
            SendMessageW(Control(id), EM_SETSEL, 0, -1);
            return false;
        };
        if (next <= 0) return error(IDC_SPLIT_HEIGHT, L"请输入大于零的目标高度。");
        if (extra < 0 || extra >= next || extra >= image.height())
            return error(IDC_SPLIT_OVERLAP, L"重叠行数不能为负，且须小于目标高度和图片高度。");
        if (reset || next != height || autoCut != avoid) {
            if (FAILED(SuggestCuts(image, next, autoCut, cuts)))
                return error(IDC_SPLIT_HEIGHT, L"无法计算分割线，请增大目标高度。");
            active = 0;
        } else if (!cuts.empty()) {
            const int row = Read(IDC_SPLIT_ROW);
            if (row < Lower() || row > Upper()) {
                wchar_t range[88]{};
                std::swprintf(range, std::size(range), L"分割线不能交叉，请输入 %d 到 %d 之间的行号。", Lower(), Upper());
                return error(IDC_SPLIT_ROW, range);
            }
            cuts[active] = row;
        }
        height = next;
        overlap = extra;
        avoid = autoCut;
        Refresh();
        return true;
    }

    // 捕获期间始终按概览中实际图像矩形换算行号。丢失捕获或按 Esc 只撤回当前拖动。
    static LRESULT CALLBACK Preview(HWND child, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR data) noexcept {
        auto& panel = *reinterpret_cast<SplitPanel*>(data);
        if (msg == WM_NCDESTROY) RemoveWindowSubclass(child, Preview, id);
        if (msg == WM_GETDLGCODE) return DLGC_WANTARROWS;
        if (msg == WM_SETFOCUS || msg == WM_KILLFOCUS) InvalidateRect(child, nullptr, FALSE);
        if (msg == WM_SETCURSOR) { SetCursor(LoadCursorW(nullptr, IDC_SIZENS)); return TRUE; }
        if (msg == WM_KEYDOWN && (wp == VK_UP || wp == VK_DOWN) && !panel.cuts.empty()) {
            if (panel.Apply(false) && !panel.cuts.empty()) {
                auto& row = panel.cuts[panel.active];
                row = std::clamp(row + (wp == VK_UP ? -1 : 1), panel.Lower(), panel.Upper());
                panel.Refresh();
            }
            return 0;
        }
        if (msg == WM_CAPTURECHANGED && panel.dragStart && !panel.cuts.empty()) {
            panel.cuts[panel.active] = std::exchange(panel.dragStart, 0);
            panel.Refresh();
        }
        if (msg == WM_LBUTTONDOWN || ((msg == WM_MOUSEMOVE || msg == WM_LBUTTONUP) && panel.dragStart)) {
            if (msg == WM_LBUTTONDOWN && !panel.Apply(false)) return 0;
            if (panel.cuts.empty()) return 0;
            RECT client{};
            GetClientRect(child, &client);
            const auto box = FitImage(panel.image, client);
            const auto h = box.bottom - box.top;
            if (h <= 0) return 0;
            const auto row = MulDiv(std::clamp(GET_Y_LPARAM(lp) - box.top, 0L, h), panel.image.height(), h);
            if (msg == WM_LBUTTONDOWN) {
                SetFocus(child);
                const auto it = std::ranges::min_element(panel.cuts, {}, [row](int v) { return std::abs(v - row); });
                panel.active = static_cast<std::size_t>(it - panel.cuts.begin());
                SetCapture(child);
                if (GetCapture() == child) {
                    panel.dragStart = *it;
                    panel.dragY = GET_Y_LPARAM(lp);
                }
            } else {
                // 只按拖动差值换算。单击只选中，避免概览中一个像素的取整误差移动上百行。
                const auto delta = MulDiv(std::clamp<LONG>(GET_Y_LPARAM(lp) - panel.dragY, -h, h), panel.image.height(), h);
                panel.cuts[panel.active] = static_cast<int>(std::clamp<long long>(
                    static_cast<long long>(panel.dragStart) + delta, panel.Lower(), panel.Upper()));
                if (msg == WM_LBUTTONUP) { panel.dragStart = 0; ReleaseCapture(); }
            }
            panel.Refresh();
            return 0;
        }
        return DefSubclassProc(child, msg, wp, lp);
    }

    static INT_PTR CALLBACK Proc(HWND dialog, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        if (msg == WM_INITDIALOG) {
            auto& panel = *reinterpret_cast<SplitPanel*>(lp);
            SetWindowLongPtrW(dialog, DWLP_USER, lp);
            planning = panel.dialog = dialog;
            SetDlgItemInt(dialog, IDC_SPLIT_HEIGHT, panel.height, FALSE);
            SetDlgItemInt(dialog, IDC_SPLIT_OVERLAP, 0, FALSE);
            CheckDlgButton(dialog, IDC_SPLIT_AVOID, BST_CHECKED);
            MONITORINFO info{};
            info.cbSize = sizeof(info);
            if (!GetMonitorInfoW(MonitorFromWindow(dialog, MONITOR_DEFAULTTONEAREST), &info) ||
                !panel.layout.Initialize(dialog, info.rcWork, true) ||
                !SetWindowSubclass(panel.Control(IDC_SPLIT_PREVIEW), Preview, 1, lp) || !panel.Apply(true))
                EndDialog(dialog, -1);
            return TRUE;
        }
        auto* self = reinterpret_cast<SplitPanel*>(GetWindowLongPtrW(dialog, DWLP_USER));
        if (!self) return FALSE;
        if (msg == WM_DESTROY) planning = nullptr;
        if (msg == WM_DPICHANGED && lp) { self->layout.Fit(*reinterpret_cast<RECT*>(lp), HIWORD(wp)); return TRUE; }
        if (msg == WM_DRAWITEM && (wp == IDC_SPLIT_PREVIEW || wp == IDC_SPLIT_DETAIL) && lp) {
            const auto& draw = *reinterpret_cast<DRAWITEMSTRUCT*>(lp);
            if (wp == IDC_SPLIT_PREVIEW)
                DrawSplitPreview(draw.hDC, draw.rcItem, self->image, self->cuts, self->active, self->overlap, GetFocus() == draw.hwndItem);
            else DrawSplitDetail(draw.hDC, draw.rcItem, self->image, self->cuts.empty() ? 0 : self->cuts[self->active]);
            return TRUE;
        }
        if (msg != WM_COMMAND || HIWORD(wp) != BN_CLICKED) return FALSE;
        switch (LOWORD(wp)) {
        case IDCANCEL:
            if (self->dragStart) ReleaseCapture();
            else EndDialog(dialog, IDCANCEL);
            return TRUE;
        case IDC_SPLIT_AVOID:
        case IDC_SPLIT_RESET: self->Apply(true); return TRUE;
        case IDC_SPLIT_PREVIOUS:
        case IDC_SPLIT_NEXT:
            if (self->Apply(false) && !self->cuts.empty()) {
                if (LOWORD(wp) == IDC_SPLIT_PREVIOUS && self->active) --self->active;
                if (LOWORD(wp) == IDC_SPLIT_NEXT && self->active + 1 < self->cuts.size()) ++self->active;
                self->Refresh();
            }
            return TRUE;
        case IDOK: if (self->Apply(false)) EndDialog(dialog, IDOK); return TRUE;
        }
        return FALSE;
    }
};
}  // namespace

HRESULT PlanSplit(HINSTANCE instance, HWND owner, const Image& image, std::vector<int>& cuts, int& overlap) noexcept {
    if (image.empty() || planning) return E_INVALIDARG;
    SplitPanel panel{image};
    const auto result = DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_SPLIT), owner, SplitPanel::Proc,
                                        reinterpret_cast<LPARAM>(&panel));
    if (result != IDOK) return result == -1 ? E_FAIL : S_FALSE;
    cuts.swap(panel.cuts);
    overlap = panel.overlap;
    return S_OK;
}

HRESULT ChooseOutputDirectory(HWND owner, const wchar_t* title, std::wstring& directory) noexcept {
    ComPtr<IFileOpenDialog> dialog;
    HRESULT status = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.put()));
    if (FAILED(status)) return status;
    FILEOPENDIALOGOPTIONS flags{};
    if (FAILED(status = dialog->GetOptions(&flags)) || FAILED(status = dialog->SetTitle(title)) ||
        FAILED(status = dialog->SetOptions(flags | FOS_FORCEFILESYSTEM | FOS_PICKFOLDERS | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR)))
        return status;
    choosing = dialog.get();
    status = dialog->Show(owner);
    choosing = nullptr;
    if (status == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return S_FALSE;
    if (FAILED(status)) return status;
    ComPtr<IShellItem> item;
    if (FAILED(status = dialog->GetResult(item.put()))) return status;
    wchar_t* path = nullptr;
    if (FAILED(status = item->GetDisplayName(SIGDN_FILESYSPATH, &path))) return status;
    const UniqueHandle<PWSTR, CoTaskMemFree> guard(path);
    try { directory = path; return S_OK; }
    catch (...) { return E_OUTOFMEMORY; }
}

void CancelSplitDialogs() noexcept {
    if (planning) EndDialog(planning, IDCANCEL);
    if (choosing) choosing->Close(HRESULT_FROM_WIN32(ERROR_CANCELLED));
}

}  // namespace picolet
