#include <picolet/desktop/overlay.h>

#include <algorithm>
#include <cmath>

namespace picolet {
namespace {

constexpr wchar_t kFixedPixels[] = L"这处标注已随长图转为像素，不能单独编辑。";
constexpr COLORREF kObjectColor = RGB(29, 91, 219);

// 鼠标容差由屏幕像素换算到原图坐标。缩小查看长图时，端点仍有足够大的点击范围。
int Reach(int dip, UINT dpi, double zoom) noexcept {
    return static_cast<int>(std::ceil(Dip(dip, dpi) / zoom));
}

bool HasEndpoints(const Annotation& mark) noexcept {
    return mark.tool == EditTool::Arrow || mark.tool == EditTool::Line;
}

bool Same(POINT a, POINT b) noexcept {
    return a.x == b.x && a.y == b.y;
}

// 选中已有笔画时只同步它实际使用的参数，避免选中文字后意外重置绘图线宽。
void ReadStyle(const Annotation& mark, ToolbarStyle& style) noexcept {
    if (mark.tool == EditTool::Mosaic || mark.tool == EditTool::Pixels) return;
    if (mark.tool == EditTool::Text || mark.tool == EditTool::Number) style.textSize = mark.textSize;
    else style.width = mark.width;
    if (mark.tool == EditTool::Rectangle || mark.tool == EditTool::Ellipse) style.filled = mark.filled;
    const auto color = std::find(kToolbarColors.begin(), kToolbarColors.end(), mark.color);
    if (color != kToolbarColors.end()) style.color = static_cast<std::size_t>(color - kToolbarColors.begin());
}

}  // namespace

EditTool SelectionOverlay::VisibleTool() const noexcept {
    if (textEdit_) return EditTool::Text;
    const auto* mark = selectedId_ ? history_.Find(selectedId_) : nullptr;
    return mark && mark->tool != EditTool::Pixels ? mark->tool : tool_;
}

bool SelectionOverlay::BeginObject(POINT point) noexcept {
    const auto zoom = editorMode_ ? viewport_.zoom : 1.0;
    const auto* mark = selectedId_ ? history_.Find(selectedId_) : nullptr;
    Drag operation = Drag::Object;
    if (!PtInRect(&selection_, point)) mark = nullptr;
    else {
        // 已选中对象的圆形端点在最上层。两枚端点很近时以鼠标距离决定拖哪一端。
        if (mark && HasEndpoints(*mark)) {
            const auto distance = [&](POINT p) { return std::hypot(double(p.x - point.x), double(p.y - point.y)); };
            const auto first = distance(mark->first), last = distance(mark->last);
            if (std::min(first, last) <= Reach(7, dpi_, zoom)) operation = first < last ? Drag::First : Drag::Last;
        }
        if (operation == Drag::Object) mark = history_.HitTest(point, Reach(4, dpi_, zoom));
    }
    if (!mark) {
        if (selectedId_) {
            selectedId_ = 0;
            paletteOpen_ = false;
            RepaintSelection(selection_, false);
        }
        return false;
    }
    selectedId_ = mark->id;
    tool_ = EditTool::Select;
    paletteOpen_ = false;
    RepaintSelection(selection_, false);
    if (mark->tool == EditTool::Pixels) {
        Status(kFixedPixels);
        return true;
    }
    ReadStyle(*mark, style_);
    try { draft_ = *mark; }
    catch (...) {
        draft_ = {};
        Status(L"内存不足，未开始移动标注。");
        return true;
    }
    status_ = nullptr;
    start_ = point;
    drag_ = operation;
    SetFocus(window_);
    if (!editorMode_) toolbar_.Hide();
    SetCapture(window_);
    if (GetCapture() != window_) EndObject(false);
    else SetCanvasCursor(point);
    return true;
}

void SelectionOverlay::UpdateObject(POINT point, bool shift) noexcept {
    const auto* original = history_.Find(selectedId_);
    if (!original || draft_.id != selectedId_) return;
    POINT delta{point.x - start_.x, point.y - start_.y};
    if (drag_ == Drag::Object) {
        // 以开始拖动前的实际墨迹边界为基准。选区缩小后可能只剩部分笔画可见，
        // 此时允许把对象拖回选区，不让第一次鼠标移动就把另一轴的位置强行改变。
        const auto bounds = history_.Bounds(selectedId_);
        if (IsRectEmpty(&bounds)) return;
        delta.x = std::clamp(delta.x, std::min(0L, selection_.left - bounds.left),
                             std::max(0L, selection_.right - bounds.right));
        delta.y = std::clamp(delta.y, std::min(0L, selection_.top - bounds.top),
                             std::max(0L, selection_.bottom - bounds.bottom));
        const auto moved = [&](POINT p) -> POINT { return {p.x + delta.x, p.y + delta.y}; };
        if (Same(draft_.first, moved(original->first))) return;
        draft_.first = moved(original->first);
        draft_.last = moved(original->last);
        std::transform(original->path.begin(), original->path.end(), draft_.path.begin(), moved);
    } else if (drag_ == Drag::First || drag_ == Drag::Last) {
        // 保留鼠标按下点相对圆心的偏移，点一下抓手不会让箭头端点跳到鼠标位置。
        const auto anchor = drag_ == Drag::First ? original->first : original->last;
        auto& endpoint = drag_ == Drag::First ? draft_.first : draft_.last;
        POINT next{std::clamp(anchor.x + delta.x, selection_.left, selection_.right - 1),
                         std::clamp(anchor.y + delta.y, selection_.top, selection_.bottom - 1)};
        const auto fixed = drag_ == Drag::First ? draft_.last : draft_.first;
        if (shift && PtInRect(&selection_, fixed)) next = ConstrainMark(fixed, next, original->tool);
        if (Same(endpoint, next) || Same(next, fixed)) return;
        endpoint = next;
    } else return;
    draft_.clip = Same(draft_.first, original->first) && Same(draft_.last, original->last)
        ? original->clip : selection_;
    RepaintSelection(selection_, false);
}

void SelectionOverlay::EndObject(bool commit) noexcept {
    const auto operation = std::exchange(drag_, Drag::None);
    if (GetCapture() == window_) ReleaseCapture();
    const auto* original = history_.Find(selectedId_);
    bool changed = false;
    objectPreview_.clear();
    if (commit && original && draft_.id == selectedId_ &&
        (!Same(original->first, draft_.first) || !Same(original->last, draft_.last))) {
        const auto label = operation == Drag::Object ? L"移动标注" : L"调整端点";
        changed = history_.Replace(*frame_, std::move(draft_), label) == S_OK;
        if (!changed) status_ = L"无法移动标注，已保留原位置。";
    }
    draft_ = {};
    LayoutPanel();
    RepaintSelection(selection_, changed);
    RefreshCursor();
}

// 拖动和改字期间按原图层顺序替换，不把草稿再次画在成品最上层。每次只在实际绘制时
// 生成一次预览，鼠标移动不产生历史记录。临时图像不参与输出，也不进入已提交的缩略图。
std::span<const DesktopFrame> SelectionOverlay::ObjectPatches() const noexcept {
    const auto* original = draft_.id ? history_.Find(draft_.id) : nullptr;
    if (!original || (!textEdit_ && Same(original->first, draft_.first) && Same(original->last, draft_.last)))
        return {};
    objectPreview_.clear();
    if (history_.Preview(*frame_, draft_, objectPreview_) == S_OK) return objectPreview_;
    return {};
}

void SelectionOverlay::PaintObject(HDC dc) const noexcept {
    if (!selectedId_ || busy_ || cropping_ || textEdit_) return;
    const auto* mark = history_.Find(selectedId_);
    if (!mark) return;
    const bool moving = ObjectDragging();
    const auto& visible = moving ? draft_ : *mark;
    auto bounds = history_.Bounds(selectedId_);
    if (IsRectEmpty(&bounds)) return;
    if (moving) {
        OffsetRect(&bounds, visible.first.x - mark->first.x, visible.first.y - mark->first.y);
        // 若内存不足以重新合成多层图像，仅移动轮廓，避免把下层标注画到遮挡层上方。
    }
    const int saved = SaveDC(dc);
    if (!saved) return;
    // 选区使用绿色方形抓手，标注使用蓝色双线边框，直线和箭头仅在真实端点画圆柄。
    const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
    SetDCBrushColor(dc, kObjectColor);
    if (HasEndpoints(visible)) {
        SelectObject(dc, brush);
        SelectObject(dc, GetStockObject(DC_PEN));
        SetDCPenColor(dc, RGB(255, 255, 255));
        const int radius = Dip(5, dpi_);
        for (const auto p : {visible.first, visible.last}) {
            const auto cell = ToClient({p.x, p.y, p.x + 1, p.y + 1});
            const LONG x = (cell.left + cell.right) / 2, y = (cell.top + cell.bottom) / 2;
            Ellipse(dc, x - radius, y - radius, x + radius + 1, y + radius + 1);
        }
    } else {
        auto box = ToClient(bounds);
        InflateRect(&box, Dip(3, dpi_), Dip(3, dpi_));
        FrameRect(dc, &box, brush);
        InflateRect(&box, 1, 1);
        FrameRect(dc, &box, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
    }
    RestoreDC(dc, saved);
}

void SelectionOverlay::RemoveObject() noexcept {
    if (!selectedId_ || textEdit_ || drag_ != Drag::None) return;
    const auto result = history_.Remove(*frame_, selectedId_);
    if (result != S_OK) {
        Status(result == E_ACCESSDENIED ? kFixedPixels : L"无法删除标注，已保留原内容。");
        return;
    }
    selectedId_ = 0;
    paletteOpen_ = false;
    Status(nullptr);
    RepaintSelection(selection_);
}

void SelectionOverlay::ReorderObject(bool front) noexcept {
    if (!selectedId_ || textEdit_ || drag_ != Drag::None) return;
    const auto result = history_.Reorder(*frame_, selectedId_, front);
    if (result == S_FALSE) Status(front ? L"标注已在最上层。" : L"标注已在最下层。");
    else if (FAILED(result)) Status(result == E_ACCESSDENIED ? kFixedPixels : L"无法调整图层顺序，已保留原内容。");
    else {
        Status(nullptr);
        RepaintSelection(selection_);
    }
}

void SelectionOverlay::ApplyObjectStyle() noexcept {
    if (!selectedId_ || textEdit_ || drag_ != Drag::None) return;
    const auto* original = history_.Find(selectedId_);
    if (!original || original->tool == EditTool::Pixels || original->tool == EditTool::Mosaic) return;
    try {
        auto replacement = *original;
        replacement.color = kToolbarColors[style_.color];
        if (replacement.tool == EditTool::Text || replacement.tool == EditTool::Number) replacement.textSize = style_.textSize;
        else replacement.width = style_.width;
        if (replacement.tool == EditTool::Rectangle || replacement.tool == EditTool::Ellipse)
            replacement.filled = style_.filled;
        if (replacement.color == original->color && replacement.width == original->width &&
            replacement.textSize == original->textSize && replacement.filled == original->filled) return;
        if (history_.Replace(*frame_, std::move(replacement), L"修改标注样式") == S_OK) {
            Status(nullptr);
            RepaintSelection(selection_);
            return;
        }
    } catch (...) {}
    ReadStyle(*original, style_);
    Status(L"无法修改样式，已保留原标注。");
}

bool SelectionOverlay::ObjectMenu(POINT point) noexcept {
    if (cropping_ || textEdit_ || drag_ != Drag::None || !PtInRect(&selection_, point)) return false;
    const auto* mark = history_.HitTest(point, Reach(4, dpi_, editorMode_ ? viewport_.zoom : 1.0));
    if (!mark) return false;
    const auto cell = ToClient({point.x, point.y, point.x + 1, point.y + 1});
    POINT screen{cell.left, cell.top};
    ClientToScreen(window_, &screen);
    selectedId_ = mark->id;
    tool_ = EditTool::Select;
    paletteOpen_ = false;
    ReadStyle(*mark, style_);
    RepaintSelection(selection_, false);
    if (mark->tool == EditTool::Pixels) {
        Status(kFixedPixels);
        return true;
    }
    Status(nullptr);
    enum : UINT { Edit = 1, Front, Back, Remove };
    const MenuHandle menu(CreatePopupMenu());
    if (!menu || (mark->tool == EditTool::Text && !AppendMenuW(menu.get(), MF_STRING, Edit, L"编辑文字…")) ||
        !AppendMenuW(menu.get(), MF_STRING, Front, L"置于顶层") ||
        !AppendMenuW(menu.get(), MF_STRING, Back, L"置于底层") ||
        !AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr) ||
        !AppendMenuW(menu.get(), MF_STRING, Remove, L"删除\tDelete")) {
        Status(L"无法打开标注菜单，请重试。");
        return true;
    }
    const auto id = selectedId_;
    menuActive_ = true;
    const auto choice = TrackPopupMenuEx(menu.get(), TPM_RETURNCMD | TPM_RIGHTBUTTON, screen.x, screen.y, window_, nullptr);
    menuActive_ = false;
    // 菜单内部会分派窗口消息。显示配置变化或会话关闭后，不再使用打开菜单前的对象指针。
    const auto* current = history_.Find(id);
    if (closing_ || pending_ || !window_ || id != selectedId_ || !current) return true;
    switch (choice) {
    case Edit: BeginText(current->first, current); break;
    case Front: ReorderObject(true); break;
    case Back: ReorderObject(false); break;
    case Remove: RemoveObject(); break;
    }
    return true;
}

}  // namespace picolet
