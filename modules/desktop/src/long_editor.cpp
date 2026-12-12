#include <picolet/desktop/overlay.h>

#include <objidl.h>
#include <shellscalingapi.h>
#include <gdiplus.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cwchar>

namespace picolet {
namespace {
constexpr COLORREF kEditorAccent = RGB(0, 139, 110);
constexpr int kOverviewGripWidth = 20;

void FillEditor(HDC dc, const RECT& rect, COLORREF color) noexcept {
    SetDCBrushColor(dc, color);
    FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}

// bounds 使用父窗口客户区物理坐标；工具状态变化不一定改变布局，实际几何不变时不移动控件。
void PlaceEditorControl(HWND control, RECT bounds) noexcept {
    RECT previous{};
    if (GetWindowRect(control, &previous)) {
        MapWindowPoints(nullptr, GetParent(control), reinterpret_cast<POINT*>(&previous), 2);
        if (EqualRect(&previous, &bounds)) return;
    }
    SetWindowPos(control, nullptr, bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top,
                 SWP_NOZORDER | SWP_NOACTIVATE);
}
}

HRESULT SelectionOverlay::OpenEditor(HINSTANCE instance, HWND owner, const DesktopFrame& frame, RECT anchor,
    const ShortcutBindings& shortcuts, AnnotationHistory&& history, bool partial) noexcept {
    if (frame.image.empty() || frame.bounds.left || frame.bounds.top ||
        frame.bounds.right != frame.image.width() || frame.bounds.bottom != frame.image.height()) return E_INVALIDARG;
    editorMode_ = true;
    suspended_ = false;
    owner_ = owner;
    frame_ = &frame;
    shortcuts_ = shortcuts;
    selection_ = frame.bounds;
    tool_ = EditTool::Select;
    drag_ = Drag::None;
    activated_ = invalidated_ = pending_ = busy_ = closing_ = composingText_ = paletteOpen_ = false;
    status_ = partial ? L"仅保留已截部分，请检查内容是否完整" : nullptr;
    cropping_ = false;
    cropPreview_ = {};
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    const auto screen = MonitorFromRect(&anchor, MONITOR_DEFAULTTONEAREST);
    if (!GetMonitorInfoW(screen, &monitor)) return E_FAIL;
    const RECT work = monitor.rcWork;
    // 极高缩放下为折叠工具栏、色板和正文预留空间，同时不超出目标显示器工作区。
    UINT vertical = 0;
    if (FAILED(GetDpiForMonitor(screen, MDT_EFFECTIVE_DPI, &dpi_, &vertical)) || dpi_ == 0)
        dpi_ = USER_DEFAULT_SCREEN_DPI;
    const int width = std::min<LONG>(work.right - work.left, std::max(1200, Dip(600, dpi_)));
    const int height = std::min<LONG>(work.bottom - work.top, std::max(850, Dip(425, dpi_)));
    const HWND window = CreateWindowExW(WS_EX_APPWINDOW, L"Picolet.SelectionOverlay",
        partial ? L"Picolet 长图编辑 · 仅保留已截部分" : L"Picolet 长图编辑",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN | WS_HSCROLL | WS_VSCROLL,
        work.left + (work.right - work.left - width) / 2, work.top + (work.bottom - work.top - height) / 2,
        width, height, owner, nullptr, instance, this);
    if (!window || !toolbar_.Create(window, instance, shortcuts) || !CreateEditorControls(instance)) {
        Close();
        return E_FAIL;
    }
    dpi_ = GetDpiForWindow(window);
    history_ = std::move(history);
    viewport_ = {};
    viewport_.SetSourceBounds(selection_);
    LayoutEditor();
    viewport_.FitWidth();
    UpdateScrollbars();
    ShowWindow(window, SW_SHOW);
    SetForegroundWindow(window);
    SetFocus(window);
    return S_OK;
}

bool SelectionOverlay::CreateEditorControls(HINSTANCE instance) noexcept {
    const auto button = [&](const wchar_t* label, bool visible) {
        return CreateWindowExW(0, L"BUTTON", label, WS_CHILD | WS_TABSTOP | (visible ? WS_VISIBLE : 0),
                              0, 0, 1, 1, window_, nullptr, instance, nullptr);
    };
    fitButton_ = button(L"适应宽度", true);
    actualButton_ = button(L"100%", true);
    cropButton_ = button(L"裁剪长度", true);
    applyCropButton_ = button(L"应用裁剪", false);
    cancelCropButton_ = button(L"取消裁剪", false);
    resetCropButton_ = button(L"恢复整图", false);
    cropSizeLabel_ = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | SS_CENTER | SS_CENTERIMAGE,
                                    0, 0, 1, 1, window_, nullptr, instance, nullptr);
    return fitButton_ && actualButton_ && cropButton_ && applyCropButton_ && cancelCropButton_ &&
           resetCropButton_ && cropSizeLabel_;
}

bool SelectionOverlay::IsEditorButton(HWND button) const noexcept {
    return editorMode_ && button && (button == fitButton_ || button == actualButton_ || button == cropButton_ ||
           button == applyCropButton_ || button == cancelCropButton_ || button == resetCropButton_);
}

void SelectionOverlay::PressEditorButton(HWND button) noexcept {
    if (busy_ || pending_ || drag_ != Drag::None) return;
    if (button == fitButton_ || button == actualButton_) {
        if (!ChangeView()) return;
        const auto before = viewport_;
        if (button == fitButton_) viewport_.FitWidth();
        else viewport_.ZoomAt(1.0, {viewport_.canvas.left, viewport_.canvas.top});
        RefreshEditorView(before);
    } else if (button == cropButton_) {
        BeginCrop();
    } else if (cropping_) {
        if (button == resetCropButton_) SetCropPreview(frame_->bounds);
        else EndCrop(button == applyCropButton_);
    }
}

POINT SelectionOverlay::ClientCursor() const noexcept {
    POINT point{};
    GetCursorPos(&point);
    ScreenToClient(window_, &point);
    return point;
}

bool SelectionOverlay::ChangeView() noexcept {
    if (composingText_) return false;
    return FinishText(true);
}

void SelectionOverlay::LayoutEditor() noexcept {
    if (!window_ || !frame_ || !fitButton_ || closing_ || busy_) return;
    if (IsCropDrag()) FinishCropDrag(false);
    const auto oldCanvas = viewport_.canvas;
    const auto oldOverview = overview_;
    RECT client{};
    GetClientRect(window_, &client);
    if (IsRectEmpty(&client)) return;
    const int sidebar = Dip(164, dpi_), gap = Dip(10, dpi_);
    if (!editorFont_ || editorFontDpi_ != dpi_) {
        editorFont_.reset(CreateUiFont(dpi_));
        editorFontDpi_ = dpi_;
        for (const auto control : {fitButton_, actualButton_, cropButton_, applyCropButton_,
                                   cancelCropButton_, resetCropButton_, cropSizeLabel_})
            if (editorFont_) SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(editorFont_.get()), TRUE);
    }
    const ToolbarArea area{{gap, 0, std::max<LONG>(gap + 1, client.right - sidebar), client.bottom}, dpi_};
    const int buttonHeight = Dip(28, dpi_);
    LONG headerBottom = gap + buttonHeight;
    if (cropping_) {
        const LONG width = std::max(1L, std::min<LONG>(Dip(100, dpi_), (area.bounds.right - 3 * gap) / 3));
        LONG left = gap;
        for (const auto control : {applyCropButton_, cancelCropButton_, resetCropButton_}) {
            PlaceEditorControl(control, {left, gap, left + width, headerBottom});
            left += width + gap;
        }
    } else if (toolbarHidden_) {
        toolbar_.Hide();
        headerBottom = 0;
    } else {
        toolbar_.HistoryTips(history_.UndoLabel(), history_.RedoLabel());
        ToolbarView view{VisibleTool(), style_, history_.can_undo(), history_.can_redo() && !textEdit_, paletteOpen_, true,
                               viewport_.image};
        view.magnifier = magnifier_;
        toolbar_.Layout(area, area, {0, 0, 1, 1}, view, status_);
        headerBottom = toolbar_.Bottom();
    }
    viewport_.canvas = {gap, std::min<LONG>(client.bottom - 1, headerBottom + gap),
                        area.bounds.right, std::max<LONG>(gap + 1, client.bottom - gap)};
    if (viewport_.canvas.bottom <= viewport_.canvas.top) viewport_.canvas.bottom = viewport_.canvas.top + 1;
    viewport_.Clamp();
    const int sideX = client.right - sidebar + gap;
    PlaceEditorControl(fitButton_, {sideX, gap, client.right - gap, gap + buttonHeight});
    const LONG actualY = gap + Dip(36, dpi_);
    PlaceEditorControl(actualButton_, {sideX, actualY, client.right - gap, actualY + buttonHeight});
    const LONG cropY = gap + Dip(72, dpi_);
    const RECT cropControl{sideX, cropY, client.right - gap, cropY + buttonHeight};
    PlaceEditorControl(cropButton_, cropControl);
    PlaceEditorControl(cropSizeLabel_, cropControl);
    const int grip = cropping_ ? Dip(kOverviewGripWidth, dpi_) : 0;
    const RECT space{sideX + grip, Dip(146, dpi_), client.right - gap - grip, client.bottom - gap};
    overview_ = FitImage(viewport_.image, space);
    if (overview_.right - overview_.left != oldOverview.right - oldOverview.left ||
        overview_.bottom - overview_.top != oldOverview.bottom - oldOverview.top) overviewImage_ = {};
    LayoutText();
    if (!IsRectEmpty(&lens_)) UpdateLens(lensCursor_);
    UpdateScrollbars();
    if (!EqualRect(&oldCanvas, &viewport_.canvas) || !EqualRect(&oldOverview, &overview_))
        InvalidateRect(window_, nullptr, FALSE);
}

void SelectionOverlay::BeginCrop() noexcept {
    if (cropping_ || !ChangeView()) return;
    selectedId_ = 0;
    cropping_ = true;
    paletteOpen_ = false;
    status_ = nullptr;
    SetCropPreview(selection_);
    RefreshCropMode();
}

void SelectionOverlay::EndCrop(bool apply) noexcept {
    if (!cropping_) return;
    if (drag_ != Drag::None) AbortDrag();
    if (apply) {
        const bool restore = EqualRect(&cropPreview_, &frame_->bounds);
        if (FAILED(history_.CommitCrop(selection_, cropPreview_, restore))) {
            SetWindowTextW(cropSizeLabel_, L"内存不足，请重试");
            return;
        }
        selection_ = cropPreview_;
    }
    cropping_ = false;
    cropPreview_ = {};
    RefreshCropMode();
}

void SelectionOverlay::RefreshCropMode() noexcept {
    viewport_.SetSourceBounds(cropping_ ? frame_->bounds : selection_);
    overviewImage_ = {};
    if (cropping_) toolbar_.Hide();
    LayoutEditor();
    ShowWindow(cropButton_, cropping_ ? SW_HIDE : SW_SHOWNA);
    for (const auto control : {applyCropButton_, cancelCropButton_, resetCropButton_, cropSizeLabel_})
        ShowWindow(control, cropping_ ? SW_SHOWNA : SW_HIDE);
    InvalidateRect(window_, nullptr, FALSE);
    if (IsWindowVisible(window_)) SetFocus(window_);
    RefreshCursor();
}

void SelectionOverlay::SetCropPreview(const RECT& bounds) noexcept {
    if (EqualRect(&cropPreview_, &bounds)) return;
    cropPreview_ = bounds;
    wchar_t size[48]{};
    std::swprintf(size, std::size(size), L"保留 %ld × %ld 像素", bounds.right - bounds.left, bounds.bottom - bounds.top);
    SetWindowTextW(cropSizeLabel_, size);
    InvalidateRect(window_, &viewport_.canvas, FALSE);
    if (!IsRectEmpty(&overview_)) {
        auto preview = overview_;
        InflateRect(&preview, Dip(kOverviewGripWidth, dpi_), Dip(6, dpi_) + 1);
        InvalidateRect(window_, &preview, FALSE);
    }
}

SelectionOverlay::CropGuides SelectionOverlay::CropGeometry(bool overview) const noexcept {
    CropGuides guides;
    if (!cropping_) return guides;
    if (overview) {
        if (IsRectEmpty(&overview_)) return guides;
        guides.image = overview_;
        const LONG height = overview_.bottom - overview_.top;
        guides.top = overview_.top + MulDiv(cropPreview_.top - viewport_.sourceOrigin.y, height, viewport_.image.cy);
        guides.bottom = overview_.top + MulDiv(cropPreview_.bottom - viewport_.sourceOrigin.y, height, viewport_.image.cy);
    } else {
        const auto image = viewport_.ToClient(viewport_.SourceBounds());
        if (!IntersectRect(&guides.image, &image, &viewport_.canvas)) return guides;
        const auto crop = viewport_.ToClient(cropPreview_);
        guides.top = crop.top;
        guides.bottom = crop.bottom;
    }

    const LONG gripHalf = Dip(6, dpi_);
    const auto grip = [&](LONG y, LONG x, LONG width) {
        if (y < guides.image.top || y > guides.image.bottom) return RECT{};
        RECT area{x, y - gripHalf, x + width, y + gripHalf + 1};
        if (!overview) IntersectRect(&area, &area, &viewport_.canvas);
        return area;
    };
    if (overview) {
        // 超长图的两个边界可能显示在同一像素行，两侧的拖柄仍各自可用。
        const LONG width = Dip(kOverviewGripWidth, dpi_);
        guides.topGrip = grip(guides.top, overview_.left - width, width);
        guides.bottomGrip = grip(guides.bottom, overview_.right, width);
    } else {
        const LONG imageWidth = guides.image.right - guides.image.left;
        const LONG width = std::clamp(imageWidth / 3, 1L, static_cast<LONG>(Dip(36, dpi_)));
        const LONG inset = (imageWidth - width) / 4;
        guides.topGrip = grip(guides.top, guides.image.left + inset, width);
        guides.bottomGrip = grip(guides.bottom, guides.image.right - inset - width, width);
    }
    return guides;
}

SelectionOverlay::CropHit SelectionOverlay::HitCropGrip(POINT client) const noexcept {
    const auto preview = CropGeometry(true);
    if (PtInRect(&preview.topGrip, client)) return {Drag::CropTop, true};
    if (PtInRect(&preview.bottomGrip, client)) return {Drag::CropBottom, true};
    const auto canvas = CropGeometry(false);
    if (PtInRect(&canvas.topGrip, client)) return {Drag::CropTop, false};
    if (PtInRect(&canvas.bottomGrip, client)) return {Drag::CropBottom, false};
    if (!PtInRect(&canvas.image, client)) return {};

    const LONG tolerance = Dip(5, dpi_);
    const LONG top = IsRectEmpty(&canvas.topGrip) ? tolerance + 1 : std::abs(client.y - canvas.top);
    const LONG bottom = IsRectEmpty(&canvas.bottomGrip) ? tolerance + 1 : std::abs(client.y - canvas.bottom);
    if (top <= tolerance && top <= bottom) return {Drag::CropTop, false};
    if (bottom <= tolerance) return {Drag::CropBottom, false};
    return {};
}

bool SelectionOverlay::IsCropDrag() const noexcept {
    return drag_ == Drag::CropTop || drag_ == Drag::CropBottom;
}

void SelectionOverlay::BeginCropDrag(CropHit hit, LONG clientY) noexcept {
    drag_ = hit.edge;
    cropOverviewDrag_ = hit.overview;
    cropDragStart_ = cropPreview_;
    cropDragY_ = clientY;
    SetFocus(window_);
    SetCapture(window_);
    if (GetCapture() != window_) FinishCropDrag(false);
    else SetCursor(LoadCursorW(nullptr, IDC_SIZENS));
}

void SelectionOverlay::UpdateCropDrag(LONG clientY) noexcept {
    const double rowsPerPixel = cropOverviewDrag_ ?
        double(viewport_.image.cy) / (overview_.bottom - overview_.top) : 1.0 / viewport_.zoom;
    const double delta = (double(clientY) - cropDragY_) * rowsPerPixel;
    RECT next = cropDragStart_;
    if (drag_ == Drag::CropTop)
        next.top = std::lround(std::clamp(next.top + delta, double(frame_->bounds.top), double(next.bottom - 1)));
    else
        next.bottom = std::lround(std::clamp(next.bottom + delta, double(next.top + 1), double(frame_->bounds.bottom)));
    SetCropPreview(next);
}

void SelectionOverlay::FinishCropDrag(bool commit) noexcept {
    const auto edge = std::exchange(drag_, Drag::None);
    if (GetCapture() == window_) ReleaseCapture();
    if (!commit) SetCropPreview(cropDragStart_);
    else if (cropOverviewDrag_) CenterDocumentRow(edge == Drag::CropTop ? cropPreview_.top : cropPreview_.bottom);
    RefreshCursor();
}

void SelectionOverlay::CenterDocumentRow(double row) noexcept {
    const auto before = viewport_;
    viewport_.scrollY = (row - viewport_.sourceOrigin.y) * viewport_.zoom -
                       (viewport_.canvas.bottom - viewport_.canvas.top) / 2.0;
    viewport_.Clamp();
    RefreshEditorView(before);
}

void SelectionOverlay::UpdateScrollbars() noexcept {
    if (!editorMode_ || !window_ || !frame_) return;
    for (const int bar : {SB_HORZ, SB_VERT}) {
        const bool vertical = bar == SB_VERT;
        SCROLLINFO info{};
        info.cbSize = sizeof(info);
        info.fMask = SIF_RANGE | SIF_PAGE | SIF_POS | SIF_DISABLENOSCROLL;
        info.nMax = std::max(0, static_cast<int>(std::ceil((vertical ? viewport_.image.cy : viewport_.image.cx) * viewport_.zoom)) - 1);
        info.nPage = static_cast<UINT>(std::max(1L, vertical ? viewport_.canvas.bottom - viewport_.canvas.top : viewport_.canvas.right - viewport_.canvas.left));
        info.nPos = static_cast<int>(vertical ? viewport_.scrollY : viewport_.scrollX);
        SCROLLINFO previous{};
        previous.cbSize = sizeof(previous);
        previous.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
        if (!GetScrollInfo(window_, bar, &previous) || previous.nMin != info.nMin || previous.nMax != info.nMax ||
            previous.nPage != info.nPage || previous.nPos != info.nPos) SetScrollInfo(window_, bar, &info, TRUE);
    }
}

void SelectionOverlay::ScrollEditor(int bar, UINT command) noexcept {
    if (busy_ || pending_ || drag_ != Drag::None || !ChangeView()) return;
    const auto before = viewport_;
    SCROLLINFO info{};
    info.cbSize = sizeof(info);
    info.fMask = SIF_ALL;
    GetScrollInfo(window_, bar, &info);
    double& position = bar == SB_VERT ? viewport_.scrollY : viewport_.scrollX;
    switch (command) {
    case SB_LINEUP: position -= Dip(30, dpi_); break;
    case SB_LINEDOWN: position += Dip(30, dpi_); break;
    case SB_PAGEUP: position -= info.nPage * 0.9; break;
    case SB_PAGEDOWN: position += info.nPage * 0.9; break;
    case SB_THUMBTRACK: case SB_THUMBPOSITION: position = info.nTrackPos; break;
    case SB_TOP: position = 0; break;
    case SB_BOTTOM: position = info.nMax; break;
    default: return;
    }
    viewport_.Clamp();
    RefreshEditorView(before);
}

RECT SelectionOverlay::OverviewPosition(const ImageViewport& view) const noexcept {
    if (IsRectEmpty(&overview_) || !view.image.cx || !view.image.cy) return {};
    RECT visible = view.Visible();
    OffsetRect(&visible, -view.sourceOrigin.x, -view.sourceOrigin.y);
    const LONG width = overview_.right - overview_.left, height = overview_.bottom - overview_.top;
    RECT box{overview_.left + MulDiv(visible.left, width, view.image.cx),
             overview_.top + MulDiv(visible.top, height, view.image.cy),
             overview_.left + MulDiv(visible.right, width, view.image.cx),
             overview_.top + MulDiv(visible.bottom, height, view.image.cy)};
    box.bottom = std::min(overview_.bottom, std::max(box.top + 2, box.bottom));
    return box;
}

RECT SelectionOverlay::ZoomLabel() const noexcept {
    RECT client{};
    GetClientRect(window_, &client);
    return {client.right - Dip(154, dpi_), Dip(116, dpi_), client.right - Dip(10, dpi_), Dip(136, dpi_)};
}

void SelectionOverlay::RefreshEditorView(const ImageViewport& before) noexcept {
    if (before.scrollX == viewport_.scrollX && before.scrollY == viewport_.scrollY && before.zoom == viewport_.zoom) return;
    UpdateScrollbars();
    if (!IsRectEmpty(&lens_)) UpdateLens(lensCursor_);
    InvalidateRect(window_, &viewport_.canvas, FALSE);
    const auto previous = OverviewPosition(before), current = OverviewPosition(viewport_);
    // 分别提交新旧矩形，保留不相交区域的系统裁剪，不把两者之间的静态区域也标记为脏。
    if (!EqualRect(&previous, &current)) {
        if (!IsRectEmpty(&previous)) InvalidateRect(window_, &previous, FALSE);
        if (!IsRectEmpty(&current)) InvalidateRect(window_, &current, FALSE);
    }
    if (before.zoom != viewport_.zoom) {
        const auto label = ZoomLabel();
        InvalidateRect(window_, &label, FALSE);
    }
}

void SelectionOverlay::DrawDocumentImage(HDC dc, const Image& image, RECT bounds) const noexcept {
    RECT visible{}, area = viewport_.Visible();
    if (image.empty() || !IntersectRect(&visible, &area, &bounds)) return;
    RECT source = visible;
    OffsetRect(&source, -bounds.left, -bounds.top);
    DrawImageSection(dc, image, source, viewport_.ToClient(visible));
}

void SelectionOverlay::PaintCropGuides(HDC dc, bool overview) const noexcept {
    const auto guides = CropGeometry(overview);
    const auto& image = guides.image;
    if (IsRectEmpty(&image)) return;
    const LONG top = std::clamp(guides.top, image.top, image.bottom);
    const LONG bottom = std::clamp(guides.bottom, image.top, image.bottom);
    const LONG width = image.right - image.left;
    {
        Gdiplus::Graphics graphics(dc);
        const Gdiplus::SolidBrush shade(Gdiplus::Color(118, 0, 0, 0));
        if (top > image.top)
            graphics.FillRectangle(&shade, Gdiplus::Rect(image.left, image.top, width, top - image.top));
        if (bottom < image.bottom)
            graphics.FillRectangle(&shade, Gdiplus::Rect(image.left, bottom, width, image.bottom - bottom));
    }
    const auto paintGrip = [&](LONG y, const RECT& grip) {
        if (IsRectEmpty(&grip)) return;
        const LONG thickness = std::min<LONG>(Dip(2, dpi_), image.bottom - image.top);
        const LONG line = std::clamp(y, image.top, image.bottom - thickness);
        FillEditor(dc, {image.left, line, image.right, line + thickness}, kEditorAccent);
        FillEditor(dc, grip, kEditorAccent);
        const LONG inset = (grip.right - grip.left) / 4;
        const LONG middle = grip.top + (grip.bottom - grip.top - 1) / 2;
        FillEditor(dc, {grip.left + inset, middle, grip.right - inset, middle + 1}, RGB(255, 255, 255));
    };
    paintGrip(guides.top, guides.topGrip);
    paintGrip(guides.bottom, guides.bottomGrip);
}

void SelectionOverlay::PaintEditor(HDC dc) noexcept {
    RECT client{};
    GetClientRect(window_, &client);
    FillEditor(dc, client, RGB(240, 242, 245));
    if (RectVisible(dc, &viewport_.canvas)) {
        const int saved = SaveDC(dc);
        if (saved) {
            IntersectClipRect(dc, viewport_.canvas.left, viewport_.canvas.top, viewport_.canvas.right, viewport_.canvas.bottom);
            SetStretchBltMode(dc, HALFTONE);
            SetBrushOrgEx(dc, 0, 0, nullptr);
            DrawDocumentImage(dc, frame_->image, frame_->bounds);
            // 两组分块分别对应已提交图层和当前局部编辑。离屏区域不做缩放或内存复制。
            for (const auto blocks : {history_.patches(), ObjectPatches()})
                for (const auto& patch : blocks) DrawDocumentImage(dc, patch.image, patch.bounds);
            if (drag_ == Drag::Mark || (textEdit_ && !draft_.id && !draft_.text.empty())) PaintDraft(dc);
            if (selectedId_) PaintObject(dc);
            if (cropping_) PaintCropGuides(dc, false);
            RestoreDC(dc, saved);
        }
    }
    if (!IsRectEmpty(&overview_) && RectVisible(dc, &overview_)) {
        if (overviewImage_.empty() && SUCCEEDED(overviewImage_.Resize(overview_.right - overview_.left, overview_.bottom - overview_.top))) {
            for (int y = 0; y < overviewImage_.height(); ++y) {
                const LONG row = viewport_.sourceOrigin.y +
                    static_cast<LONG>(static_cast<std::int64_t>(y) * viewport_.image.cy / overviewImage_.height());
                for (int x = 0; x < overviewImage_.width(); ++x) {
                    const POINT point{viewport_.sourceOrigin.x +
                        static_cast<LONG>(static_cast<std::int64_t>(x) * viewport_.image.cx / overviewImage_.width()), row};
                    overviewImage_.pixels()[static_cast<std::size_t>(y) * overviewImage_.width() + x] =
                        history_.PixelAt(*frame_, point);
                }
            }
        }
        DrawImage(dc, overviewImage_, overview_);
        const auto box = OverviewPosition(viewport_);
        SetDCBrushColor(dc, kEditorAccent);
        FrameRect(dc, &box, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    }
    if (cropping_) PaintCropGuides(dc, true);
    wchar_t label[32]{};
    std::swprintf(label, std::size(label), L"缩放 %.0f%%", viewport_.zoom * 100);
    RECT text = ZoomLabel();
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(80, 85, 95));
    const auto oldFont = editorFont_ ? SelectObject(dc, editorFont_.get()) : nullptr;
    DrawTextW(dc, label, -1, &text, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
    if (oldFont) SelectObject(dc, oldFont);
    toolbar_.Paint(dc);
    PaintLens(dc);
}

}  // namespace picolet
