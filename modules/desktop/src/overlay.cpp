#include <picolet/desktop/overlay.h>
#include <picolet/desktop/preferences.h>
#include "precision.h"
#include "magnifier.h"
#include "size_dialog.h"

#include <commctrl.h>
#include <shellscalingapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cwchar>
#include <vector>

namespace picolet {
namespace {

constexpr wchar_t kOverlayClass[] = L"Picolet.SelectionOverlay";
constexpr int kTextLimit = 2048;
constexpr COLORREF kAccent = RGB(62, 230, 193);
constexpr COLORREF kGripBorder = RGB(20, 29, 43);

void Fill(HDC dc, const RECT& rect, COLORREF color) noexcept {
    SetDCBrushColor(dc, color);
    FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}

void Border(HDC dc, const RECT& rect, COLORREF color) noexcept {
    SetDCBrushColor(dc, color);
    FrameRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}

// 注册表使用固定工具名，不依赖枚举的排列。选择、马赛克和已合成的像素均无可调参数。
const wchar_t* StyleKey(EditTool tool) noexcept {
    switch (tool) {
    case EditTool::Rectangle: return L"Style.Rectangle";
    case EditTool::Ellipse: return L"Style.Ellipse";
    case EditTool::Line: return L"Style.Line";
    case EditTool::Arrow: return L"Style.Arrow";
    case EditTool::Pen: return L"Style.Pen";
    case EditTool::Text: return L"Style.Text";
    case EditTool::Number: return L"Style.Number";
    case EditTool::Highlighter: return L"Style.Highlighter";
    case EditTool::Redact: return L"Style.Redact";
    default: return nullptr;
    }
}

bool SamePoint(POINT a, POINT b) noexcept { return a.x == b.x && a.y == b.y; }

// radius 是点击热点到十字外端的距离，以物理像素计。白线与黑边各宽一像素，交点与热点重合。
// 掩码每行按 16 位对齐，从高位开始写入。底图在未写入处透出，位图中心是实际点击热点。
// 返回的新光标由调用方负责销毁；位图分配或光标创建失败时返回空句柄。
HCURSOR CreateCaptureCursor(int radius) noexcept {
    const int span = 2 * radius + 1;
    const int size = std::max(32, ((span + 15) / 16) * 16);
    const int center = size / 2;
    const int stride = size / 8;
    const auto bytes = static_cast<std::size_t>(size) * stride;
    std::vector<BYTE> andMask, xorMask;
    try {
        andMask.assign(bytes, 0xff);
        xorMask.resize(bytes);
    } catch (...) {
        return nullptr;
    }
    for (int y = center - radius; y <= center + radius; ++y) {
        for (int x = center - radius; x <= center + radius; ++x) {
            const int dx = std::abs(x - center);
            const int dy = std::abs(y - center);
            const int along = std::max(dx, dy);
            const int across = std::min(dx, dy);
            if (across > 1) continue;
            const auto index = static_cast<std::size_t>(y) * stride + x / 8;
            const auto bit = static_cast<BYTE>(0x80 >> (x % 8));
            andMask[index] &= static_cast<BYTE>(~bit);
            if (across == 0 && along < radius) xorMask[index] |= bit;
        }
    }
    return CreateCursor(nullptr, center, center, size, size, andMask.data(), xorMask.data());
}

// 读取指定显示器的界面 DPI。遮罩跨屏时，窗口 DPI 只用作查询失败的回退值。
UINT ScreenDpi(HMONITOR monitor, HWND window) noexcept {
    UINT x = 0, y = 0;
    if (FAILED(GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &x, &y)) || !x) x = GetDpiForWindow(window);
    return x ? x : USER_DEFAULT_SCREEN_DPI;
}

}  // namespace

bool SelectionOverlay::Register(HINSTANCE instance, HICON icon) noexcept {
    WNDCLASSEXW definition{};
    definition.cbSize = sizeof(definition);
    definition.style = CS_DBLCLKS;
    definition.lpfnWndProc = WindowProc;
    definition.hInstance = instance;
    definition.hIcon = icon;
    definition.hCursor = LoadCursorW(nullptr, IDC_CROSS);
    definition.lpszClassName = kOverlayClass;
    return RegisterClassExW(&definition) != 0;
}

HRESULT SelectionOverlay::Open(HINSTANCE instance, HWND owner, const DesktopFrame& frame, POINT anchor,
                               const ShortcutBindings& shortcuts, bool snapWindow) noexcept {
    const auto& image = frame.image;
    const HRESULT allocated = dark_.Resize(image.width(), image.height());
    if (FAILED(allocated)) return allocated;
    // 遮罩显示冻帧的暗色副本，选区显示未缩放的原图和标注合成块。
    std::ranges::transform(image.pixels(), dark_.pixels().begin(), [](std::uint32_t pixel) {
        return 0xff000000u | ((pixel >> 1) & 0x007f7f7fu);
    });
    frame_ = &frame;
    editorMode_ = suspended_ = false;
    owner_ = owner;
    shortcuts_ = shortcuts;
    anchor_ = anchor;
    snapWindow_ = snapWindow;
    hoverWindow_ = clickWindow_ = lastArea_ = {};
    selection_ = {};
    tool_ = EditTool::Select;
    drag_ = Drag::None;
    status_ = nullptr;
    activated_ = invalidated_ = pending_ = busy_ = closing_ = composingText_ = paletteOpen_ = false;
    if (!crosshair_) crosshair_.reset(CreateCaptureCursor(9));

    const auto& bounds = frame.bounds;
    const HWND window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kOverlayClass, L"Picolet 截图",
                                        WS_POPUP | WS_CLIPCHILDREN, bounds.left, bounds.top,
                                        image.width(), image.height(), owner, nullptr, instance, this);
    if (!window || !toolbar_.Create(window, instance, shortcuts)) {
        const HRESULT error = LastErrorResult();
        Close();
        return error;
    }
    LayoutPanel();
    if (!SetWindowPos(window_, HWND_TOPMOST, 0, 0, 0, 0, SWP_SHOWWINDOW | SWP_NOMOVE | SWP_NOSIZE)) {
        const HRESULT error = LastErrorResult();
        Close();
        return error;
    }
    SetForegroundWindow(window_);
    HoverWindow(anchor);
    UpdateWindow(window_);
    RefreshCursor();
    return S_OK;
}

void SelectionOverlay::Cancel() noexcept {
    if (!window_ || closing_) return;
    invalidated_ = true;
    if (!busy_) PostAction(OverlayAction::Cancel);
}

void SelectionOverlay::CancelCurrent() noexcept {
    if (busy_ || pending_ || closing_) return;
    if (drag_ != Drag::None) { AbortDrag(); return; }
    if (magnifier_ && !textEdit_ && !cropping_) { PressButton(ToolbarButton::Magnifier); return; }
    if (paletteOpen_) { paletteOpen_ = false; LayoutPanel(); return; }
    if (textEdit_) { if (!composingText_) FinishText(false); return; }
    if (toolbarHidden_) { toolbarHidden_ = false; LayoutPanel(); return; }
    if (cropping_) { EndCrop(false); return; }
    if (selectedId_) {
        selectedId_ = 0;
        Status(nullptr);
        RepaintSelection(selection_, false);
        return;
    }
    if (!IsRectEmpty(&beforeReselect_)) {
        RepaintSelection(std::exchange(hoverWindow_, RECT{}), false);
        selection_ = std::exchange(beforeReselect_, RECT{});
        Status(L"已恢复原选区");
        RepaintSelection(selection_);
        RefreshCursor();
        return;
    }
    if (editorMode_) {
        busy_ = true;
        const int answer = MessageBoxW(window_, L"放弃这张图片和所有编辑？放弃后无法恢复。",
                                       L"Picolet · 关闭编辑", MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING);
        busy_ = false;
        if (answer != IDYES && !invalidated_) return;
    }
    Cancel();
}

void SelectionOverlay::CommitReselection() noexcept {
    if (IsRectEmpty(&beforeReselect_) || IsRectEmpty(&selection_)) return;
    const auto before = std::exchange(beforeReselect_, RECT{});
    if (FAILED(history_.Reselect(before, selection_))) {
        const auto failed = selection_;
        selection_ = before;
        RepaintSelection(failed);
        status_ = L"无法重选，已保留原选区";
    } else status_ = L"已重选，可撤销";
}

void SelectionOverlay::Close() noexcept {
    beforeReselect_ = {};
    toolbarHidden_ = menuActive_ = false;
    closing_ = true;
    magnifier_ = false;
    lens_ = {};
    colorCopy_ = nullptr;
    drag_ = Drag::None;
    toolbar_.Close();
    if (window_) {
        if (GetCapture() == window_) ReleaseCapture();
        DestroyWindow(window_);
    }
    // 在鼠标仍停在原处时，先撤下可能还在显示的框选光标，再销毁它的句柄。
    if (selectionCursor_ && GetCursor() == selectionCursor_.get()) SetCursor(LoadCursorW(nullptr, IDC_ARROW));
    selectionCursor_.reset();
    selectionCursorMonitor_ = nullptr;
    selectionCursorDpi_ = 0;
    textEdit_ = nullptr;
    textFont_.reset();
    frame_ = nullptr;
    dark_ = {};
    history_.Clear();
    selectedId_ = 0;
    objectPreview_.clear();
    draft_ = {};
    fitButton_ = actualButton_ = splitButton_ = nullptr;
    cropButton_ = applyCropButton_ = cancelCropButton_ = resetCropButton_ = cropSizeLabel_ = nullptr;
    cropping_ = false;
    cropPreview_ = cropDragStart_ = {};
    overviewImage_ = {};
    editorFont_.reset();
    editorFontDpi_ = 0;
    suspended_ = false;
    paintBuffer_.Reset();
}

void SelectionOverlay::Suspend() noexcept {
    suspended_ = true;
    HideLens();
    if (drag_ != Drag::None) AbortDrag();
    pending_ = false;
    toolbar_.Hide();
    ShowWindow(window_, SW_HIDE);
}

void SelectionOverlay::Resume(const wchar_t* status) noexcept {
    suspended_ = false;
    pending_ = busy_ = false;
    ShowWindow(window_, SW_SHOW);
    Retry(status);
    if (textEdit_) SetFocus(textEdit_);
    InvalidateRect(window_, nullptr, FALSE);
}

HRESULT SelectionOverlay::CaptureSeed(Image& result) const noexcept {
    return frame_ ? CropImage(*frame_, selection_, result) : E_UNEXPECTED;
}

HRESULT SelectionOverlay::MapHistory(const SeedPlacement& placement, const DesktopFrame& target,
                                      AnnotationHistory& result) const noexcept {
    return frame_ ? history_.MapToLongImage(*frame_, selection_, placement, target, result) : E_UNEXPECTED;
}

void SelectionOverlay::BeginOutput() noexcept {
    HideLens();
    busy_ = true;
    paletteOpen_ = false;
    toolbar_.Hide();
}

void SelectionOverlay::Retry(const wchar_t* status) noexcept {
    busy_ = pending_ = false;
    if (status) toolbarHidden_ = false;
    status_ = status;
    LayoutPanel();
    SetForegroundWindow(window_);
    SetFocus(window_);
}

HRESULT SelectionOverlay::Render(Image& result) const noexcept {
    return frame_ ? history_.Render(*frame_, selection_, result) : E_UNEXPECTED;
}

bool SelectionOverlay::HandleKey(const MSG& message) noexcept {
    if (!window_ || (message.hwnd != window_ && !IsChild(window_, message.hwnd)) ||
        message.hwnd == textEdit_ || busy_ || pending_)
        return false;
    const bool down = message.message == WM_KEYDOWN || message.message == WM_SYSKEYDOWN;
    const bool snapshotUp = (message.message == WM_KEYUP || message.message == WM_SYSKEYUP) && message.wParam == VK_SNAPSHOT;
    if (!down && !snapshotUp) return false;
    if (down && message.wParam == VK_SNAPSHOT) return false;
    const auto mods = CurrentModifiers();
    const bool repeat = down && (HIWORD(message.lParam) & KF_REPEAT);
    if (down && !mods && toolbar_.IsSlider(message.hwnd)) {
        switch (message.wParam) {
        case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN:
        case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT:
            return false;
        }
    }
    if (!textEdit_) {
        if (const auto shortcut = MatchLocalShortcut(shortcuts_, {mods, static_cast<UINT>(message.wParam)})) {
            if (!repeat && (drag_ == Drag::None || *shortcut == Shortcut::Cancel)) Command(*shortcut);
            return true;
        }
        if (down && !cropping_ && drag_ == Drag::None &&
            CanUseToolbarHotkey(shortcuts_, {mods, static_cast<UINT>(message.wParam)})) {
            if (Hotkey{mods, static_cast<UINT>(message.wParam)} == kQuickSaveHotkey) {
                if (!repeat) PostAction(OverlayAction::QuickSave);
                return true;
            }
            if (Hotkey{mods, static_cast<UINT>(message.wParam)} == kMagnifierHotkey) {
                if (!repeat) PressButton(ToolbarButton::Magnifier);
                return true;
            }
            if (magnifier_ && !(mods & ~MOD_SHIFT) && message.wParam == 'C') {
                if (repeat) return true;
                if (IsRectEmpty(&lens_)) { Status(L"请将鼠标移到图像上取色。"); return true; }
                const bool rgb = (mods & MOD_SHIFT) != 0;
                const auto value = PixelColorText(history_.PixelAt(*frame_, samplePixel_), rgb);
                const auto copied = (colorCopy_ ? colorCopy_ : CopyColorText)(window_, value.data());
                Status(copied != S_OK ? L"无法写入剪贴板，请按原键重试。" :
                       rgb ? L"已复制 RGB 色值" : L"已复制 HEX 色值");
                return true;
            }
        }
        if (down && !editorMode_ && drag_ == Drag::None) {
            const Hotkey key{mods, static_cast<UINT>(message.wParam)};
            if ((key == kExactSizeHotkey || key == kReuseAreaHotkey) && CanUseToolbarHotkey(shortcuts_, key)) {
                if (!repeat) PressButton(key == kExactSizeHotkey ? ToolbarButton::ExactSize : ToolbarButton::ReuseArea);
                return true;
            }
            if (message.hwnd == window_ && !(mods & ~(MOD_CONTROL | MOD_SHIFT)) &&
                key.key >= VK_LEFT && key.key <= VK_DOWN && !IsRectEmpty(&selection_)) {
                NudgeSelection(key.key, (mods & MOD_CONTROL) != 0, (mods & MOD_SHIFT) != 0);
                return true;
            }
        }
        if (down && selectedId_ && !mods && !cropping_ && drag_ == Drag::None && message.hwnd == window_) {
            switch (message.wParam) {
            case VK_DELETE: if (!repeat) RemoveObject(); return true;
            case VK_HOME: if (!repeat) ReorderObject(true); return true;
            case VK_END: if (!repeat) ReorderObject(false); return true;
            case VK_RETURN:
                if (const auto* item = history_.Find(selectedId_); item && item->tool == EditTool::Text) {
                    if (!repeat) BeginText(item->first, item);
                    return true;
                }
                break;
            }
        }
        if (down && Hotkey{mods, static_cast<UINT>(message.wParam)} == kSaveAndCopyHotkey &&
            CanUseSaveAndCopyHotkey(shortcuts_)) {
            if (!repeat && drag_ == Drag::None) PostAction(OverlayAction::SaveAndCopy);
            return true;
        }
    } else if (down && ((message.wParam == VK_ESCAPE && !mods) ||
                        (message.wParam == VK_RETURN && mods == MOD_CONTROL))) {
        if (!repeat && !composingText_) FinishText(message.wParam == VK_RETURN);
        return true;
    }
    // 可配置快捷键优先。隐藏时保留画布输入，避免把 Tab 焦点留在不可见的子控件。
    if (down && message.wParam == VK_F4 && !mods && !textEdit_ && !cropping_ && drag_ == Drag::None) {
        if (!repeat) {
            toolbarHidden_ = !toolbarHidden_;
            paletteOpen_ = false;
            SetFocus(window_);
            LayoutPanel();
            RefreshCursor();
        }
        return true;
    }
    // F10 在截图期间直接打开“更多”。复用原生按钮消息，保留当前菜单启用条件和消失后的焦点。
    if (down && !textEdit_ && !cropping_ && !toolbarHidden_ && drag_ == Drag::None &&
        Hotkey{mods, static_cast<UINT>(message.wParam)} == kMoreHotkey && CanUseToolbarHotkey(shortcuts_, kMoreHotkey)) {
        const HWND more = toolbar_.MoreButton();
        if (!repeat && IsWindowVisible(more) && IsWindowEnabled(more)) {
            const auto previous = SetFocus(more);
            SendMessageW(more, BM_CLICK, 0, 0);
            // 菜单取消后回到画布或原按钮，避免方向键改为切换工具。保留主动打开的输入框焦点。
            if (GetFocus() == more && IsWindowVisible(previous) && IsWindowEnabled(previous)) SetFocus(previous);
        }
        return true;
    }
    // 仅在工具栏按钮获焦时接管左右键。参数滑块、画布微调和长图滚动仍沿用各自的按键。
    const bool arrow = !mods && toolbar_.IsButton(message.hwnd) &&
                       (message.wParam == VK_LEFT || message.wParam == VK_RIGHT);
    if (down && (arrow || (message.wParam == VK_TAB && !(mods & ~MOD_SHIFT))) && drag_ == Drag::None) {
        const HWND current = message.hwnd == window_ ? nullptr : message.hwnd;
        const bool reverse = arrow ? message.wParam == VK_LEFT : (mods & MOD_SHIFT) != 0;
        if (const HWND next = GetNextDlgTabItem(window_, current, reverse)) {
            SendMessageW(window_, WM_CHANGEUISTATE, MAKEWPARAM(UIS_CLEAR, UISF_HIDEFOCUS), 0);
            SetFocus(next);
        }
        return true;
    }
    if (down && message.wParam == VK_RETURN && !mods && (toolbar_.IsButton(message.hwnd) || IsEditorButton(message.hwnd))) {
        if (!repeat && message.hwnd == GetFocus() && IsWindowVisible(message.hwnd) && IsWindowEnabled(message.hwnd))
            SendMessageW(message.hwnd, BM_CLICK, 0, 0);
        return true;
    }
    if (editorMode_ && down && !mods && message.hwnd == window_) {
        switch (message.wParam) {
        case VK_UP: ScrollEditor(SB_VERT, SB_LINEUP); return true;
        case VK_DOWN: ScrollEditor(SB_VERT, SB_LINEDOWN); return true;
        case VK_LEFT: ScrollEditor(SB_HORZ, SB_LINEUP); return true;
        case VK_RIGHT: ScrollEditor(SB_HORZ, SB_LINEDOWN); return true;
        case VK_PRIOR: ScrollEditor(SB_VERT, SB_PAGEUP); return true;
        case VK_NEXT: ScrollEditor(SB_VERT, SB_PAGEDOWN); return true;
        case VK_HOME: ScrollEditor(SB_VERT, SB_TOP); return true;
        case VK_END: ScrollEditor(SB_VERT, SB_BOTTOM); return true;
        }
    }
    return false;
}

LRESULT CALLBACK SelectionOverlay::WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) noexcept {
    if (message == WM_NCCREATE) {
        auto* self = static_cast<SelectionOverlay*>(reinterpret_cast<const CREATESTRUCTW*>(lparam)->lpCreateParams);
        self->window_ = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    auto* self = reinterpret_cast<SelectionOverlay*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (self && message == WM_NCDESTROY) {
        SetWindowLongPtrW(window, GWLP_USERDATA, 0);
        self->window_ = nullptr;
        self = nullptr;
    }
    return self ? self->Handle(message, wparam, lparam) : DefWindowProcW(window, message, wparam, lparam);
}

LRESULT SelectionOverlay::Handle(UINT message, WPARAM wparam, LPARAM lparam) noexcept {
    switch (message) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: Paint(); return 0;
    case WM_DRAWITEM:
        if (toolbar_.DrawButton(*reinterpret_cast<const DRAWITEMSTRUCT*>(lparam))) return TRUE;
        break;
    case WM_NOTIFY:
        if (const auto result = toolbar_.DrawSlider(*reinterpret_cast<const NMHDR*>(lparam))) return *result;
        break;
    case WM_HSCROLL:
        if (toolbar_.IsSlider(reinterpret_cast<HWND>(lparam))) {
            if (!busy_ && !pending_ && !cropping_) {
                AdjustSize();
                if (LOWORD(wparam) != TB_THUMBTRACK) RememberToolStyle();
                // 只在滑动结束时提交一次属性，避免每个中间刻度挤占撤销历史。
                if (selectedId_ && !textEdit_ && LOWORD(wparam) != TB_THUMBTRACK &&
                    LOWORD(wparam) != TB_THUMBPOSITION) ApplyObjectStyle();
            }
            return 0;
        }
        if (editorMode_ && !lparam) { ScrollEditor(SB_HORZ, LOWORD(wparam)); return 0; }
        break;
    case WM_VSCROLL:
        if (editorMode_) { ScrollEditor(SB_VERT, LOWORD(wparam)); return 0; }
        break;
    case WM_SIZE:
        if (editorMode_ && !composingText_) {
            if (textEdit_) FinishText(true);
            LayoutEditor();
            InvalidateRect(window_, nullptr, FALSE);
        }
        break;
    case WM_GETMINMAXINFO:
        if (editorMode_) {
            auto& limits = *reinterpret_cast<MINMAXINFO*>(lparam);
            limits.ptMinTrackSize = {Dip(560, dpi_), Dip(360, dpi_)};
            return 0;
        }
        break;
    case WM_MOUSEWHEEL:
        if (editorMode_ && !busy_ && drag_ == Drag::None && ChangeView()) {
            const auto before = viewport_;
            const int delta = GET_WHEEL_DELTA_WPARAM(wparam);
            if (GET_KEYSTATE_WPARAM(wparam) & MK_CONTROL)
                viewport_.ZoomAt(viewport_.zoom * std::pow(1.2, double(delta) / WHEEL_DELTA), ClientCursor());
            else if (GET_KEYSTATE_WPARAM(wparam) & MK_SHIFT) viewport_.scrollX -= double(delta) / WHEEL_DELTA * Dip(90, dpi_);
            else viewport_.scrollY -= double(delta) / WHEEL_DELTA * Dip(90, dpi_);
            viewport_.Clamp();
            RefreshEditorView(before);
            return 0;
        }
        break;
    case WM_CTLCOLOREDIT:
        if (textEdit_ && reinterpret_cast<HWND>(lparam) == textEdit_) {
            // 让白色及亮色标注在输入时仍然可读，草稿最终只导出文字本身。
            const auto color = draft_.color;
            const bool light = GetRValue(color) * 299 + GetGValue(color) * 587 + GetBValue(color) * 114 >= 155000;
            const auto dc = reinterpret_cast<HDC>(wparam);
            SetTextColor(dc, color);
            SetBkColor(dc, light ? RGB(0, 0, 0) : RGB(255, 255, 255));
            return reinterpret_cast<LRESULT>(GetStockObject(light ? BLACK_BRUSH : WHITE_BRUSH));
        }
        break;
    case WM_ENTERMENULOOP: menuActive_ = true; break;
    case WM_EXITMENULOOP: menuActive_ = false; break;
    case WM_ACTIVATE:
        if (LOWORD(wparam) != WA_INACTIVE) {
            activated_ = true;
            if (!busy_ && !closing_) SetFocus(textEdit_ ? textEdit_ : window_);
        } else if (activated_ && !menuActive_ && !busy_ && !closing_ && !suspended_ && !editorMode_ && !pending_) {
            if (drag_ != Drag::None) AbortDrag();
            if (!IsRectEmpty(&selection_) || !IsRectEmpty(&beforeReselect_)) PostAction(OverlayAction::Interrupt);
            else Cancel();
        }
        return 0;
    case WM_SETCURSOR:
        // 只接管客户区的画布及工具栏光标。边框、标题栏和滚动条交给系统，
        // 避免长图编辑窗口的原生缩放光标被画布光标覆盖。
        if (LOWORD(lparam) != HTCLIENT) break;
        if (toolbar_.IsButton(reinterpret_cast<HWND>(wparam)) || toolbar_.IsSlider(reinterpret_cast<HWND>(wparam)) ||
            IsEditorButton(reinterpret_cast<HWND>(wparam))) {
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            return TRUE;
        }
        if (reinterpret_cast<HWND>(wparam) == window_ && frame_) {
            POINT cursor{};
            if (GetCursorPos(&cursor)) {
                SetCanvasCursor(cursor);
                return TRUE;
            }
        }
        break;
    case WM_COMMAND:
        if (textEdit_ && reinterpret_cast<HWND>(lparam) == textEdit_ && HIWORD(wparam) == EN_CHANGE) {
            PreviewText();
            return 0;
        }
        if (HIWORD(wparam) == BN_CLICKED && IsEditorButton(reinterpret_cast<HWND>(lparam))) {
            PressEditorButton(reinterpret_cast<HWND>(lparam));
            return 0;
        }
        if (!pending_ && !busy_ && !cropping_) {
            const auto button = toolbar_.Clicked(wparam, lparam);
            if (!button) break;
            if (!pending_ && !busy_ && !cropping_) PressButton(*button);
            return 0;
        }
        break;
    case WM_LBUTTONDBLCLK:
        if (!busy_ && !pending_ && !cropping_ && !textEdit_ && drag_ == Drag::None &&
            tool_ == EditTool::Select && (!editorMode_ || PtInRect(&viewport_.canvas, ClientCursor())) &&
            !toolbar_.Contains(ClientCursor()) && EditTextAt(MessagePoint())) return 0;
        [[fallthrough]];
    case WM_LBUTTONDOWN:
        if (!busy_ && !pending_ && drag_ == Drag::None) {
            const auto point = MessagePoint();
            const POINT client = editorMode_ ? ClientCursor() : POINT{point.x - frame_->bounds.left, point.y - frame_->bounds.top};
            if (cropping_) {
                const auto hit = HitCropGrip(client);
                if (hit.edge != Drag::None) {
                    BeginCropDrag(hit, HorizontalCrop(hit.edge) ? client.x : client.y);
                    return 0;
                }
            }
            if (editorMode_ && PtInRect(&overview_, client)) {
                if (ChangeView()) {
                    const double row = viewport_.sourceOrigin.y + double(client.y - overview_.top) *
                        viewport_.image.cy / (overview_.bottom - overview_.top);
                    const double column = viewport_.sourceOrigin.x + double(client.x - overview_.left) *
                        viewport_.image.cx / (overview_.right - overview_.left);
                    CenterDocumentRow(row);
                    CenterDocumentColumn(column);
                }
                return 0;
            }
            if (editorMode_ && !PtInRect(&viewport_.canvas, client)) return 0;
            if (toolbar_.IsGrip(client)) {
                BeginDrag(point);
                return 0;
            }
            if (!toolbar_.Contains(client)) {
                const bool hadPalette = std::exchange(paletteOpen_, false);
                if (FinishText(true)) BeginDrag(point);
                if (hadPalette) LayoutPanel();
            }
        }
        return 0;
    case WM_MOUSELEAVE:
        HideLens();
        return 0;
    case WM_MOUSEMOVE:
        if (drag_ != Drag::None) UpdateDrag(MessagePoint(), (wparam & MK_SHIFT) != 0);
        else if (!editorMode_ && !busy_ && !pending_) HoverWindow(MessagePoint());
        if (magnifier_) {
            TRACKMOUSEEVENT leave{sizeof(TRACKMOUSEEVENT), TME_LEAVE, window_, 0};
            TrackMouseEvent(&leave);
            UpdateLens(ClientCursor());
        }
        return 0;
    case WM_LBUTTONUP:
        if (drag_ != Drag::None) EndDrag(MessagePoint(), (wparam & MK_SHIFT) != 0);
        if (magnifier_) UpdateLens(ClientCursor());
        return 0;
    case WM_CAPTURECHANGED:
    case WM_CANCELMODE:
        if (drag_ != Drag::None) AbortDrag();
        return 0;
    case WM_RBUTTONUP:
        if (!busy_ && !pending_ && !cropping_ && !textEdit_ && drag_ == Drag::None &&
            (!editorMode_ || PtInRect(&viewport_.canvas, ClientCursor())) &&
            !toolbar_.Contains(ClientCursor()) && ObjectMenu(MessagePoint())) return 0;
        CancelCurrent();
        return 0;
    case WM_SYSCOLORCHANGE:
    case WM_SETTINGCHANGE:
        toolbar_.RefreshContrast();
        break;
    case WM_DISPLAYCHANGE:
        if (suspended_) return 0;
        if (editorMode_) { LayoutEditor(); InvalidateRect(window_, nullptr, FALSE); return 0; }
        Cancel();
        return 0;
    case WM_CLOSE:
        CancelCurrent();
        return 0;
    case WM_DPICHANGED:
        if (editorMode_) {
            dpi_ = HIWORD(wparam);
            const auto& suggested = *reinterpret_cast<const RECT*>(lparam);
            SetWindowPos(window_, nullptr, suggested.left, suggested.top, suggested.right - suggested.left,
                         suggested.bottom - suggested.top, SWP_NOZORDER | SWP_NOACTIVATE);
            LayoutEditor();
            InvalidateRect(window_, nullptr, FALSE);
            return 0;
        }
        if (activated_ && !closing_ && !suspended_) Cancel();
        return 0;
    }
    return DefWindowProcW(window_, message, wparam, lparam);
}

void SelectionOverlay::Command(Shortcut shortcut) noexcept {
    if (shortcut == Shortcut::Cancel || (shortcut == Shortcut::Undo && !IsRectEmpty(&beforeReselect_))) {
        CancelCurrent();
        return;
    }
    if (cropping_ && shortcut != Shortcut::Fullscreen) return;
    if (shortcut == Shortcut::Redo && !IsRectEmpty(&beforeReselect_)) return;
    switch (shortcut) {
    case Shortcut::Fullscreen:
        if (editorMode_) {
            if (ChangeView()) { const auto before = viewport_; viewport_.FitWidth(); RefreshEditorView(before); }
        } else SelectFullscreen();
        break;
    case Shortcut::LongCapture:
        if (!editorMode_ && FinishText(true)) PostAction(OverlayAction::LongCapture);
        break;
    case Shortcut::Copy: PostAction(OverlayAction::Copy); break;
    case Shortcut::Save: PostAction(OverlayAction::Save); break;
    case Shortcut::Pin: PostAction(OverlayAction::Pin); break;
    case Shortcut::Undo:
    case Shortcut::Redo: {
        selectedId_ = 0;
        const bool undo = shortcut == Shortcut::Undo;
        const RECT previous = selection_;
        std::swprintf(historyStatus_, std::size(historyStatus_), L"%ls%ls",
                      undo ? L"已撤销" : L"已重做", undo ? history_.UndoLabel() : history_.RedoLabel());
        const auto result = undo ? history_.Undo(*frame_, &selection_) : history_.Redo(*frame_, &selection_);
        status_ = FAILED(result) ? (undo ? L"无法撤销，请重试。" : L"无法重做，请重试。")
                                 : result == S_OK ? historyStatus_ : nullptr;
        if (editorMode_ && !EqualRect(&previous, &selection_)) {
            RefreshCropMode();
            break;
        }
        RepaintSelection(previous, result == S_OK);
        LayoutPanel();
        break;
    }
    default: break;
    }
}

void SelectionOverlay::RestoreToolStyle() noexcept {
    const auto* key = StyleKey(tool_);
    if (!key) return;
    auto& stored = styles_[static_cast<std::size_t>(tool_)];
    if (!stored) {
        ToolbarStyle value;
        if (tool_ == EditTool::Highlighter) { value.width = 16; value.color = 1; }
        if (tool_ == EditTool::Redact) value.color = kToolbarColors.size() - 1;
        const DWORD bits = ReadPreference(key, 0);
        const int width = bits & 255, size = (bits >> 8) & 255;
        const auto color = (bits >> 16) & 255;
        if (width >= ToolbarStyle::kMinWidth && width <= ToolbarStyle::kMaxWidth &&
            size >= ToolbarStyle::kMinTextSize && size <= ToolbarStyle::kMaxTextSize &&
            color < kToolbarColors.size() && (bits >> 24) <= 1)
            value = {width, size, color, (bits >> 24) != 0};
        stored = value;
    }
    style_ = *stored;
}

void SelectionOverlay::RememberToolStyle() noexcept {
    const auto* key = StyleKey(tool_);
    if (!key || selectedId_) return;
    styles_[static_cast<std::size_t>(tool_)] = style_;
    // 从低到高分别为线宽、字号、颜色和填充，整条偏好只写一次，失败时仍保留会话内的选择。
    const DWORD bits = static_cast<DWORD>(style_.width | (style_.textSize << 8)) |
                       (static_cast<DWORD>(style_.color) << 16) | (static_cast<DWORD>(style_.filled) << 24);
    if (FAILED(WritePreference(key, bits))) status_ = L"样式仅在本次编辑中保留。";
}

void SelectionOverlay::PressButton(ToolbarButton button) noexcept {
    using Button = ToolbarButton;
    if (button == Button::Cancel) {
        CancelCurrent();
        return;
    }
    if (button == Button::Magnifier) {
        if (cropping_ || !FinishText(true)) return;
        magnifier_ = !magnifier_;
        paletteOpen_ = false;
        SetFocus(window_);
        Status(magnifier_ ? L"移动鼠标取色，M 关闭" : nullptr);
        UpdateLens(ClientCursor());
        return;
    }
    // 修改样式时保留正在输入的文字。切换工具或输出时才提交草稿。
    if (button == Button::Color) {
        paletteOpen_ = !paletteOpen_;
        LayoutPanel();
        return;
    }
    if (button >= Button::Red && button <= Button::Black) {
        style_.color = static_cast<std::size_t>(button) - static_cast<std::size_t>(Button::Red);
        RememberToolStyle();
        paletteOpen_ = false;
        UpdateTextStyle();
        if (selectedId_ && !textEdit_) ApplyObjectStyle();
        LayoutPanel();
        if (textEdit_) SetFocus(textEdit_);
        return;
    }
    if (button == Button::Outline || button == Button::Solid) {
        style_.filled = button == Button::Solid;
        RememberToolStyle();
        if (selectedId_) ApplyObjectStyle();
        paletteOpen_ = false;
        LayoutPanel();
        return;
    }
    if (!FinishText(true)) return;
    paletteOpen_ = false;
    status_ = nullptr;
    selectedId_ = 0;
    switch (button) {
    case Button::Select: tool_ = EditTool::Select; break;
    case Button::Shapes: tool_ = shape_; break;
    case Button::Rectangle: tool_ = shape_ = EditTool::Rectangle; break;
    case Button::Ellipse: tool_ = shape_ = EditTool::Ellipse; break;
    case Button::Line: tool_ = shape_ = EditTool::Line; break;
    case Button::Arrow: tool_ = EditTool::Arrow; break;
    case Button::Pen: tool_ = EditTool::Pen; break;
    case Button::Text: tool_ = EditTool::Text; break;
    case Button::Mosaic: tool_ = EditTool::Mosaic; break;
    case Button::Number: tool_ = EditTool::Number; break;
    case Button::Highlighter: tool_ = EditTool::Highlighter; break;
    case Button::Redact: tool_ = EditTool::Redact; break;
    case Button::Reselect: {
        const RECT previous = selection_;
        selection_ = {};
        tool_ = EditTool::Select;
        beforeReselect_ = previous;
        status_ = L"重新框选，取消可恢复";
        GetCursorPos(&anchor_);
        RepaintSelection(previous);
        break;
    }
    case Button::SnapWindow:
        if (editorMode_) return;
        if (FAILED(WritePreference(L"SnapWindow", !snapWindow_))) {
            Status(L"无法保存窗口识别偏好，原设置未变。");
            return;
        }
        snapWindow_ = !snapWindow_;
        HoverWindow(MessagePoint());
        Status(snapWindow_ ? L"单击选窗口，拖动自由框选" : L"已关闭窗口识别");
        return;
    case Button::ReuseArea:
        if (editorMode_) return;
        if (!ReuseLastArea()) Status(L"本次运行还没有可复用的截图范围。");
        return;
    case Button::ExactSize: {
        if (editorMode_) return;
        // 对话框激活期间不挂起编辑。锁屏或显示器发生变化时，拒绝应用旧坐标。
        busy_ = true;
        const auto area = AskSelectionSize(reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(window_, GWLP_HINSTANCE)),
                                           window_, selection_, frame_->bounds);
        busy_ = false;
        if (invalidated_) { Cancel(); return; }
        if (!IsRectEmpty(&area)) ChooseArea(area);
        else { SetFocus(window_); LayoutPanel(); }
        return;
    }
    case Button::Fullscreen: Command(Shortcut::Fullscreen); return;
    case Button::LongCapture: Command(Shortcut::LongCapture); return;
    case Button::RecordGif:
        if (!editorMode_) PostAction(OverlayAction::RecordGif);
        return;
    case Button::Undo: Command(Shortcut::Undo); return;
    case Button::Redo: Command(Shortcut::Redo); return;
    case Button::Copy: Command(Shortcut::Copy); return;
    case Button::Save: Command(Shortcut::Save); return;
    case Button::SaveAndCopy: PostAction(OverlayAction::SaveAndCopy); return;
    case Button::QuickSave: PostAction(OverlayAction::QuickSave); return;
    case Button::Pin: Command(Shortcut::Pin); return;
    default: return;
    }
    RestoreToolStyle();
    LayoutPanel();
    RepaintSelection(selection_, false);
    if (button == Button::Reselect) RefreshCursor();
}

void SelectionOverlay::AdjustSize() noexcept {
    const auto value = toolbar_.SliderValue();
    if (VisibleTool() == EditTool::Text || VisibleTool() == EditTool::Number) {
        style_.textSize = std::clamp(value, ToolbarStyle::kMinTextSize, ToolbarStyle::kMaxTextSize);
        UpdateTextStyle();
        toolbar_.SetValue(style_.textSize);
    } else {
        style_.width = std::clamp(value, ToolbarStyle::kMinWidth, ToolbarStyle::kMaxWidth);
        toolbar_.SetValue(style_.width);
    }
}

void SelectionOverlay::PostAction(OverlayAction action) noexcept {
    if (pending_ || busy_ || closing_ ||
        (action != OverlayAction::Cancel && action != OverlayAction::Interrupt && (cropping_ || IsRectEmpty(&selection_)))) return;
    pending_ = true;
    // 让按钮和窗口过程先返回，再由控制窗口销毁遮罩或打开系统对话框。
    if (!PostMessageW(owner_, kOverlayAction, static_cast<WPARAM>(action), reinterpret_cast<LPARAM>(window_))) {
        pending_ = false;
        if (action == OverlayAction::Cancel) SendMessageW(owner_, kOverlayAction, static_cast<WPARAM>(action), reinterpret_cast<LPARAM>(window_));
        else Status(L"无法执行截图操作，请重试。");
    }
}

void SelectionOverlay::SetLastArea(RECT area) noexcept {
    RECT clipped{};
    lastArea_ = frame_ && IntersectRect(&clipped, &area, &frame_->bounds) && EqualRect(&clipped, &area) ? area : RECT{};
    LayoutPanel();
}

bool SelectionOverlay::ReuseLastArea() noexcept {
    if (!window_ || !frame_ || editorMode_ || suspended_ || busy_ || invalidated_ || pending_ ||
        closing_ || textEdit_ || drag_ != Drag::None || IsRectEmpty(&lastArea_)) return false;
    ChooseArea(lastArea_);
    return EqualRect(&selection_, &lastArea_) != FALSE;
}

void SelectionOverlay::HideLens() noexcept {
    if (window_ && !IsRectEmpty(&lens_)) InvalidateRect(window_, &lens_, FALSE);
    lens_ = {};
}

void SelectionOverlay::UpdateLens(POINT client) noexcept {
    HideLens();
    if (!magnifier_ || !window_ || !frame_ || busy_ || pending_ || closing_ || suspended_ ||
        textEdit_ || cropping_ || toolbar_.Contains(client) ||
        (drag_ != Drag::None && drag_ != Drag::Create && drag_ != Drag::Resize)) return;
    lensCursor_ = client;
    RECT work{};
    if (editorMode_) {
        work = viewport_.canvas;
        samplePixel_ = viewport_.ToImage(client);
        if (!PtInRect(&selection_, samplePixel_)) return;
        lensDpi_ = dpi_;
    } else {
        const auto& bounds = frame_->bounds;
        samplePixel_ = {client.x + bounds.left, client.y + bounds.top};
        const HMONITOR monitor = MonitorFromPoint(samplePixel_, MONITOR_DEFAULTTONEAREST);
        MONITORINFO info{};
        info.cbSize = sizeof(info);
        if (!GetMonitorInfoW(monitor, &info) || !IntersectRect(&work, &bounds, &info.rcMonitor)) work = bounds;
        work = ToClient(work);
        lensDpi_ = ScreenDpi(monitor, window_);
    }
    if (!PtInRect(&work, client) || !PtInRect(&frame_->bounds, samplePixel_)) return;
    const auto obstacles = toolbar_.Obstacles();
    lens_ = PlaceMagnifier(client, work, obstacles, lensDpi_);
    if (!IsRectEmpty(&lens_)) InvalidateRect(window_, &lens_, FALSE);
}

void SelectionOverlay::PaintLens(HDC dc) const noexcept {
    if (magnifier_ && !IsRectEmpty(&lens_) && RectVisible(dc, &lens_))
        DrawMagnifier(dc, lens_, lensDpi_, *frame_, history_, samplePixel_, editorMode_ ? &selection_ : nullptr);
}

void SelectionOverlay::HoverWindow(POINT point) noexcept {
    if (editorMode_ || !window_ || !IsRectEmpty(&selection_) || drag_ != Drag::None) return;
    const RECT next = snapWindow_ ? WindowSelection(window_, point, frame_->bounds) : RECT{};
    if (EqualRect(&next, &hoverWindow_)) return;
    const auto previous = std::exchange(hoverWindow_, next);
    RepaintSelection(previous, false);
    RepaintSelection(next, false);
}

void SelectionOverlay::NudgeSelection(UINT key, bool resize, bool fast) noexcept {
    if (editorMode_ || IsRectEmpty(&selection_) || drag_ != Drag::None) return;
    const LONG step = fast ? 10 : 1;
    const POINT offset{key == VK_LEFT ? -step : key == VK_RIGHT ? step : 0,
                       key == VK_UP ? -step : key == VK_DOWN ? step : 0};
    const RECT next = resize ? ResizeSelection(selection_, EdgeRight | EdgeBottom, offset, frame_->bounds)
                             : MoveSelection(selection_, offset, frame_->bounds);
    if (!EqualRect(&next, &selection_)) ChooseArea(next);
}

void SelectionOverlay::SelectFullscreen() noexcept {
    POINT cursor = anchor_;
    GetCursorPos(&cursor);
    const RECT selected = SelectMonitor(cursor, frame_->bounds);
    if (IsRectEmpty(&selected)) {
        Status(L"无法确定当前显示器。");
        return;
    }
    ChooseArea(selected);
}

void SelectionOverlay::ChooseArea(RECT selected) noexcept {
    RepaintSelection(std::exchange(hoverWindow_, RECT{}), false);
    const auto previous = selection_;
    selection_ = selected;
    SetFocus(window_);
    selectedId_ = 0;
    tool_ = EditTool::Select;
    paletteOpen_ = false;
    status_ = nullptr;
    CommitReselection();
    RepaintSelection(previous);
    LayoutPanel();
    RefreshCursor();
}

POINT SelectionOverlay::MessagePoint() const noexcept {
    if (editorMode_) return viewport_.ToImage(ClientCursor());
    const auto& bounds = frame_->bounds;
    if (bounds.left >= -32768 && bounds.top >= -32768 && bounds.right <= 32767 && bounds.bottom <= 32767) {
        const DWORD position = GetMessagePos();
        return {GET_X_LPARAM(position), GET_Y_LPARAM(position)};
    }
    POINT point{};
    GetCursorPos(&point);
    return point;
}

void SelectionOverlay::SetSelectionCursor(POINT point) noexcept {
    const HMONITOR monitor = MonitorFromPoint(point, MONITOR_DEFAULTTONEAREST);
    UniqueHandle<HCURSOR, DestroyCursor> previous;
    if (monitor != selectionCursorMonitor_ || !selectionCursorDpi_) {
        selectionCursorMonitor_ = monitor;
        const UINT dpi = ScreenDpi(monitor, window_);
        if (dpi != selectionCursorDpi_) {
            // 保持旧句柄存活，等 SetCursor 切换到新尺寸或备用光标后再释放。
            previous.reset(selectionCursor_.release());
            // 缩放两个外端之间的距离，保留单像素线宽；100% 缩放下可见跨度为 21 像素。
            selectionCursor_.reset(CreateCaptureCursor(Dip(20, dpi) / 2));
            selectionCursorDpi_ = dpi;
        }
    }
    const HCURSOR cursor = selectionCursor_ ? selectionCursor_.get() :
        crosshair_ ? crosshair_.get() : LoadCursorW(nullptr, IDC_CROSS);
    SetCursor(cursor);
}

void SelectionOverlay::SetCanvasCursor(POINT point) noexcept {
    if (editorMode_) {
        const auto client = ClientCursor();
        if (cropping_ && !busy_) {
            const auto edge = IsCropDrag() ? drag_ : HitCropGrip(client).edge;
            const auto cursor = HorizontalCrop(edge) ? IDC_SIZEWE : edge != Drag::None ? IDC_SIZENS :
                                PtInRect(&viewport_.canvas, client) || PtInRect(&overview_, client) ? IDC_HAND : IDC_ARROW;
            SetCursor(LoadCursorW(nullptr, cursor));
            return;
        }
        LPCWSTR cursor = !PtInRect(&viewport_.canvas, client) || busy_ ? IDC_ARROW :
            tool_ == EditTool::Select ? IDC_HAND : tool_ == EditTool::Text ? IDC_IBEAM : IDC_CROSS;
        SetCursor(cursor == IDC_CROSS && crosshair_ ? crosshair_.get() : LoadCursorW(nullptr, cursor));
        return;
    }
    const POINT client{point.x - frame_->bounds.left, point.y - frame_->bounds.top};
    if (drag_ == Drag::Toolbar || (drag_ == Drag::None && !busy_ && toolbar_.IsGrip(client))) {
        SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
        return;
    }
    if (drag_ == Drag::None && (busy_ || toolbar_.Contains(client))) {
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        return;
    }
    if (drag_ == Drag::Create || (drag_ == Drag::None && IsRectEmpty(&selection_))) {
        SetSelectionCursor(point);
        return;
    }
    LPCWSTR shape = IDC_CROSS;
    if (drag_ == Drag::Move) {
        shape = IDC_SIZEALL;
    } else if (drag_ == Drag::Resize || (drag_ == Drag::None && tool_ == EditTool::Select)) {
        const unsigned edges = drag_ == Drag::Resize ? edges_ : HitEdges(point);
        if (edges == (EdgeLeft | EdgeTop) || edges == (EdgeRight | EdgeBottom)) shape = IDC_SIZENWSE;
        else if (edges == (EdgeLeft | EdgeBottom) || edges == (EdgeRight | EdgeTop)) shape = IDC_SIZENESW;
        else if (edges & (EdgeLeft | EdgeRight)) shape = IDC_SIZEWE;
        else if (edges & (EdgeTop | EdgeBottom)) shape = IDC_SIZENS;
        else if (PtInRect(&selection_, point)) shape = IDC_SIZEALL;
    } else if (tool_ == EditTool::Text && PtInRect(&selection_, point)) {
        shape = IDC_IBEAM;
    }
    SetCursor(shape == IDC_CROSS && crosshair_ ? crosshair_.get() : LoadCursorW(nullptr, shape));
}

void SelectionOverlay::RefreshCursor() noexcept {
    POINT point{};
    if (!window_ || !GetCursorPos(&point)) return;
    const HWND target = WindowFromPoint(point);
    if (target != window_) {
        if (toolbar_.IsButton(target) || toolbar_.IsSlider(target) || IsEditorButton(target))
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        return;
    }
    POINT client = point;
    RECT bounds{};
    // WindowFromPoint 也可能命中本窗口的非客户区；主动同步时同样须保留系统边框光标。
    if (!ScreenToClient(window_, &client) || !GetClientRect(window_, &bounds) || !PtInRect(&bounds, client)) return;
    SetCanvasCursor(point);
}

unsigned SelectionOverlay::HitEdges(POINT point) const noexcept {
    if (IsRectEmpty(&selection_)) return EdgeNone;
    const LONG grip = Dip(6, dpi_);
    RECT hit = selection_;
    InflateRect(&hit, grip, grip);
    if (!PtInRect(&hit, point)) return EdgeNone;
    const LONG left = std::abs(point.x - selection_.left);
    const LONG right = std::abs(point.x - (selection_.right - 1));
    const LONG top = std::abs(point.y - selection_.top);
    const LONG bottom = std::abs(point.y - (selection_.bottom - 1));
    unsigned edges = EdgeNone;
    if (std::min(left, right) <= grip) edges |= left <= right ? EdgeLeft : EdgeRight;
    if (std::min(top, bottom) <= grip) edges |= top <= bottom ? EdgeTop : EdgeBottom;
    return edges;
}

Annotation SelectionOverlay::MakeMark(POINT point) const noexcept {
    Annotation mark;
    mark.tool = tool_;
    if (tool_ == EditTool::Number) mark.number = history_.NextNumber();
    mark.first = mark.last = point;
    mark.clip = selection_;
    mark.color = kToolbarColors[style_.color];
    mark.width = style_.width;
    mark.textSize = style_.textSize;
    mark.filled = style_.filled && (tool_ == EditTool::Rectangle || tool_ == EditTool::Ellipse);
    return mark;
}

void SelectionOverlay::BeginDrag(POINT point) noexcept {
    HideLens();
    start_ = point;
    original_ = selection_;
    if (!editorMode_ && toolbar_.IsGrip({point.x - frame_->bounds.left, point.y - frame_->bounds.top})) {
        if (composingText_) return;
        drag_ = Drag::Toolbar;
        barOrigin_ = toolbar_.Position();
        SetCapture(window_);
        if (GetCapture() != window_) drag_ = Drag::None;
        else {
            toolbar_.SetDragging(true);
            UpdateWindow(window_);
        }
        return;
    }
    if (!cropping_ && tool_ == EditTool::Select && BeginObject(point)) return;
    if (editorMode_ && (cropping_ || tool_ == EditTool::Select)) {
        drag_ = Drag::Pan;
        panStart_ = ClientCursor();
        panX_ = viewport_.scrollX;
        panY_ = viewport_.scrollY;
    } else if (IsRectEmpty(&selection_)) {
        HoverWindow(point);
        clickWindow_ = std::exchange(hoverWindow_, RECT{});
        RepaintSelection(clickWindow_, false);
        drag_ = Drag::Create;
    } else if (tool_ == EditTool::Select) {
        edges_ = HitEdges(point);
        if (edges_ != EdgeNone) drag_ = Drag::Resize;
        else if (PtInRect(&selection_, point)) drag_ = Drag::Move;
    } else if (PtInRect(&selection_, point)) {
        if (tool_ == EditTool::Text) {
            BeginText(point);
            return;
        }
        draft_ = MakeMark(point);
        drag_ = Drag::Mark;
        if (tool_ == EditTool::Number) RepaintSelection(selection_, false);
    }
    if (drag_ != Drag::None) {
        const bool hadStatus = status_ != nullptr;
        status_ = nullptr;
        if (editorMode_ && hadStatus) LayoutEditor();
        SetFocus(window_);
        if (!editorMode_) toolbar_.Hide();
        SetCapture(window_);
        if (GetCapture() != window_) {
            AbortDrag();
            return;
        }
        SetCanvasCursor(point);
        if (!editorMode_ && drag_ != Drag::Mark && !IsRectEmpty(&selection_)) {
            if (!toolbarHidden_) toolbar_.LayoutDimension(DimensionScreen(), ToClient(selection_));
            RepaintSelection(selection_);
        }
    }
}

POINT SelectionOverlay::ConstrainMark(POINT first, POINT point, EditTool tool) const noexcept {
    const LONG dx = std::abs(point.x - first.x), dy = std::abs(point.y - first.y);
    LONG length = std::max(dx, dy);
    if (tool == EditTool::Arrow || tool == EditTool::Line ||
        tool == EditTool::Pen || tool == EditTool::Highlighter) {
        // 以 22.5 度为分界，在相邻两条吸附方向中选最近的一条。
        constexpr double slope = 0.414213562373095;
        if (dy <= dx * slope) return {point.x, first.y};
        if (dx <= dy * slope) return {first.x, point.y};
        length = (dx + dy + 1) / 2;
    } else if (tool != EditTool::Rectangle && tool != EditTool::Ellipse &&
               tool != EditTool::Redact && tool != EditTool::Mosaic) return point;
    const bool left = point.x < first.x || (point.x == first.x && first.x == selection_.right - 1);
    const bool up = point.y < first.y || (point.y == first.y && first.y == selection_.bottom - 1);
    length = std::min({length, left ? first.x - selection_.left : selection_.right - 1 - first.x,
                       up ? first.y - selection_.top : selection_.bottom - 1 - first.y});
    return {first.x + (left ? -length : length), first.y + (up ? -length : length)};
}

void SelectionOverlay::UpdateDrag(POINT point, bool shift) noexcept {
    if (ObjectDragging()) { UpdateObject(point, shift); return; }
    const RECT previous = selection_;
    const POINT delta{point.x - start_.x, point.y - start_.y};
    switch (drag_) {
    case Drag::Toolbar: {
        const auto current = toolbar_.Position();
        toolbar_.MoveBy({barOrigin_.x + delta.x - current.x, barOrigin_.y + delta.y - current.y});
        LayoutPanel();
        // 连续鼠标消息可能长时间优先于 WM_PAINT，立即提交旧位置的底图和新位置的工具栏。
        UpdateWindow(window_);
        return;
    }
    case Drag::CropTop:
    case Drag::CropBottom:
        UpdateCropDrag(ClientCursor().y);
        return;
    case Drag::CropLeft:
    case Drag::CropRight:
        UpdateCropDrag(ClientCursor().x);
        return;
    case Drag::Pan: {
        const auto before = viewport_;
        const auto cursor = ClientCursor();
        viewport_.scrollX = panX_ - (cursor.x - panStart_.x);
        viewport_.scrollY = panY_ - (cursor.y - panStart_.y);
        viewport_.Clamp();
        RefreshEditorView(before);
        return;
    }
    case Drag::Create:
        // 捕获鼠标期间没有 WM_SETCURSOR，用拖动位置同步跨屏后的光标尺寸。
        SetSelectionCursor(point);
        if (!SamePoint(start_, point)) clickWindow_ = {};
        selection_ = SelectionRect(start_, point, frame_->bounds);
        break;
    case Drag::Move: selection_ = MoveSelection(original_, delta, frame_->bounds); break;
    case Drag::Resize: selection_ = ResizeSelection(original_, edges_, delta, frame_->bounds); break;
    case Drag::Mark: {
        point.x = std::clamp(point.x, selection_.left, selection_.right - 1);
        point.y = std::clamp(point.y, selection_.top, selection_.bottom - 1);
        if (shift) point = ConstrainMark(draft_.first, point, draft_.tool);
        const bool pen = draft_.tool == EditTool::Pen || draft_.tool == EditTool::Highlighter;
        if (SamePoint(point, draft_.last) && !(pen && shift && draft_.path.size() > 2)) return;
        if (draft_.tool == EditTool::Number) draft_.first = point;
        if (draft_.tool == EditTool::Mosaic) {
            InvalidateMosaicDraft();
            draft_.last = point;
            InvalidateMosaicDraft();
            return;
        }
        if (pen) {
            try {
                if (shift) draft_.path.clear();
                if (draft_.path.empty()) draft_.path.push_back(draft_.first);
                draft_.path.push_back(point);
            } catch (...) {
                AbortDrag();
                Status(L"无法继续绘制，请重试。");
                return;
            }
        }
        draft_.last = point;
        RepaintSelection(previous, false);
        return;
    }
    default: return;
    }
    if (!EqualRect(&selection_, &previous)) {
        if (!toolbarHidden_) toolbar_.LayoutDimension(DimensionScreen(), ToClient(selection_));
        RepaintSelection(previous);
    }
}

void SelectionOverlay::EndDrag(POINT point, bool shift) noexcept {
    UpdateDrag(point, shift);
    if (ObjectDragging()) { EndObject(true); return; }
    if (IsCropDrag()) { FinishCropDrag(true); return; }
    const auto finished = std::exchange(drag_, Drag::None);
    if (GetCapture() == window_) ReleaseCapture();
    if (finished == Drag::Toolbar) { FinishToolbarDrag(); return; }
    if (finished == Drag::Pan) { LayoutPanel(); RefreshCursor(); return; }
    if (finished == Drag::Create) {
        if (!IsRectEmpty(&clickWindow_)) selection_ = std::exchange(clickWindow_, RECT{});
        CommitReselection();
    }
    bool contentChanged = false;
    if (finished == Drag::Mark && (draft_.tool == EditTool::Pen || draft_.tool == EditTool::Highlighter ||
                                   draft_.tool == EditTool::Number || !SamePoint(draft_.first, draft_.last))) {
        const auto result = history_.Commit(*frame_, std::move(draft_));
        contentChanged = result == S_OK;
        if (FAILED(result)) status_ = L"无法应用标注，请重试。";
    }
    draft_ = {};
    LayoutPanel();
    RepaintSelection(selection_, contentChanged);
    RefreshCursor();
}

void SelectionOverlay::FinishToolbarDrag() noexcept {
    toolbar_.SetDragging(false);
    LayoutPanel();
    RedrawWindow(window_, nullptr, nullptr, RDW_UPDATENOW | RDW_ALLCHILDREN);
    RefreshCursor();
}

void SelectionOverlay::AbortDrag() noexcept {
    if (ObjectDragging()) { EndObject(false); return; }
    if (IsCropDrag()) { FinishCropDrag(false); return; }
    const RECT previous = selection_;
    const auto aborted = std::exchange(drag_, Drag::None);
    if (aborted == Drag::Toolbar) {
        const auto current = toolbar_.Position();
        toolbar_.MoveBy({barOrigin_.x - current.x, barOrigin_.y - current.y});
        if (GetCapture() == window_) ReleaseCapture();
        FinishToolbarDrag();
        return;
    }
    selection_ = original_;
    draft_ = {};
    if (GetCapture() == window_) ReleaseCapture();
    if (aborted == Drag::Pan) { RefreshCursor(); return; }
    LayoutPanel();
    RepaintSelection(previous, false);
    RefreshCursor();
}

void SelectionOverlay::LayoutText() noexcept {
    if (!textEdit_ || composingText_) return;
    RECT work = viewport_.canvas;
    if (!editorMode_) {
        MONITORINFO screen{};
        screen.cbSize = sizeof(screen);
        RECT bounds = frame_->bounds;
        if (GetMonitorInfoW(MonitorFromPoint(draft_.first, MONITOR_DEFAULTTONEAREST), &screen))
            IntersectRect(&bounds, &frame_->bounds, &screen.rcWork);
        if (IsRectEmpty(&bounds)) bounds = frame_->bounds;
        work = ToClient(bounds);
    }
    if (IsRectEmpty(&work)) return;
    const LONG gap = Dip(10, dpi_);
    const LONG w = std::min<LONG>(Dip(300, dpi_), work.right - work.left);
    const LONG h = std::min<LONG>(std::max(Dip(84, dpi_), draft_.textSize + Dip(22, dpi_)), work.bottom - work.top);
    const RECT text = ToClient({draft_.first.x, draft_.first.y, draft_.clip.right, draft_.clip.bottom});
    const RECT selected = ToClient(selection_);
    RECT best{};
    int lowest = INT_MAX;
    const auto consider = [&](LONG x, LONG y) {
        x = std::clamp(x, work.left, work.right - w);
        y = std::clamp(y, work.top, work.bottom - h);
        const RECT box{x, y, x + w, y + h};
        RECT hit{};
        int score = toolbar_.Overlaps(box) ? 10 : 0;
        if (IntersectRect(&hit, &box, &text)) score += 4;
        if (IntersectRect(&hit, &box, &selected)) ++score;
        if (PtInRect(&box, {text.left, text.top})) score += 20;
        if (score < lowest) { lowest = score; best = box; }
    };
    consider(text.left, text.top - h - gap);
    consider(text.left, selected.bottom + gap);
    consider(selected.right + gap, text.top);
    consider(selected.left - w - gap, text.top);
    consider(text.left, text.top + gap + draft_.textSize);
    consider(work.left, work.top);
    consider(work.right - w, work.bottom - h);
    SetWindowPos(textEdit_, HWND_TOP, best.left, best.top, w, h, SWP_NOACTIVATE);
}

void SelectionOverlay::PreviewText() noexcept {
    wchar_t text[kTextLimit + 1]{};
    GetWindowTextW(textEdit_, text, static_cast<int>(std::size(text)));
    try { draft_.text = text; }
    catch (...) { draft_.text.clear(); }
    RepaintSelection(selection_, false);
}

bool SelectionOverlay::EditTextAt(POINT point) noexcept {
    if (textEdit_ || !PtInRect(&selection_, point)) return false;
    const auto* original = history_.HitTest(point, 2);
    if (!original || original->tool != EditTool::Text) return false;
    BeginText(original->first, original);
    return true;
}

void SelectionOverlay::BeginText(POINT point, const Annotation* original) noexcept {
    if (original) {
        try { draft_ = *original; }
        catch (...) { Status(L"内存不足，原标注已保留。"); return; }
        selectedId_ = original->id;
        tool_ = EditTool::Select;
        const auto found = std::ranges::find(kToolbarColors, original->color);
        if (found != kToolbarColors.end()) style_.color = static_cast<std::size_t>(found - kToolbarColors.begin());
        style_.textSize = original->textSize;
    } else draft_ = MakeMark(point);
    textFont_.reset(CreateAnnotationFont(std::max(draft_.textSize, Dip(14, dpi_))));
    textEdit_ = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP |
                                ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | WS_VSCROLL,
                                0, 0, 1, 1,
                                window_, nullptr, nullptr, nullptr);
    if (!textEdit_ || !SetWindowSubclass(textEdit_, TextProc, 1, reinterpret_cast<DWORD_PTR>(this))) {
        FinishText(false);
        textFont_.reset();
        Status(L"无法打开文字输入框，请重试。");
        return;
    }
    composingText_ = false;
    if (textFont_) SendMessageW(textEdit_, WM_SETFONT, reinterpret_cast<WPARAM>(textFont_.get()), TRUE);
    SendMessageW(textEdit_, EM_SETLIMITTEXT, kTextLimit, 0);
    if (original) {
        SetWindowTextW(textEdit_, original->text.c_str());
        SendMessageW(textEdit_, EM_SETSEL, 0, -1);
    }
    SetWindowPos(textEdit_, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    Status(L"Ctrl+Enter 提交文字，Esc 取消文字");
    LayoutText();
    SetFocus(textEdit_);
}

void SelectionOverlay::UpdateTextStyle() noexcept {
    if (!textEdit_) return;
    draft_.color = kToolbarColors[style_.color];
    if (style_.textSize != draft_.textSize) {
        if (const HFONT font = CreateAnnotationFont(std::max(style_.textSize, Dip(14, dpi_)))) {
            SendMessageW(textEdit_, WM_SETFONT, reinterpret_cast<WPARAM>(font), FALSE);
            textFont_.reset(font);
            draft_.textSize = style_.textSize;
        }
    }
    InvalidateRect(textEdit_, nullptr, TRUE);
    LayoutText();
    RepaintSelection(selection_, false);
}

bool SelectionOverlay::FinishText(bool commit) noexcept {
    if (!textEdit_) return true;
    if (composingText_) return false;
    if (commit) {
        wchar_t text[kTextLimit + 1]{};
        const int length = GetWindowTextW(textEdit_, text, static_cast<int>(std::size(text)));
        if (length) {
            Annotation mark = MakeMark(draft_.first);
            mark.tool = EditTool::Text;
            mark.id = draft_.id;
            mark.color = draft_.color;
            mark.clip = draft_.clip;
            mark.textSize = draft_.textSize;
            try {
                mark.text.assign(text, static_cast<std::size_t>(length));
            } catch (...) {
                Status(L"无法读取文字，请重试。");
                return false;
            }
            const auto* old = mark.id ? history_.Find(mark.id) : nullptr;
            const bool unchanged = old && old->text == mark.text && old->textSize == mark.textSize &&
                                   old->color == mark.color;
            const auto result = unchanged ? S_FALSE : mark.id ? history_.Replace(*frame_, std::move(mark), L"修改文字")
                                                                : history_.Commit(*frame_, std::move(mark));
            if (FAILED(result)) {
                Status(L"无法应用文字，请重试。");
                return false;
            }
        } else if (draft_.id && FAILED(history_.Remove(*frame_, draft_.id))) {
            Status(L"无法删除文字，原标注已保留。");
            return false;
        }
    }
    if (draft_.id) selectedId_ = 0;
    objectPreview_.clear();
    DestroyWindow(std::exchange(textEdit_, nullptr));
    textFont_.reset();
    draft_ = {};
    composingText_ = false;
    paletteOpen_ = false;
    status_ = nullptr;
    SetFocus(window_);
    LayoutPanel();
    RepaintSelection(selection_);
    return true;
}

LRESULT CALLBACK SelectionOverlay::TextProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
                                           UINT_PTR id, DWORD_PTR data) noexcept {
    auto& self = *reinterpret_cast<SelectionOverlay*>(data);
    if (message == WM_IME_STARTCOMPOSITION) self.composingText_ = true;
    if (message == WM_IME_ENDCOMPOSITION) {
        self.composingText_ = false;
        self.LayoutText();
    }
    if (message == WM_KEYDOWN && !self.composingText_) {
        if (wparam == VK_ESCAPE) {
            self.FinishText(false);
            return 0;
        }
        if (wparam == VK_RETURN && CurrentModifiers() == MOD_CONTROL) {
            self.FinishText(true);
            return 0;
        }
    }
    if (message == WM_NCDESTROY) RemoveWindowSubclass(window, TextProc, id);
    return DefSubclassProc(window, message, wparam, lparam);
}

RECT SelectionOverlay::ToClient(RECT rect) const noexcept {
    if (editorMode_) return viewport_.ToClient(rect);
    if (!IsRectEmpty(&rect)) OffsetRect(&rect, -frame_->bounds.left, -frame_->bounds.top);
    return rect;
}

ToolbarArea SelectionOverlay::DimensionScreen() const noexcept {
    const HMONITOR monitor = MonitorFromPoint({selection_.left, selection_.top}, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    RECT bounds{};
    if (!GetMonitorInfoW(monitor, &info) || !IntersectRect(&bounds, &info.rcMonitor, &frame_->bounds)) {
        bounds = frame_->bounds;
    }
    return {ToClient(bounds), ScreenDpi(monitor, window_)};
}

void SelectionOverlay::LayoutPanel() noexcept {
    if (editorMode_) { LayoutEditor(); return; }
    if (closing_ || busy_ || (drag_ != Drag::None && drag_ != Drag::Toolbar) || !window_) return;
    if (toolbarHidden_) {
        toolbar_.Hide();
        LayoutText();
        if (!IsRectEmpty(&lens_)) UpdateLens(lensCursor_);
        return;
    }
    const bool selected = !IsRectEmpty(&selection_);
    const HMONITOR monitor = selected ? MonitorFromRect(&selection_, MONITOR_DEFAULTTONEAREST)
                                      : MonitorFromPoint(anchor_, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    RECT work{};
    if (!GetMonitorInfoW(monitor, &info) || !IntersectRect(&work, &info.rcWork, &frame_->bounds)) work = frame_->bounds;
    dpi_ = ScreenDpi(monitor, window_);
    toolbar_.HistoryTips(history_.UndoLabel(), history_.RedoLabel());
    ToolbarView view{VisibleTool(), style_, history_.can_undo(), history_.can_redo() && !textEdit_, paletteOpen_};
    view.magnifier = magnifier_;
    view.snapWindow = snapWindow_;
    view.reuseArea = !IsRectEmpty(&lastArea_);
    const ToolbarArea area{ToClient(work), dpi_};
    toolbar_.Layout(area, selected ? DimensionScreen() : area, ToClient(selection_), view, status_);
    if (!IsRectEmpty(&lens_)) UpdateLens(lensCursor_);
    LayoutText();
}

void SelectionOverlay::Status(const wchar_t* text) noexcept {
    status_ = text;
    LayoutPanel();
}

void SelectionOverlay::RepaintSelection(const RECT& previous, bool contentChanged) noexcept {
    if (editorMode_) {
        if (contentChanged) {
            overviewImage_ = {};
            if (!IsRectEmpty(&overview_)) InvalidateRect(window_, &overview_, FALSE);
        }
        InvalidateRect(window_, &viewport_.canvas, FALSE);
        return;
    }
    RECT changed{};
    if (UnionRect(&changed, &previous, &selection_)) {
        changed = ToClient(changed);
        InflateRect(&changed, Dip(8, dpi_), Dip(8, dpi_));
        InvalidateRect(window_, &changed, FALSE);
    }
}

RECT SelectionOverlay::MosaicDraftArea() const noexcept {
    return SelectionRect(draft_.first, draft_.last, draft_.clip);
}

void SelectionOverlay::InvalidateMosaicDraft() const noexcept {
    const RECT area = ToClient(MosaicDraftArea());
    if (!IsRectEmpty(&area)) InvalidateRect(window_, &area, FALSE);
}

void SelectionOverlay::PaintDraft(HDC dc) const noexcept {
    if (draft_.tool == EditTool::Mosaic) {
        const RECT area = MosaicDraftArea();
        const RECT client = ToClient(area);
        if (IsRectEmpty(&client) || !RectVisible(dc, &client)) return;
        Image preview;
        if (history_.RenderMosaicDraft(*frame_, area, preview) == S_OK) {
            DrawImage(dc, preview, client);
            return;
        }
    }
    if (editorMode_) {
        const int saved = SaveDC(dc);
        const auto origin = viewport_.Origin();
        SetGraphicsMode(dc, GM_ADVANCED);
        // 草稿以原图像素绘制。先在世界变换中减去缩放后的保留区起点，再平移到画布。
        const XFORM transform{static_cast<FLOAT>(viewport_.zoom), 0, 0, static_cast<FLOAT>(viewport_.zoom),
                              static_cast<FLOAT>(origin.x - viewport_.sourceOrigin.x * viewport_.zoom),
                              static_cast<FLOAT>(origin.y - viewport_.sourceOrigin.y * viewport_.zoom)};
        SetWorldTransform(dc, &transform);
        DrawAnnotationDraft(dc, draft_, {0, 0});
        if (saved) RestoreDC(dc, saved);
    } else DrawAnnotationDraft(dc, draft_, {frame_->bounds.left, frame_->bounds.top});
}

void SelectionOverlay::Paint() noexcept {
    PAINTSTRUCT paint{};
    HDC target = BeginPaint(window_, &paint);
    if (!target || !frame_) {
        EndPaint(window_, &paint);
        return;
    }
    {
        // 底图及工具栏最后只提交一次，避免屏幕先看到灰色/暗色背景再看到标签。
        BufferedPaint drawing(paintBuffer_, target, paint.rcPaint);
        if (editorMode_) PaintEditor(drawing.dc());
        else PaintSelection(drawing.dc());
    }
    EndPaint(window_, &paint);
}

void SelectionOverlay::PaintSelection(HDC dc) const noexcept {
    const RECT canvas{0, 0, dark_.width(), dark_.height()};
    // 拖动工具栏不会更改画布交互状态。局部重绘必须与拖动前保持相同的窗口高亮和选区抓手。
    const bool stationary = drag_ == Drag::None || drag_ == Drag::Toolbar;
    const bool hovering = IsRectEmpty(&selection_) && !IsRectEmpty(&hoverWindow_) && stationary;
    const RECT selected = ToClient(hovering ? hoverWindow_ : selection_);
    const bool hasSelection = !IsRectEmpty(&selected);
    if (const int saved = SaveDC(dc)) {
        if (hasSelection) ExcludeClipRect(dc, selected.left, selected.top, selected.right, selected.bottom);
        DrawImage(dc, dark_, canvas);
        RestoreDC(dc, saved);
    }
    if (hasSelection) {
        if (const int saved = SaveDC(dc)) {
            IntersectClipRect(dc, selected.left, selected.top, selected.right, selected.bottom);
            DrawImage(dc, frame_->image, canvas);
            for (const auto blocks : {history_.patches(), ObjectPatches()}) {
                for (const auto& patch : blocks) {
                    const auto box = ToClient(patch.bounds);
                    if (RectVisible(dc, &box)) DrawImage(dc, patch.image, box);
                }
            }
            if (drag_ == Drag::Mark || (textEdit_ && !draft_.id && !draft_.text.empty())) PaintDraft(dc);
            if (selectedId_) PaintObject(dc);
            RestoreDC(dc, saved);
        }
        Border(dc, selected, kAccent);
        if (!hovering && tool_ == EditTool::Select && stationary && !busy_) {
            const int radius = Dip(3, dpi_);
            const LONG midX = selected.left + (selected.right - selected.left) / 2;
            const LONG midY = selected.top + (selected.bottom - selected.top) / 2;
            const POINT handles[]{{selected.left, selected.top}, {midX, selected.top}, {selected.right - 1, selected.top},
                {selected.left, midY}, {selected.right - 1, midY}, {selected.left, selected.bottom - 1},
                {midX, selected.bottom - 1}, {selected.right - 1, selected.bottom - 1}};
            for (const auto point : handles) {
                const RECT grip{point.x - radius, point.y - radius, point.x + radius + 1, point.y + radius + 1};
                Fill(dc, grip, kAccent);
                Border(dc, grip, kGripBorder);
            }
        }
    }
    toolbar_.Paint(dc);
    PaintLens(dc);
}

}  // namespace picolet
