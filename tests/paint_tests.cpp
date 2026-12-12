// 防闪烁回归：对真实 GDI 像素、窗口脏区域及生产绘制入口做检查，不依赖静态截图判断闪烁。
// 更新区测试窗口位于屏幕外且不激活，不注册热键、不安装输入钩子，不改变用户窗口或剪贴板。
#include <picolet/desktop/paint_buffer.h>
#include <picolet/desktop/overlay.h>
#include <picolet/desktop/long_capture.h>
#include <picolet/capture/png_export.h>
#include <picolet/resources/resources.h>

#include <objbase.h>
#include <gdiplus.h>
#include <windowsx.h>
#include <algorithm>
#include <array>
#include <cwchar>
#include <exception>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <thread>

using namespace picolet;
namespace {
void Check(bool passed, const char* message) {
    if (!passed) throw std::runtime_error(message);
}

using Region = UniqueHandle<HRGN, DeleteObject>;

// 生产工具栏会在切换颜色、调整笔宽等操作时记住偏好。独立桌面只隔离窗口和输入，
// 不能隔离注册表，因此在任何编辑窗口创建前，将本进程所有线程的 HKCU 指向本次测试子树。
// 仅接管成功新建的子键，保留原根键的独立句柄，以便异常退出时也只删除该子树。
class IsolatedPaintSettings {
public:
    IsolatedPaintSettings() : path_(L"Software\\Picolet_Paint_" + std::to_wstring(GetCurrentProcessId()) +
                                    L"_" + std::to_wstring(GetTickCount64())) {
        HKEY key = nullptr;
        Check(RegOpenCurrentUser(KEY_ALL_ACCESS, &key) == ERROR_SUCCESS, "无法打开绘制测试注册表根键");
        original_.reset(key);
        DWORD disposition = 0;
        Check(RegCreateKeyExW(original_.get(), path_.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr,
                              &key, &disposition) == ERROR_SUCCESS, "无法创建绘制测试设置");
        sandbox_.reset(key);
        Check(disposition == REG_CREATED_NEW_KEY, "绘制测试设置名称重复");
        if (RegOverridePredefKey(HKEY_CURRENT_USER, key) != ERROR_SUCCESS) {
            sandbox_.reset();
            RegDeleteTreeW(original_.get(), path_.c_str());
            throw std::runtime_error("无法隔离绘制测试设置");
        }
    }
    ~IsolatedPaintSettings() {
        RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
        sandbox_.reset();
        RegDeleteTreeW(original_.get(), path_.c_str());
    }
private:
    std::wstring path_;
    UniqueHandle<HKEY, RegCloseKey> original_, sandbox_;
};

// 测试目的 DC，直接读取 DIB 像素以验证提交前后及脏矩形外的画面。
class Surface {
public:
    Surface(int width, int height) : width_(width), height_(height), dc_(CreateCompatibleDC(nullptr)) {
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = width;
        info.bmiHeader.biHeight = -height;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void* pixels = nullptr;
        bitmap_.reset(CreateDIBSection(dc_.get(), &info, DIB_RGB_COLORS, &pixels, nullptr, 0));
        Check(bool(dc_) && bool(bitmap_) && pixels, "创建测试 DIB 失败");
        pixels_ = static_cast<std::uint32_t*>(pixels);
        old_ = SelectObject(dc_.get(), bitmap_.get());
        Fill(RGB(17, 35, 53));
    }
    ~Surface() { SelectObject(dc_.get(), old_); }
    HDC dc() const { return dc_.get(); }
    RECT bounds() const { return {0, 0, width_, height_}; }
    void Fill(COLORREF color) {
        const RECT area = bounds();
        SetDCBrushColor(dc(), color);
        FillRect(dc(), &area, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        GdiFlush();
    }
    std::uint32_t Pixel(int x, int y) const { return pixels_[static_cast<std::size_t>(y) * width_ + x] & 0xffffff; }
    // 只在子控件的当前位置绘制，不擦除它原先覆盖的内容。拖动测试会保留上一帧的位图，
    // 因而旧位置如果没有收到父窗口的重绘，按钮、滑块或文本就会像在屏幕上一样留下来。
    void DrawChildren(HWND window) const {
        // 父窗口采用 WS_CLIPCHILDREN，仅向它发送 PRF_CHILDREN 会漏掉编辑框和自绘按钮。
        // 按真实 Z 序从底到顶逐个打印子窗口，再将它们放回客户区内的实际位置。
        const HWND first = GetWindow(window, GW_CHILD);
        for (HWND child = first ? GetWindow(first, GW_HWNDLAST) : nullptr; child;
             child = GetWindow(child, GW_HWNDPREV)) {
            RECT rect{};
            if (!IsWindowVisible(child) || !GetWindowRect(child, &rect) || IsRectEmpty(&rect)) continue;
            MapWindowPoints(nullptr, window, reinterpret_cast<POINT*>(&rect), 2);
            Surface control(rect.right - rect.left, rect.bottom - rect.top);
            control.Fill(GetSysColor(COLOR_BTNFACE));
            wchar_t type[64]{};
            GetClassNameW(child, type, 64);
            if (!lstrcmpiW(type, L"BUTTON") && (GetWindowLongPtrW(child, GWL_STYLE) & BS_TYPEMASK) == BS_OWNERDRAW) {
                DRAWITEMSTRUCT draw{};
                draw.CtlType = ODT_BUTTON;
                draw.CtlID = static_cast<UINT>(GetDlgCtrlID(child));
                draw.itemAction = ODA_DRAWENTIRE;
                draw.itemState = IsWindowEnabled(child) ? 0 : ODS_DISABLED;
                if (GetFocus() == child) draw.itemState |= ODS_FOCUS;
                draw.hwndItem = child;
                draw.hDC = control.dc();
                draw.rcItem = control.bounds();
                SendMessageW(window, WM_DRAWITEM, draw.CtlID, reinterpret_cast<LPARAM>(&draw));
            } else if (!lstrcmpiW(type, TRACKBAR_CLASSW)) {
                NMCUSTOMDRAW draw{};
                draw.hdr = {child, static_cast<UINT_PTR>(GetDlgCtrlID(child)), NM_CUSTOMDRAW};
                draw.hdc = control.dc();
                draw.dwDrawStage = CDDS_PREPAINT;
                draw.rc = control.bounds();
                SendMessageW(window, WM_NOTIFY, draw.hdr.idFrom, reinterpret_cast<LPARAM>(&draw));
            } else {
                SendMessageW(child, WM_PRINT, reinterpret_cast<WPARAM>(control.dc()),
                             PRF_NONCLIENT | PRF_CLIENT | PRF_ERASEBKGND | PRF_CHILDREN);
            }
            Check(BitBlt(dc(), rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
                         control.dc(), 0, 0, SRCCOPY) != FALSE, "无法合成窗口子控件");
        }
    }
    // 仅在显式指定验收目录时导出模拟画面。传入空句柄表示调用方已经合成当前帧，
    // 不要再补画子控件，以免把等待重绘时捕获的残影覆盖掉。整个过程不读取实际桌面。
    void SaveEvidence(HWND window, const wchar_t* name) const {
        const DWORD length = GetEnvironmentVariableW(L"PICOLET_QA_DIR", nullptr, 0);
        if (!length) return;
        std::wstring directory(length, L'\0');
        const DWORD read = GetEnvironmentVariableW(L"PICOLET_QA_DIR", directory.data(), length);
        Check(read && read < length, "读取绘制验收目录失败");
        directory.resize(read);
        std::filesystem::create_directories(directory);
        const auto path = std::filesystem::path(directory) / name;
        if (window) DrawChildren(window);
        Image image;
        Check(GdiFlush() && image.Resize(width_, height_) == S_OK, "无法生成编辑验收画面");
        std::transform(pixels_, pixels_ + image.pixels().size(), image.pixels().begin(),
                       [](std::uint32_t pixel) { return pixel | 0xff000000u; });
        Check(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "无法初始化验收图片编码环境");
        const auto result = SavePngFile(path.c_str(), image, true);
        CoUninitialize();
        Check(result == S_OK, "写入编辑验收图片失败");
    }
    void Equals(const Surface& other, const char* message) const {
        GdiFlush();
        Check(width_ == other.width_ && height_ == other.height_, "测试尺寸不一致");
        for (int y = 0; y < height_; ++y)
            for (int x = 0; x < width_; ++x) Check(Pixel(x, y) == other.Pixel(x, y), message);
    }
private:
    int width_, height_;
    MemoryDc dc_;
    BitmapHandle bitmap_;
    HGDIOBJ old_ = nullptr;
    std::uint32_t* pixels_ = nullptr;
};

void DrawScene(HDC dc) {
    const RECT background{-100, -100, 300, 300};
    FillRect(dc, &background, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
    {
        Gdiplus::Graphics graphics(dc);
        graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Gdiplus::SolidBrush brush(Gdiplus::Color(255, 10, 180, 110));
        graphics.FillEllipse(&brush, 19, 17, 42, 29);
        Gdiplus::Pen pen(Gdiplus::Color(255, 180, 60, 40), 3.0f);
        graphics.DrawLine(&pen, 20, 50, 70, 36);
    }
    SetBkMode(dc, TRANSPARENT);
    TextOutW(dc, 23, 24, L"截图", 2);
}

void TestBuffer() {
    Surface target(90, 75), reference(90, 75);
    DrawScene(reference.dc());
    PaintBuffer buffer;
    Region mask(CreateRectRgn(13, 9, 33, 29)), second(CreateRectRgn(45, 33, 78, 63));
    CombineRgn(mask.get(), mask.get(), second.get(), RGN_OR);
    SelectClipRgn(target.dc(), mask.get());
    const auto untouched = target.Pixel(20, 20);
    HGDIOBJ firstBitmap = nullptr;
    {
        BufferedPaint paint(buffer, target.dc(), {13, 9, 78, 63});
        Check(paint.dc() != target.dc(), "没有启用绘制缓冲");
        firstBitmap = GetCurrentObject(paint.dc(), OBJ_BITMAP);
        DrawScene(paint.dc());
        GdiFlush();
        Check(target.Pixel(20, 20) == untouched, "提交前目的 DC 已经被修改");
    }
    GdiFlush();
    for (int y = 0; y < 75; ++y)
        for (int x = 0; x < 90; ++x)
            Check(target.Pixel(x, y) == (PtInRegion(mask.get(), x, y) ? reference.Pixel(x, y) : untouched),
                  "偏移绘制、GDI+ 图形或复杂裁剪的像素错误");
    Region after(CreateRectRgn(0, 0, 0, 0));
    Check(GetClipRgn(target.dc(), after.get()) == 1 && EqualRgn(mask.get(), after.get()), "目的 DC 裁剪被缓冲改写");
    SelectClipRgn(target.dc(), nullptr);
    {
        BufferedPaint paint(buffer, target.dc(), {20, 10, 35, 25});
        Check(GetCurrentObject(paint.dc(), OBJ_BITMAP) == firstBitmap, "小脏矩形未复用原 DIB");
        DrawScene(paint.dc());
    }
    {
        BufferedPaint paint(buffer, target.dc(), target.bounds());
        Check(GetCurrentObject(paint.dc(), OBJ_BITMAP) != firstBitmap, "较大脏矩形未扩容");
        DrawScene(paint.dc());
    }
    target.Equals(reference, "扩容后的完整绘制有残留像素");
    // 负的逻辑原点仍需映射到缓冲的 (0,0)，不依赖窗口所在屏幕的正负坐标。
    SetViewportOrgEx(target.dc(), 10, 10, nullptr);
    SetViewportOrgEx(reference.dc(), 10, 10, nullptr);
    DrawScene(reference.dc());
    {
        BufferedPaint paint(buffer, target.dc(), {-10, -10, 80, 65});
        DrawScene(paint.dc());
    }
    target.Equals(reference, "负坐标缓冲偏移错误");
    buffer.Reset(); buffer.Reset();
    const auto handles = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
    for (int i = 0; i < 100; ++i) {
        PaintBuffer local;
        BufferedPaint paint(local, target.dc(), {-10, -10, 80, 65});
        DrawScene(paint.dc());
    }
    GdiFlush();
    Check(GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS) == handles, "重复绘制后 GDI 句柄泄漏");
}

bool Dirty(HWND window) { return GetUpdateRect(window, nullptr, FALSE) != FALSE; }

// 按真实窗口更新区提交局部画面，再与整帧参考比较，验证所有旧画面都能被正确恢复。
template<class Draw>
void PaintDirty(HWND window, Surface& target, PaintBuffer& buffer, Draw draw) {
    Region region(CreateRectRgn(0, 0, 0, 0));
    Check(GetUpdateRgn(window, region.get(), FALSE) != ERROR, "读取窗口更新区域失败");
    RECT bounds{}; GetRgnBox(region.get(), &bounds);
    SelectClipRgn(target.dc(), region.get());
    { BufferedPaint paint(buffer, target.dc(), bounds); draw(paint.dc()); }
    SelectClipRgn(target.dc(), nullptr);
    ValidateRect(window, nullptr);
}

void CheckNoOverlap(HWND window, RECT rect, const char* message) {
    Region region(CreateRectRgn(0, 0, 0, 0)); GetUpdateRgn(window, region.get(), FALSE);
    Check(!RectInRegion(region.get(), &rect), message);
}
}

namespace picolet {
// 使用生产对象的私有绘制入口构造隐藏测试会话，所有检查均在本测试线程完成。
struct PaintTestAccess {
    static void Clear(CaptureToolbar& toolbar) {
        ValidateRect(toolbar.parent_, nullptr);
        for (const auto control : toolbar.controls_) ValidateRect(control, nullptr);
    }

    static void TestToolbar(HINSTANCE instance) {
        const HWND window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"绘制测试", WS_POPUP,
            -20000, -20000, 900, 700, nullptr, nullptr, instance, nullptr);
        CaptureToolbar toolbar;
        Check(window && toolbar.Create(window, instance, DefaultShortcuts()), "创建隐藏工具栏失败");
        const ToolbarArea area{{0, 0, 900, 700}, 96};
        const RECT selection{120, 180, 620, 500};
        ToolbarView view; view.tool = EditTool::Pen;
        toolbar.Layout(area, area, selection, view, nullptr);
        // Windows 不为隐藏窗口保留失效区域，因此用屏幕外的可见窗口验证真实更新区。
        ShowWindow(window, SW_SHOWNOACTIVATE);
        Clear(toolbar);
        toolbar.Layout(area, area, selection, view, nullptr);
        Check(!Dirty(window), "相同布局仍刷新父窗口");
        for (const auto control : toolbar.controls_) Check(!Dirty(control), "相同布局仍刷新子控件");
        toolbar.LayoutDimension(area, selection);
        Check(!Dirty(window), "相同尺寸、位置、DPI 的标签仍刷新");
        const auto previous = toolbar.dimension_;
        const RECT moved{350, 300, 850, 620};
        toolbar.LayoutDimension(area, moved);
        Region dirty(CreateRectRgn(0, 0, 0, 0)); GetUpdateRgn(window, dirty.get(), FALSE);
        if (!RectInRegion(dirty.get(), &previous) || !RectInRegion(dirty.get(), &toolbar.dimension_)) {
            RECT box{}; const auto type = GetRgnBox(dirty.get(), &box);
            std::cerr << "标签更新区类型 " << type << "，旧标签 " << previous.left << ',' << previous.top
                      << "，新标签 " << toolbar.dimension_.left << ',' << toolbar.dimension_.top << '\n';
            Check(false, "标签移动未恢复新旧区域");
        }
        Clear(toolbar);
        toolbar.LayoutDimension({area.bounds, 144}, moved);
        Check(Dirty(window), "标签 DPI 变化没有刷新");
        const auto slider = toolbar.controls_[static_cast<std::size_t>(ToolbarButton::Size)];
        Check(SendMessageW(slider, WM_ERASEBKGND, 0, 0) == 1, "滑块仍提前擦背景");
        toolbar.Hide(); toolbar.Layout(area, area, selection, view, nullptr);
        Check(GetWindowLongPtrW(slider, GWL_STYLE) & WS_VISIBLE, "隐藏后相同布局未恢复控件");
        toolbar.Close(); DestroyWindow(window);
    }

    static void Prepare(SelectionOverlay& editor, DesktopFrame& frame, HINSTANCE instance, bool document) {
        editor.frame_ = &frame; editor.editorMode_ = document; editor.selection_ = frame.bounds;
        editor.dpi_ = 96;
        const auto window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"Picolet.SelectionOverlay", L"屏幕外绘制测试",
            WS_POPUP | WS_CLIPCHILDREN | WS_HSCROLL | WS_VSCROLL, -20000, -20000, 1200, 850, nullptr, nullptr, instance, &editor);
        Check(window && editor.toolbar_.Create(window, instance, DefaultShortcuts()), "创建隐藏编辑会话失败");
        if (document) {
            Check(editor.CreateEditorControls(instance), "创建长图测试控件失败");
            editor.viewport_.SetSourceBounds(frame.bounds);
            editor.LayoutEditor(); editor.viewport_.FitWidth(); editor.UpdateScrollbars();
        } else {
            Check(SUCCEEDED(editor.dark_.Resize(frame.image.width(), frame.image.height())), "创建暗色底图失败");
            std::ranges::transform(frame.image.pixels(), editor.dark_.pixels().begin(), [](auto pixel) {
                return 0xff000000u | ((pixel >> 1) & 0x007f7f7fu);
            });
        }
        ShowWindow(window, SW_SHOWNOACTIVATE);
    }

    static void TestEditor(HINSTANCE instance) {
        DesktopFrame frame;
        frame.bounds = {0, 0, 1400, 6000}; Check(SUCCEEDED(frame.image.Resize(1400, 6000)), "创建长图失败");
        for (int y = 0; y < 6000; ++y) for (int x = 0; x < 1400; ++x)
            frame.image.pixels()[static_cast<std::size_t>(y) * 1400 + x] = 0xff000000u | ((y * 19 + x * 11) & 0xffffff);
        SelectionOverlay editor; Prepare(editor, frame, instance, true);
        RECT client{}; GetClientRect(editor.window_, &client);
        Surface screen(client.right, client.bottom), reference(client.right, client.bottom);
        editor.PaintEditor(screen.dc());
        Check(!editor.overviewImage_.empty(), "未建立缩略图缓存");
        const auto cached = editor.overviewImage_.pixels().data();
        for (int i = 0; i < 12; ++i) {
            Clear(editor.toolbar_);
            editor.ScrollEditor(SB_VERT, i < 6 ? SB_PAGEDOWN : SB_PAGEUP);
            CheckNoOverlap(editor.window_, editor.toolbar_.main_, "滚动刷新了固定工具栏");
            CheckNoOverlap(editor.window_, editor.ZoomLabel(), "普通滚动刷新了缩放文字");
            Check(!editor.overviewImage_.empty(), "滚动清空了缩略图缓存");
            PaintDirty(editor.window_, screen, editor.paintBuffer_, [&](HDC dc) { editor.PaintEditor(dc); });
            editor.PaintEditor(reference.dc());
            screen.Equals(reference, "双向滚动的局部画面与整帧不一致");
            Check(editor.overviewImage_.pixels().data() == cached, "滚动重新分配了缩略图");
        }
        Clear(editor.toolbar_); editor.LayoutEditor();
        Check(!Dirty(editor.window_) && !editor.overviewImage_.empty(), "无变化布局触发刷新或清空缓存");
        editor.drag_ = SelectionOverlay::Drag::Pan; editor.panStart_ = editor.ClientCursor();
        editor.panX_ = editor.viewport_.scrollX; editor.panY_ = editor.viewport_.scrollY;
        editor.EndDrag({});
        Check(!Dirty(editor.window_) && !editor.overviewImage_.empty(), "平移结束重排了工具栏或清空缓存");
        editor.drag_ = SelectionOverlay::Drag::Pan; editor.original_ = editor.selection_; editor.AbortDrag();
        Check(!Dirty(editor.window_) && !editor.overviewImage_.empty(), "平移取消触发了无关刷新");
        const auto before = editor.viewport_;
        editor.viewport_.ZoomAt(1.25, {400, 400}); editor.RefreshEditorView(before);
        CheckNoOverlap(editor.window_, editor.toolbar_.main_, "缩放刷新了固定工具栏");
        PaintDirty(editor.window_, screen, editor.paintBuffer_, [&](HDC dc) { editor.PaintEditor(dc); });
        editor.PaintEditor(reference.dc()); screen.Equals(reference, "缩放的局部画面错误");
        // 在非整数缩放及非零滚动量下比较真实草稿，覆盖世界变换与缓冲视口偏移的叠加。
        for (const auto tool : {EditTool::Rectangle, EditTool::Mosaic}) {
            editor.draft_ = {};
            editor.draft_.tool = tool; editor.draft_.first = {300, 300}; editor.draft_.last = {500, 500};
            editor.draft_.clip = frame.bounds; editor.draft_.width = 6;
            editor.drag_ = SelectionOverlay::Drag::Mark;
            editor.RepaintSelection(editor.selection_, false);
            PaintDirty(editor.window_, screen, editor.paintBuffer_, [&](HDC dc) { editor.PaintEditor(dc); });
            editor.PaintEditor(reference.dc()); screen.Equals(reference, "缩放后的草稿或马赛克坐标错误");
            editor.drag_ = SelectionOverlay::Drag::None; editor.draft_ = {};
            editor.RepaintSelection(editor.selection_, false);
            PaintDirty(editor.window_, screen, editor.paintBuffer_, [&](HDC dc) { editor.PaintEditor(dc); });
        }
        Clear(editor.toolbar_); editor.RepaintSelection(editor.selection_, false);
        Check(!editor.overviewImage_.empty(), "草稿刷新清空了缩略图");
        Annotation mark; mark.tool = EditTool::Rectangle; mark.filled = true; mark.first = {300, 300};
        mark.last = {500, 500}; mark.clip = frame.bounds;
        Check(SUCCEEDED(editor.history_.Commit(frame, std::move(mark))), "提交绘制回归标注失败");
        editor.RepaintSelection(editor.selection_);
        Check(editor.overviewImage_.empty(), "标注提交没有清除旧缩略图");
        PaintDirty(editor.window_, screen, editor.paintBuffer_, [&](HDC dc) { editor.PaintEditor(dc); });
        editor.PaintEditor(reference.dc()); screen.Equals(reference, "标注后的局部画面错误");
        editor.Command(Shortcut::Undo);
        Check(editor.overviewImage_.empty(), "撤销后没有刷新缩略图");
        editor.PaintEditor(reference.dc()); editor.Command(Shortcut::Redo);
        Check(editor.overviewImage_.empty(), "重做后没有刷新缩略图");
        editor.dpi_ = 144; editor.LayoutEditor();
        PaintDirty(editor.window_, screen, editor.paintBuffer_, [&](HDC dc) { editor.PaintEditor(dc); });
        editor.PaintEditor(reference.dc()); screen.Equals(reference, "DPI 布局变化后的缓冲画面错误");

        // 在图末端添加跨越多个分块边界的遮挡。图首已有另一笔，两端之间的区域必须仍然使用原图。
        Annotation block;
        block.tool = EditTool::Rectangle;
        block.clip = frame.bounds;
        block.first = {190, 5550};
        block.last = {590, 5760};
        block.filled = true;
        block.color = RGB(15, 23, 42);
        Check(editor.history_.Commit(frame, std::move(block)) == S_OK, "无法提交跨块遮挡");
        editor.viewport_.zoom = 1;
        editor.viewport_.scrollX = 0;
        editor.viewport_.scrollY = 5450;
        editor.viewport_.Clamp();
        editor.RepaintSelection(editor.selection_);
        editor.PaintEditor(screen.dc());
        screen.SaveEvidence(editor.window_, L"13-长图跨块遮挡.png");
        Image output;
        Check(editor.Render(output) == S_OK, "分块合成导出失败");
        for (LONG y = 5552; y < 5759; ++y) for (LONG x = 192; x < 589; ++x) {
            const auto at = editor.viewport_.ToClient({x, y, x + 1, y + 1});
            Check(PtInRect(&editor.viewport_.canvas, {at.left, at.top}) &&
                  screen.Pixel(at.left, at.top) == 0x0f172au &&
                  output.pixels()[static_cast<std::size_t>(y) * output.width() + x] == 0xff0f172au,
                  "跨分块时画布和实际导出之间出现缝隙");
        }
        const auto& thumb = editor.overviewImage_;
        Check(!thumb.empty(), "分块长图缺少缩略图");
        for (int y = 0; y < thumb.height(); ++y) for (int x = 0; x < thumb.width(); ++x) {
            const auto row = static_cast<std::size_t>(y) * output.height() / thumb.height();
            const auto col = static_cast<std::size_t>(x) * output.width() / thumb.width();
            Check(thumb.pixels()[static_cast<std::size_t>(y) * thumb.width() + x] ==
                  output.pixels()[row * output.width() + col], "分块长图缩略图取样与导出不一致");
        }
        editor.Close();
    }

    static void TestEditorCrop(HINSTANCE instance) {
        constexpr LONG width = 192, height = 42500, top = 34000, bottom = 34300;
        const RECT range{0, top, width, bottom};
        DesktopFrame frame;
        frame.bounds = {0, 0, width, height};
        Check(SUCCEEDED(frame.image.Resize(width, height)), "创建裁剪测试长图失败");
        for (LONG y = 0; y < height; ++y)
            std::fill_n(frame.image.pixels().data() + static_cast<std::size_t>(y) * width, width,
                        0xff000040u | (static_cast<std::uint32_t>(y) << 8));
        SelectionOverlay editor;
        Prepare(editor, frame, instance, true);
        Annotation mark;
        mark.tool = EditTool::Rectangle; mark.filled = true; mark.color = RGB(240, 240, 240);
        mark.first = {15, top - 12}; mark.last = {65, top + 20}; mark.clip = frame.bounds;
        Check(editor.history_.Commit(frame, std::move(mark)) == S_OK, "创建跨裁剪线的标注失败");
        Image full;
        Check(editor.Render(full) == S_OK, "渲染完整长图失败");

        const auto press = [&](HWND button) {
            SendMessageW(editor.window_, WM_COMMAND, MAKEWPARAM(0, BN_CLICKED), reinterpret_cast<LPARAM>(button));
        };
        const auto checkRender = [&](const RECT& bounds) {
            const auto source = editor.viewport_.SourceBounds();
            Check(EqualRect(&editor.selection_, &bounds) && EqualRect(&source, &bounds),
                  "输出范围与长图画布显示范围不一致");
            Image output;
            Check(editor.Render(output) == S_OK && output.width() == width && output.height() == bounds.bottom - bounds.top,
                  "裁后输出尺寸错误");
            const auto* first = full.pixels().data() + static_cast<std::size_t>(bounds.top) * width;
            Check(std::equal(output.pixels().begin(), output.pixels().end(), first), "输出首末行或标注偏移错误");
        };
        const auto grab = [&](bool overview, bool upper) {
            const auto guides = editor.CropGeometry(overview);
            const auto grip = upper ? guides.topGrip : guides.bottomGrip;
            const POINT center{(grip.left + grip.right) / 2, (grip.top + grip.bottom) / 2};
            const auto hit = editor.HitCropGrip(center);
            Check(hit.edge == (upper ? SelectionOverlay::Drag::CropTop : SelectionOverlay::Drag::CropBottom) &&
                  hit.overview == overview, "裁剪拖柄无法独立命中");
            editor.BeginCropDrag(hit, center.y);
            Check(editor.IsCropDrag() && GetCapture() == editor.window_, "裁剪拖柄没有取得鼠标捕获");
            return center.y;
        };

        press(editor.cropButton_);
        Check(editor.cropping_ && EqualRect(&editor.cropPreview_, &frame.bounds), "裁剪预览没有从完整长图开始");
        editor.Command(Shortcut::Undo);
        editor.Command(Shortcut::Copy);
        Check(!editor.history_.empty() && !editor.pending_, "裁剪预览接受了标注或输出操作");
        const LONG startY = grab(true, true);
        editor.UpdateCropDrag(startY + MulDiv(top, editor.overview_.bottom - editor.overview_.top, height));
        editor.FinishCropDrag(true);
        const auto visible = editor.viewport_.Visible();
        Check(editor.cropPreview_.top > 32767 && visible.top < editor.cropPreview_.top &&
              visible.bottom > editor.cropPreview_.top, "超高长图的缩略图拖动或定位错误");
        Check(EqualRect(&editor.selection_, &frame.bounds), "在拖动预览时改写了已应用范围");

        editor.SetCropPreview(range);
        editor.CenterDocumentRow(top + 150);
        const LONG lowerY = grab(false, false);
        editor.UpdateCropDrag(lowerY - 4);
        Check(editor.cropPreview_.bottom == bottom - 4, "100% 缩放下的像素级裁剪错误");
        ReleaseCapture();
        Check(!editor.IsCropDrag() && EqualRect(&editor.cropPreview_, &range), "失去鼠标捕获时未恢复拖动前的范围");

        RECT client{};
        GetClientRect(editor.window_, &client);
        Surface screen(client.right, client.bottom), reference(client.right, client.bottom);
        editor.PaintEditor(screen.dc());
        const auto* cached = editor.overviewImage_.pixels().data();
        ValidateRect(editor.window_, nullptr);
        const RECT adjusted{0, top + 1, width, bottom};
        editor.SetCropPreview(adjusted);
        PaintDirty(editor.window_, screen, editor.paintBuffer_, [&](HDC dc) { editor.PaintEditor(dc); });
        editor.PaintEditor(reference.dc());
        screen.Equals(reference, "裁剪预览局部重绘时出现残影");
        Check(editor.overviewImage_.pixels().data() == cached, "拖动预览清空了缩略图缓存");
        editor.SetCropPreview(range);
        press(editor.applyCropButton_);
        Check(!editor.cropping_ && EqualRect(&editor.selection_, &range), "应用裁剪后选区错误");
        checkRender(range);
        editor.PaintEditor(screen.dc());
        const auto display = editor.viewport_.ToClient(range);
        Check(screen.Pixel(display.left + 30, display.top + 5) == 0xf0f0f0u &&
              screen.Pixel(display.left + width - 1, display.bottom - 1) ==
                (full.pixels()[static_cast<std::size_t>(bottom) * width - 1] & 0xffffffu),
              "裁后画布的标注或末行偏移错误");
        Check(editor.overviewImage_.pixels().front() == frame.image.pixels()[static_cast<std::size_t>(top) * width],
              "裁后缩略图没有从保留区首行采样");
        screen.SaveEvidence(editor.window_, L"02-应用裁剪.png");

        // 首次撤销只能还原范围。跨裁剪线的实心遮挡必须完整保留，连同裁掉的部分一起恢复。
        Check(!lstrcmpW(editor.history_.UndoLabel(), L"裁剪"), "撤销提示未指向最后一次裁剪");
        editor.Command(Shortcut::Undo);
        checkRender(frame.bounds);
        Check(!lstrcmpW(editor.history_.RedoLabel(), L"裁剪"), "重做提示未指向上次撤去的裁剪");
        editor.CenterDocumentRow(top);
        editor.PaintEditor(screen.dc());
        const auto restored = editor.viewport_.ToClient({30, top - 5, 31, top - 4});
        Check(GdiFlush() && screen.Pixel(restored.left, restored.top) == 0xf0f0f0u, "撤销裁剪后露出了原先遮挡的内容");
        screen.SaveEvidence(editor.window_, L"02-撤销裁剪保留遮挡.png");
        // 再撤销一次才应撤去第一笔标注。重做两次时，先恢复遮挡，再缩短输出范围。
        editor.Command(Shortcut::Undo);
        Check(editor.history_.empty() && !editor.history_.can_undo() && EqualRect(&editor.selection_, &frame.bounds),
              "第二次撤销未回到未标注的原图");
        editor.Command(Shortcut::Redo);
        checkRender(frame.bounds);
        editor.Command(Shortcut::Redo);
        checkRender(range);
        editor.PaintEditor(screen.dc());
        screen.SaveEvidence(editor.window_, L"02-重做裁剪.png");

        // 在裁后画布上实际提交第二笔，按“标注、裁剪、标注”顺序往返，验证时间线不会
        // 跳过中间的范围改变。取消预览或应用相同范围均不能吞掉尚可重做的第二笔。
        editor.tool_ = EditTool::Rectangle;
        editor.BeginDrag({100, top + 60});
        editor.draft_.filled = true;
        editor.draft_.color = RGB(235, 235, 235);
        editor.EndDrag({140, top + 80});
        const auto checkSecondMark = [&] {
            Image output;
            Check(editor.Render(output) == S_OK && output.width() == width && output.height() == bottom - top &&
                  output.pixels()[30] == 0xfff0f0f0u && output.pixels()[70 * width + 120] == 0xffebebebu,
                  "第二笔标注、第一笔遮挡或裁后位置发生变化");
        };
        checkSecondMark();
        editor.Command(Shortcut::Undo);
        checkRender(range);
        editor.Command(Shortcut::Undo);
        checkRender(frame.bounds);
        editor.Command(Shortcut::Redo);
        checkRender(range);
        press(editor.cropButton_);
        editor.SetCropPreview(adjusted);
        editor.Command(Shortcut::Cancel);
        press(editor.cropButton_);
        press(editor.applyCropButton_);
        editor.Command(Shortcut::Redo);
        checkSecondMark();
        editor.Command(Shortcut::Undo);
        checkRender(range);

        editor.viewport_.ZoomAt(1.25, {display.left, display.top});
        editor.tool_ = EditTool::Rectangle;
        editor.draft_ = editor.MakeMark({100, top + 60});
        editor.draft_.last = {140, top + 80}; editor.draft_.filled = true; editor.draft_.color = RGB(235, 235, 235);
        editor.drag_ = SelectionOverlay::Drag::Mark;
        editor.PaintEditor(screen.dc());
        const auto ink = editor.viewport_.ToClient({120, top + 70, 121, top + 71});
        Check(screen.Pixel(ink.left, ink.top) == 0xebebebu, "裁后缩放视图中的标注草稿偏移错误");
        editor.drag_ = SelectionOverlay::Drag::None; editor.draft_ = {};

        editor.BeginOutput();
        checkRender(range);
        editor.Retry(L"测试输出失败");
        press(editor.cropButton_);
        Check(EqualRect(&editor.cropPreview_, &range) && editor.viewport_.image.cy == height, "重新裁剪时没有恢复原图或上次边界");
        editor.SetCropPreview(adjusted);
        editor.Command(Shortcut::Cancel);
        checkRender(range);

        press(editor.cropButton_);
        const LONG overviewLowerY = grab(true, false);
        editor.UpdateCropDrag(overviewLowerY - height);
        Check(editor.cropPreview_.bottom == top + 1, "裁剪范围允许空图");
        editor.FinishCropDrag(true);
        press(editor.applyCropButton_);
        checkRender({0, top, width, top + 1});
        Check(!editor.history_.can_redo(), "新的裁剪没有截断旧的标注重做分支");
        press(editor.cropButton_);
        const LONG resizeY = grab(true, true);
        editor.UpdateCropDrag(resizeY - 5);
        editor.dpi_ = 144;
        SetWindowPos(editor.window_, nullptr, 0, 0, 1100, 780, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        Check(!editor.IsCropDrag() && editor.cropPreview_.top == top && editor.cropPreview_.bottom == top + 1,
              "调整窗口尺寸时没有恢复拖动前的范围");
        press(editor.resetCropButton_);
        press(editor.applyCropButton_);
        checkRender(frame.bounds);
        // “恢复整图”是一次独立的范围操作，撤销后精确回到单行，继续撤销才回到前次裁剪。
        Check(!lstrcmpW(editor.history_.UndoLabel(), L"恢复整图"), "恢复整图未生成独立的撤销动作");
        editor.Command(Shortcut::Undo);
        checkRender({0, top, width, top + 1});
        editor.Command(Shortcut::Undo);
        checkRender(range);
        editor.Command(Shortcut::Redo);
        checkRender({0, top, width, top + 1});
        editor.Command(Shortcut::Redo);
        checkRender(frame.bounds);
        Check(!editor.history_.can_redo(), "恢复整图后仍残留额外重做步骤");
        editor.Close();
    }

    // 用实际遮罩窗口和两笔相交范围内的标注验证失焦、恢复和重选，全程不读取桌面内容。
    // owner 只接收窗口请求，本测试按应用协议执行挂起和恢复，不启动托盘或系统快捷键。
    static void TestInterruptedSelection(HINSTANCE instance) {
        const UniqueHandle<HWND, DestroyWindow> owner(CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"模拟主窗口",
            WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, nullptr));
        DesktopFrame frame;
        frame.bounds = {0, 0, 1200, 850};
        Check(owner && frame.image.Resize(1200, 850) == S_OK, "无法准备恢复测试窗口");
        std::ranges::fill(frame.image.pixels(), 0xffe1e9f1u);
        for (int y = 125; y < 575; ++y) {
            const auto color = y < 207 ? 0xff234963u : y % 60 < 2 ? 0xffdce6efu : 0xfffcfdffu;
            std::fill_n(frame.image.pixels().data() + y * 1200 + 158, 824, color);
        }
        SelectionOverlay editor;
        // 断言中途抛出时，须在 editor 本体析构前销毁其窗口，避免 owner 后续释放访问悬空实例。
        struct CloseEditor {
            SelectionOverlay& overlay;
            ~CloseEditor() { overlay.Close(); }
        } cleanup{editor};
        Check(editor.Open(instance, owner.get(), frame, {150, 120}, DefaultShortcuts()) == S_OK,
              "无法打开恢复测试遮罩");
        const RECT original{150, 115, 990, 585}, replacement{235, 215, 925, 465};
        const auto select = [&](RECT bounds) {
            editor.BeginDrag({bounds.left, bounds.top});
            editor.EndDrag({bounds.right - 1, bounds.bottom - 1});
            Check(EqualRect(&editor.selection_, &bounds), "新选区未按实际拖动范围生效");
        };
        // 键盘状态只属于隔离线程的消息队列。通过正式快捷键匹配入口处理按键，不向系统注入输入。
        const auto key = [&](UINT code, bool ctrl = false) {
            BYTE state[256]{};
            if (ctrl) state[VK_CONTROL] = 0x80;
            MSG msg{};
            msg.hwnd = editor.window_;
            msg.message = WM_KEYDOWN;
            msg.wParam = code;
            Check(SetKeyboardState(state) && editor.HandleKey(msg), "编辑器未处理默认快捷键");
            state[VK_CONTROL] = 0;
            SetKeyboardState(state);
        };
        Surface screen(1200, 850);
        const auto evidence = [&](const wchar_t* file) {
            editor.PaintSelection(screen.dc());
            screen.SaveEvidence(editor.window_, file);
        };
        select(original);
        editor.PressButton(ToolbarButton::Rectangle);
        editor.PressButton(ToolbarButton::Solid);
        editor.BeginDrag({280, 267});
        editor.EndDrag({482, 290});
        editor.PressButton(ToolbarButton::Arrow);
        editor.BeginDrag({730, 393});
        editor.EndDrag({509, 288});
        Image annotated;
        Check(editor.Render(annotated) == S_OK && editor.HasAnnotations() &&
              annotated.pixels()[(278 - original.top) * annotated.width() + 320 - original.left] == 0xffef4444u &&
              annotated.pixels()[(393 - original.top) * annotated.width() + 730 - original.left] != 0xfffcfdffu,
              "两笔标注未提交");
        const auto checkRestored = [&] {
            Image output;
            Check(!editor.invalidated() && !editor.pending_ && EqualRect(&editor.selection_, &original) &&
                  editor.Render(output) == S_OK && std::ranges::equal(output.pixels(), annotated.pixels()),
                  "恢复后原选区或标注像素改变");
        };
        editor.PressButton(ToolbarButton::Text);
        editor.BeginDrag({285, 375});
        constexpr wchar_t draft[] = L"切换窗口后继续编辑";
        Check(editor.textEdit_ && SetWindowTextW(editor.textEdit_, draft), "无法输入文字草稿");
        SendMessageW(editor.window_, WM_ACTIVATE, WA_ACTIVE, 0);
        SendMessageW(editor.window_, WM_ACTIVATE, WA_INACTIVE, 0);
        MSG action{};
        Check(!editor.invalidated() && PeekMessageW(&action, owner.get(), kOverlayAction, kOverlayAction, PM_REMOVE) &&
              action.wParam == static_cast<WPARAM>(OverlayAction::Interrupt) &&
              action.lParam == reinterpret_cast<LPARAM>(editor.window_), "失焦时没有请求挂起带标注的会话");
        editor.Suspend();
        Check(!IsWindowVisible(editor.window_), "挂起后遮罩仍可见");
        editor.Resume();
        wchar_t text[64]{};
        Check(IsWindowVisible(editor.window_) && editor.textEdit_ && GetWindowTextW(editor.textEdit_, text, 64) &&
              !lstrcmpW(text, draft), "恢复后未保留文字草稿");
        evidence(L"03-恢复未提交文字.png");
        SendMessageW(editor.textEdit_, WM_KEYDOWN, VK_ESCAPE, 0);
        Check(!editor.textEdit_, "Esc 未先取消文字草稿");
        checkRestored();
        editor.PressButton(ToolbarButton::Arrow);
        editor.BeginDrag({290, 330});
        editor.UpdateDrag({502, 441});
        key(VK_ESCAPE);
        Check(editor.drag_ == SelectionOverlay::Drag::None && GetCapture() != editor.window_, "Esc 未退出拖动");
        checkRestored();

        // 等待重新框选时，取消或撤销都只返回旧选区。确认新范围后，重选才成为一个历史动作。
        editor.PressButton(ToolbarButton::Reselect);
        key(VK_ESCAPE);
        checkRestored();
        editor.PressButton(ToolbarButton::Reselect);
        key('Z', true);
        checkRestored();
        editor.PressButton(ToolbarButton::Reselect);
        select(replacement);
        Image unmarked;
        Check(CropImage(frame, replacement, unmarked) == S_OK, "无法准备新选区像素参考");
        const auto checkReplacement = [&] {
            Image output;
            Check(EqualRect(&editor.selection_, &replacement) && !editor.HasAnnotations() &&
                  editor.Render(output) == S_OK && std::ranges::equal(output.pixels(), unmarked.pixels()),
                  "重选后的新范围仍带有旧标注");
        };
        checkReplacement();
        evidence(L"03-确认重选.png");
        key('Z', true);
        checkRestored();
        evidence(L"03-撤销重选恢复两笔.png");
        key('Y', true);
        checkReplacement();
        key('Z', true);
        checkRestored();
    }

    // 只检查原图文字外框对应的客户区，不把工具栏图标、编辑框自身的光标当成画布提示。
    // 空草稿要求落点旁有连续竖线，输入后逐角检查蓝色标记与白色描边，并检查真实输入框
    // 的窗口矩形。传入已结束的草稿时，在同一区域确认蓝色定位提示已消失。
    static void CheckTextMarker(SelectionOverlay& editor, const Annotation& mark, bool editing,
                                const wchar_t* evidence = nullptr) {
        constexpr std::uint32_t blue = 0x001d5bdbu, white = 0x00ffffffu;
        RECT client{}, floating{};
        Check(GetClientRect(editor.window_, &client) && bool(editor.textEdit_) == editing, "文字编辑状态异常");
        if (editing) {
            Check(GetWindowRect(editor.textEdit_, &floating), "无法定位文字输入框");
            MapWindowPoints(nullptr, editor.window_, reinterpret_cast<POINT*>(&floating), 2);
        }
        Surface screen(client.right, client.bottom);
        if (editor.editorMode_) editor.PaintEditor(screen.dc());
        else editor.PaintSelection(screen.dc());
        Check(GdiFlush() != FALSE, "文字提示绘制未完成");
        if (evidence) screen.SaveEvidence(editor.window_, evidence);
        const auto rect = editor.ToClient(AnnotationTextBounds(mark));
        const auto allowed = editor.editorMode_ ? editor.viewport_.canvas : client;
        if (editing) {
            RECT overlap{}, protectedText = rect;
            InflateRect(&protectedText, Dip(4, editor.dpi_), Dip(4, editor.dpi_));
            Check(EqualRect(&rect, &editor.textGuide_) && !IsRectEmpty(&editor.textPanel_) &&
                  !IntersectRect(&overlap, &protectedText, &editor.textPanel_) &&
                  IntersectRect(&overlap, &editor.textPanel_, &floating) && EqualRect(&overlap, &floating),
                  "浮窗标题或输入框遮住了文字外框，或落点没有随缩放更新");
            // 这几组模拟画面在落点旁都留有足够空间。无字时应有提示牌，输入后只保留角标。
            if (mark.text.empty()) {
                const auto& badge = editor.textBadge_;
                Check(!IsRectEmpty(&badge) && IntersectRect(&overlap, &badge, &allowed) && EqualRect(&badge, &overlap) &&
                      !IntersectRect(&overlap, &badge, &editor.textPanel_), "空草稿的文字起点提示牌缺失或被浮窗遮住");
                int ink = 0, caption = 0;
                for (LONG y = badge.top; y < badge.bottom; ++y) {
                    for (LONG x = badge.left; x < badge.right; ++x) {
                        const auto pixel = screen.Pixel(x, y);
                        if (pixel == blue) ++ink;
                        if (pixel == white) ++caption;
                    }
                }
                Check(ink > 100 && caption > 8, "文字起点提示牌没有显示蓝底白字");
            } else Check(IsRectEmpty(&editor.textBadge_), "输入后仍保留空白文字提示牌");
        } else {
            Check(IsRectEmpty(&editor.textGuide_) && IsRectEmpty(&editor.textBadge_) && IsRectEmpty(&editor.textPanel_),
                  "结束文字编辑后仍保留提示区域");
        }
        const LONG margin = Dip(9, editor.dpi_);
        RECT sample = rect;
        InflateRect(&sample, margin, margin);
        Check(!IsRectEmpty(&rect) && IntersectRect(&sample, &sample, &allowed), "文字落点不在可见画布内");
        int line = 0;
        for (LONG x = sample.left; x < sample.right; ++x) {
            int run = 0;
            for (LONG y = sample.top; y < sample.bottom; ++y) {
                if (screen.Pixel(x, y) != blue) { run = 0; continue; }
                Check(editing, "提交或取消后仍有文字定位提示");
                Check(!PtInRect(&floating, {x, y}), "文字浮窗遮住了画布上的定位提示");
                if (std::abs(x - rect.left) <= Dip(4, editor.dpi_)) line = std::max(line, ++run);
            }
        }
        if (!editing) return;
        const auto corner = [&](LONG x, LONG y) {
            RECT area{x - margin, y - margin, x + margin + 1, y + margin + 1};
            if (!IntersectRect(&area, &area, &sample)) return;
            int ink = 0, border = 0;
            for (LONG row = area.top; row < area.bottom; ++row) {
                for (LONG column = area.left; column < area.right; ++column) {
                    const auto pixel = screen.Pixel(column, row);
                    if (pixel == blue) ++ink;
                    if (pixel == white) ++border;
                }
            }
            Check(ink >= 3 && border >= 3, "文字定位提示缺少蓝色标记或白色描边");
        };
        corner(rect.left, rect.top);
        if (mark.text.empty()) {
            Check(line >= 8, "输入前未在点击位置显示连续的蓝色竖线");
        } else {
            corner(rect.right, rect.top);
            corner(rect.left, rect.bottom);
            corner(rect.right, rect.bottom);
        }
    }

    // 在与恢复测试相同的隔离桌面核对文字落点。DPI 只作为布局输入，无需改变系统缩放，
    // 输入法候选状态只在测试对象内模拟，不切换用户输入法，也不向系统注入按键。
    static void TestTextAnchor(HINSTANCE instance) {
        const UniqueHandle<HWND, DestroyWindow> owner(CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"文字测试",
            WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, nullptr));
        Check(bool(owner), "无法创建文字测试窗口");
        for (const bool document : {false, true}) {
            DesktopFrame frame;
            frame.bounds = {0, 0, 1200, document ? 2400 : 850};
            Check(frame.image.Resize(frame.bounds.right, frame.bounds.bottom) == S_OK, "创建文字测试帧失败");
            constexpr std::uint32_t paper = 0xfff8fafcu;
            std::ranges::fill(frame.image.pixels(), paper);
            SelectionOverlay editor;
            struct CloseEditor {
                SelectionOverlay& overlay;
                ~CloseEditor() { overlay.Close(); }
            } cleanup{editor};
            const RECT anchor{260, 215, 660, 415};
            const auto opened = document
                ? editor.OpenEditor(instance, owner.get(), frame, anchor, DefaultShortcuts(), AnnotationHistory{})
                : editor.Open(instance, owner.get(), frame, {260, 215}, DefaultShortcuts());
            Check(opened == S_OK, "无法打开文字测试编辑器");
            editor.PressButton(ToolbarButton::Text);
            const auto snapshot = [&](const wchar_t* file) {
                if (!file) return;
                RECT client{};
                GetClientRect(editor.window_, &client);
                Surface screen(client.right, client.bottom);
                if (document) editor.PaintEditor(screen.dc());
                else editor.PaintSelection(screen.dc());
                screen.SaveEvidence(editor.window_, file);
            };
            const auto checkAt = [&](UINT dpi, POINT point, const wchar_t* draftFile, const wchar_t* outputFile) {
                editor.dpi_ = dpi;
                editor.BeginDrag(point);
                const HWND edit = editor.textEdit_;
                Check(edit && editor.draft_.first.x == point.x && editor.draft_.first.y == point.y,
                      "文字输入框避让时挪动了标注落点");
                // 普通截图的状态更新会按真实显示器刷新 DPI，重新指定本次要验证的缩放参数。
                editor.dpi_ = dpi;
                editor.LayoutText();
                RECT box{}, client{}, visible{};
                Check(GetWindowRect(edit, &box) && GetClientRect(editor.window_, &client), "未能获取输入框位置");
                MapWindowPoints(nullptr, editor.window_, reinterpret_cast<POINT*>(&box), 2);
                const RECT allowed = document ? editor.viewport_.canvas : client;
                Check(IntersectRect(&visible, &allowed, &box) && EqualRect(&box, &visible),
                      "输入框超出了可见画布");
                const bool isSmall = !document && editor.selection_.right - editor.selection_.left == 180;
                const bool sample = dpi == 144 && (!isSmall || point.x == 380);
                if (sample && isSmall)
                    Check(editor.textPanel_.left <= point.x && editor.textPanel_.right >= point.x &&
                          editor.textPanel_.top > 0 && !editor.toolbar_.Overlaps(editor.textPanel_),
                          "尺寸标签把输入面板推到了屏幕角落");
                CheckTextMarker(editor, editor.draft_, true, !sample ? nullptr : document ? L"27-长图文字起点.png" :
                                isSmall ? L"27-小选区文字起点.png" : L"27-普通文字起点.png");
                if (sample) {
                    // 候选尚未选定，EDIT 里没有任何已上屏文字。这时同样需要看见落点。
                    editor.composingText_ = true;
                    CheckTextMarker(editor, editor.draft_, true);
                    editor.composingText_ = false;
                    Image empty;
                    Check(editor.Render(empty) == S_OK && std::ranges::all_of(empty.pixels(),
                          [=](auto pixel) { return pixel == paper; }), "空白草稿的定位竖线混入输出");
                }
                // 多行 EDIT 对 WM_SETTEXT 不保证发送 EN_CHANGE，使用实际编辑操作触发预览。
                SendMessageW(edit, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L"注意"));
                Check(editor.draft_.text == L"注意" && editor.draft_.first.x == point.x &&
                      editor.draft_.first.y == point.y, "输入后预览文字或落点发生变化");
                CheckTextMarker(editor, editor.draft_, true, !sample ? nullptr : document ? L"27-长图缩放输入.png" :
                                isSmall ? L"27-小选区输入.png" : L"27-普通输入.png");
                if (sample && !isSmall) {
                    // 经由真实轨道控件改变字号。角标须跟着字形外框变化，原图落点保持不变。
                    const auto slider = editor.toolbar_.controls_[static_cast<std::size_t>(ToolbarButton::Size)];
                    const int previous = editor.draft_.textSize;
                    const auto initial = AnnotationTextBounds(editor.draft_);
                    const auto adjust = [&](int size) {
                        SendMessageW(slider, TBM_SETPOS, TRUE, size);
                        SendMessageW(editor.window_, WM_HSCROLL, TB_THUMBTRACK, reinterpret_cast<LPARAM>(slider));
                        Check(editor.draft_.textSize == size && editor.draft_.first.x == point.x &&
                              editor.draft_.first.y == point.y, "调整字号改变了文字落点或未更新字号");
                    };
                    adjust(previous + 6);
                    const auto enlarged = AnnotationTextBounds(editor.draft_);
                    Check(!EqualRect(&initial, &enlarged), "调整字号后外框没有变化");
                    CheckTextMarker(editor, editor.draft_, true, document ? L"27-长图调大字号.png" : L"27-普通调大字号.png");
                    adjust(previous);
                }
                snapshot(draftFile);
                // 组合输入未结束时，Esc 和 Ctrl+Enter 均不能让截图工具提前取消或提交草稿。
                editor.composingText_ = true;
                SendMessageW(edit, WM_KEYDOWN, VK_ESCAPE, 0);
                BYTE state[256]{};
                state[VK_CONTROL] = 0x80;
                Check(SetKeyboardState(state) != FALSE, "无法设置测试线程修饰键");
                SendMessageW(edit, WM_KEYDOWN, VK_RETURN, 0);
                Check(editor.textEdit_ == edit && IsWindow(edit) && editor.history_.empty() && !editor.pending_,
                      "组合输入尚未结束时提交或丢弃了草稿");
                if (sample) CheckTextMarker(editor, editor.draft_, true);
                const auto committed = editor.draft_;
                // 长图按原图字号排版后再随画布缩放。比较字框内每个屏幕像素，
                // 防止编辑过程中按缩放字号另行排版，导致提交后字距或换行发生变化。
                const auto textPixels = [&]() {
                    std::vector<std::uint32_t> pixels;
                    Surface surface(client.right, client.bottom);
                    editor.PaintEditor(surface.dc());
                    Check(GdiFlush() != FALSE, "读取长图文字像素失败");
                    RECT area{}, bounds = editor.ToClient(AnnotationTextBounds(committed));
                    Check(IntersectRect(&area, &bounds, &editor.viewport_.canvas), "文字落点超出长图视窗");
                    for (LONG y = area.top; y < area.bottom; ++y)
                        for (LONG x = area.left; x < area.right; ++x) pixels.push_back(surface.Pixel(x, y));
                    return pixels;
                };
                const auto preview = document ? textPixels() : std::vector<std::uint32_t>{};
                editor.composingText_ = false;
                SendMessageW(edit, WM_KEYDOWN, VK_RETURN, 0);
                state[VK_CONTROL] = 0;
                SetKeyboardState(state);
                Check(!editor.textEdit_ && editor.HasAnnotations(), "候选确认后 Ctrl+Enter 未能提交");
                if (document) Check(preview == textPixels(), "长图输入时的文字预览与提交后不一致");
                CheckTextMarker(editor, committed, false, !sample ? nullptr : document ? L"27-长图提交.png" :
                                isSmall ? L"27-小选区提交.png" : L"27-普通提交.png");
                snapshot(outputFile);

                // 从正式输出反推首个字形的起点，不把编辑框左上角当作文字像素。
                // 中文字体本身有少量留白，允许半个字号的字面边距，但不允许向左上方偏移。
                Image output;
                Check(editor.Render(output) == S_OK, "文字提交后无法生成输出");
                LONG left = output.width(), top = output.height();
                POINT ink{};
                for (LONG y = 0; y < output.height(); ++y) {
                    const auto* row = output.pixels().data() + static_cast<std::size_t>(y) * output.width();
                    for (LONG x = 0; x < output.width(); ++x) {
                        if (row[x] == paper) continue;
                        if (!ink.x) ink = {x + editor.selection_.left, y + editor.selection_.top};
                        left = std::min(left, x);
                        top = std::min(top, y);
                    }
                }
                const LONG dx = left + editor.selection_.left - point.x;
                const LONG dy = top + editor.selection_.top - point.y;
                Check(left < output.width() && top < output.height() && dx >= 0 && dy >= 0 &&
                      dx <= editor.style_.textSize / 2 && dy <= editor.style_.textSize / 2,
                      "输出字形与点击位置不符");
                if (sample) {
                    // 单独用底层文字渲染器合成一份无界面的参考，逐像素排除竖线、白边和角标。
                    AnnotationHistory plain;
                    Image expected;
                    Check(plain.Commit(frame, Annotation(committed)) == S_OK &&
                          plain.Render(frame, editor.selection_, expected) == S_OK &&
                          std::ranges::equal(output.pixels(), expected.pixels()), "文字定位提示被写入最终图片");
                    Check(editor.EditTextAt(ink) && editor.draft_.text == committed.text,
                          "双击已提交文字未恢复原有内容");
                    CheckTextMarker(editor, editor.draft_, true, document ? L"27-长图双击改字.png" : nullptr);
                    SendMessageW(editor.textEdit_, EM_SETSEL, 0, -1);
                    SendMessageW(editor.textEdit_, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L"改"));
                    Check(editor.draft_.text == L"改", "双击改字后没有同步草稿");
                    CheckTextMarker(editor, editor.draft_, true);
                    SendMessageW(editor.textEdit_, WM_KEYDOWN, VK_ESCAPE, 0);
                    CheckTextMarker(editor, committed, false);
                    Check(editor.Render(output) == S_OK && std::ranges::equal(output.pixels(), expected.pixels()),
                          "取消改字改变了此前的标注");
                    editor.PressButton(ToolbarButton::Text);
                }
                editor.Command(Shortcut::Undo);
                Check(editor.history_.empty(), "文字未作为单独一步撤销");
                if (sample) {
                    editor.BeginDrag(point);
                    Check(editor.textEdit_ != nullptr, "无法再次输入文字");
                    SendMessageW(editor.textEdit_, WM_KEYDOWN, VK_ESCAPE, 0);
                    CheckTextMarker(editor, committed, false, isSmall ? L"27-小选区取消.png" : nullptr);
                    Check(editor.history_.empty() && editor.Render(output) == S_OK && std::ranges::all_of(output.pixels(),
                          [=](auto pixel) { return pixel == paper; }), "空草稿取消后仍残留标注或定位提示");
                }
            };
            for (const UINT dpi : {96u, 120u, 144u, 192u}) {
                if (!document) {
                    // 复用体验评估的三个点击位置。小选区的两个点原先都会被挤到左上角。
                    editor.selection_ = {260, 215, 440, 305};
                    editor.LayoutPanel();
                    checkAt(dpi, {380, 265}, dpi == 144 ? L"05-小选区输入.png" : nullptr,
                            dpi == 144 ? L"05-小选区提交.png" : nullptr);
                    checkAt(dpi, {315, 242}, nullptr, nullptr);
                    editor.selection_ = anchor;
                    editor.LayoutPanel();
                    checkAt(dpi, {570, 355}, nullptr, nullptr);
                } else {
                    editor.dpi_ = dpi;
                    editor.LayoutEditor();
                    editor.viewport_.ZoomAt(1.25, {editor.viewport_.canvas.left, editor.viewport_.canvas.top});
                    editor.viewport_.scrollX = editor.viewport_.scrollY = 10000;
                    editor.viewport_.Clamp();
                    editor.UpdateScrollbars();
                    const auto click = editor.viewport_.ToImage({editor.viewport_.canvas.right - 85,
                                                                  editor.viewport_.canvas.bottom - 60});
                    checkAt(dpi, click, dpi == 144 ? L"05-长图缩放输入.png" : nullptr,
                            dpi == 144 ? L"05-长图缩放提交.png" : nullptr);
                }
            }
        }
    }

    // 在独立桌面的实际遮罩上检查按钮的可达性。缩放通过布局参数模拟，系统主题只读，
    // 高对比度配色直接注入本次测试的工具栏。验收图使用生产控件的实际绘制和键盘焦点。
    static void TestToolbarAccess(SelectionOverlay& editor) {
        using Button = ToolbarButton;
        auto& bar = editor.toolbar_;
        const auto index = [](Button button) { return static_cast<std::size_t>(button); };
        const auto control = [&](Button button) { return bar.controls_[index(button)]; };
        const auto key = [&](UINT code, bool shift = false) {
            BYTE state[256]{};
            if (shift) state[VK_SHIFT] = 0x80;
            MSG msg{};
            msg.hwnd = GetFocus();
            msg.message = WM_KEYDOWN;
            msg.wParam = code;
            Check(SetKeyboardState(state) != FALSE, "无法模拟工具栏导航键");
            const bool handled = editor.HandleKey(msg);
            state[VK_SHIFT] = 0;
            SetKeyboardState(state);
            return handled;
        };
        const auto save = [&](const ToolbarArea& area, const wchar_t* file) {
            Surface screen(area.bounds.right, area.bounds.bottom);
            editor.PaintSelection(screen.dc());
            screen.SaveEvidence(editor.window_, file);
        };
        // 检查真实按钮窗口的尺寸和物理间距，同时确认焦点可以双向返回原按钮。
        // 较窄的工作区会折叠低频操作，键盘不能停在已隐藏的按钮上。
        const auto checkLayout = [&](const ToolbarArea& area, const wchar_t* file) {
            editor.selection_ = area.bounds;
            bar.Layout(area, area, area.bounds, ToolbarView{}, nullptr);
            const auto rect = [&](Button item) {
                RECT result{}, clipped{};
                const auto button = control(item);
                Check(IsWindowVisible(button) && IsWindowEnabled(button) && GetWindowRect(button, &result),
                      "常用工具栏操作被隐藏或禁用");
                MapWindowPoints(nullptr, editor.window_, reinterpret_cast<POINT*>(&result), 2);
                Check(EqualRect(&result, &bar.controlBounds_[index(item)]) &&
                      IntersectRect(&clipped, &area.bounds, &result) && EqualRect(&result, &clipped),
                      "按钮实际位置与工作区布局不符");
                return result;
            };
            const auto cancel = rect(Button::Cancel), copy = rect(Button::Copy);
            rect(Button::More);
            Check(cancel.top == copy.top && copy.left - cancel.right >= Dip(13, area.dpi) &&
                  copy.right - copy.left >= Dip(44, area.dpi) &&
                  std::ranges::any_of(bar.separators_, [&](RECT line) {
                      return !IsRectEmpty(&line) && line.left >= cancel.right && line.right <= copy.left &&
                             line.top >= copy.top && line.bottom <= copy.bottom;
                  }), "复制与取消缺少独立间距、分隔线或复制按钮太窄");
            SetFocus(editor.window_);
            Check(key(VK_TAB) && bar.IsButton(GetFocus()) && IsWindowVisible(GetFocus()) && IsWindowEnabled(GetFocus()),
                  "Tab 未从画布进入可操作的按钮");
            const auto first = GetFocus();
            Check(key(VK_RIGHT) && GetFocus() != first && bar.IsButton(GetFocus()) && IsWindowVisible(GetFocus()) &&
                  IsWindowEnabled(GetFocus()) && key(VK_LEFT) && GetFocus() == first, "左右键未跳过不可用按钮并返回原处");
            Check(key(VK_TAB) && GetFocus() != first && key(VK_TAB, true) && GetFocus() == first &&
                  EqualRect(&editor.selection_, &area.bounds), "Tab 往返失败或工具栏导航改变了选区");
            SetFocus(control(Button::Copy));
            save(area, file);
        };
        checkLayout({{0, 0, 1366, 728}, 96}, L"18-工具栏-100%.png");
        checkLayout({{0, 0, 1024, 600}, 120}, L"18-小屏-125%.png");
        checkLayout({{0, 0, 1366, 728}, 144}, L"18-工具栏-150%.png");
        checkLayout({{0, 0, 1366, 728}, 192}, L"18-工具栏-200%.png");
        checkLayout({{0, 0, 420, 600}, 96}, L"18-窄屏-100%.png");

        const ToolbarArea area{{0, 0, 1366, 728}, 144};
        editor.selection_ = {110, 80, 1240, 440};
        SetFocus(editor.window_);
        ToolbarView view;
        bar.Layout(area, area, editor.selection_, view, nullptr);
        // 直接查询已注册的系统 tooltip，而非只检查生成文案时使用的内部缓冲。
        // 在本进程子控件上模拟悬停和移出，不移动真实鼠标，也不依赖系统悬停延迟。
        const auto hover = [&](Button item, const wchar_t* keyword) {
            const HWND button = control(item);
            Check(IsWindowVisible(button) != FALSE, "悬停提示的目标按钮不可见");
            SendMessageW(button, WM_MOUSEMOVE, 0, MAKELPARAM(8, 8));
            wchar_t label[256]{};
            TOOLINFOW tip{};
            tip.cbSize = sizeof(tip);
            tip.uFlags = TTF_IDISHWND;
            tip.hwnd = editor.window_;
            tip.uId = reinterpret_cast<UINT_PTR>(button);
            tip.lpszText = label;
            SendMessageW(bar.tooltip_, TTM_GETTEXTW, std::size(label), reinterpret_cast<LPARAM>(&tip));
            Check(bar.hovered_ == button && std::wcsstr(label, keyword) &&
                  !lstrcmpW(label, bar.tooltipText_[index(item)].data()), "原生悬停提示缺少用途、范围或快捷键");
            if (item == Button::Copy) save(area, L"18-悬停复制.png");
            SendMessageW(button, WM_MOUSELEAVE, 0, 0);
            Check(!bar.hovered_, "鼠标移出后仍有按钮保持悬停");
        };
        hover(Button::LongCapture, L"选区");
        hover(Button::RecordGif, L"选区");
        hover(Button::Number, L"序号");
        hover(Button::Highlighter, L"半透明");
        hover(Button::Redact, L"不透明");
        hover(Button::Cancel, L"放弃");
        hover(Button::Copy, L"剪贴板");
        hover(Button::More, L"F10");

        // 不依赖 PNG 输出是否开启。直接检查生产自绘的焦点、突出色和色板样本像素。
        const auto countColor = [&](Button item, COLORREF color) {
            const auto button = control(item);
            RECT rect{};
            Check(IsWindowVisible(button) && GetClientRect(button, &rect), "无法检查工具栏按钮像素");
            Surface screen(rect.right, rect.bottom);
            DRAWITEMSTRUCT draw{};
            draw.CtlType = ODT_BUTTON;
            draw.CtlID = static_cast<UINT>(GetDlgCtrlID(button));
            draw.itemAction = ODA_DRAWENTIRE;
            draw.itemState = GetFocus() == button ? ODS_FOCUS : 0;
            draw.hwndItem = button;
            draw.hDC = screen.dc();
            draw.rcItem = rect;
            Check(bar.DrawButton(draw) && GdiFlush(), "无法绘制带键盘焦点的工具栏按钮");
            const auto pixel = RGB(GetBValue(color), GetGValue(color), GetRValue(color));
            LONG count = 0;
            for (LONG y = 0; y < rect.bottom; ++y)
                for (LONG x = 0; x < rect.right; ++x)
                    if (screen.Pixel(x, y) == pixel) ++count;
            return count;
        };
        const auto previous = bar.colors_;
        bar.colors_ = CaptureToolbar::ContrastColors(RGB(0, 0, 0), RGB(255, 255, 255), RGB(255, 255, 0),
                                                      RGB(0, 0, 0), RGB(180, 180, 180));
        const LONG inactive = countColor(Button::Cancel, RGB(255, 255, 0));
        SetFocus(control(Button::Cancel));
        Check(countColor(Button::Cancel, RGB(255, 255, 0)) > inactive + Dip(36, area.dpi) * 2 &&
              countColor(Button::Copy, RGB(255, 255, 0)) > Dip(36, area.dpi) * 2,
              "高对比度下没有清晰的键盘焦点或复制主操作");
        save(area, L"18-高对比度-键盘焦点.png");
        view.tool = EditTool::Rectangle;
        view.paletteOpen = true;
        bar.Layout(area, area, editor.selection_, view, nullptr);
        const auto slider = control(Button::Size);
        SetFocus(slider);
        Check(IsWindowVisible(slider) && !key(VK_LEFT) && !key(VK_RIGHT) && GetFocus() == slider &&
              countColor(Button::Red, kToolbarColors.front()) > 0, "滑块左右键被截获或主题改变了色板的真实颜色");
        save(area, L"18-高对比度-色板与滑块.png");
        for (const UINT msg : {WM_SETTINGCHANGE, WM_SYSCOLORCHANGE}) {
            bar.colors_.surface = previous.surface ^ 0x00ffffffu;
            SendMessageW(editor.window_, msg, 0, 0);
            Check(bar.colors_.surface == previous.surface && bar.colors_.contrast == previous.contrast &&
                  GetFocus() == slider, "系统主题变化后未恢复真实配色或丢失焦点");
        }
        SetFocus(editor.window_);
    }

    // 用同一套实际控件模拟多种工作区。比较主栏和复制按钮的完整矩形，避免只验证按钮
    // 仍可见却漏掉切换形状、颜色、箭头时发生的换行与整栏跳动。
    static void TestToolbarPlacement(HINSTANCE instance) {
        const UniqueHandle<HWND, DestroyWindow> owner(CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"布局测试",
            WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, nullptr));
        DesktopFrame frame;
        frame.bounds = {0, 0, 1366, 728};
        Check(owner && frame.image.Resize(1366, 728) == S_OK, "无法创建布局测试画面");
        std::ranges::fill(frame.image.pixels(), 0xffe4edf6u);
        for (int y = 48; y < 680; ++y)
            std::fill_n(frame.image.pixels().data() + y * 1366 + 52, 1262,
                        y < 124 ? 0xff234963u : y % 60 < 2 ? 0xffdce6efu : 0xfffcfdffu);
        SelectionOverlay editor;
        struct CloseEditor {
            SelectionOverlay& overlay;
            ~CloseEditor() { overlay.Close(); }
        } cleanup{editor};
        Check(editor.Open(instance, owner.get(), frame, {0, 0}, DefaultShortcuts()) == S_OK, "无法打开布局测试遮罩");
        TestToolbarAccess(editor);
        auto& bar = editor.toolbar_;
        const auto index = [](ToolbarButton item) { return static_cast<std::size_t>(item); };
        const auto visible = [&](ToolbarButton item) { return IsWindowVisible(bar.controls_[index(item)]) != FALSE; };
        const auto center = [](RECT r) { return POINT{(r.left + r.right) / 2, (r.top + r.bottom) / 2}; };
        const auto save = [&](const wchar_t* file, LONG width = 1366, LONG height = 728) {
            Surface screen(width, height);
            editor.PaintSelection(screen.dc());
            screen.SaveEvidence(editor.window_, file);
        };
        const auto checkLayout = [&](const ToolbarArea& area) {
            RECT hit{};
            for (const auto& rect : {bar.main_, bar.options_, bar.palette_, bar.dimension_}) {
                if (IsRectEmpty(&rect)) continue;
                Check(IntersectRect(&hit, &area.bounds, &rect) && EqualRect(&hit, &rect), "工具栏或尺寸标签越出工作区");
            }
            Check(!IntersectRect(&hit, &bar.main_, &bar.options_) && !IntersectRect(&hit, &bar.main_, &bar.palette_) &&
                  !IntersectRect(&hit, &bar.options_, &bar.palette_), "展开参数或色板时面板互相覆盖");
            Check(!IsRectEmpty(&bar.dimension_) && !bar.Contains(center(bar.dimension_)), "尺寸标签仍会拦截画布点击");
            Check(visible(ToolbarButton::Copy) && visible(ToolbarButton::Cancel), "缺少复制或取消入口");
        };
        for (const UINT dpi : {96u, 120u, 144u, 192u}) {
            const ToolbarArea area{frame.bounds, dpi};
            for (const RECT bounds : {frame.bounds, RECT{0, 0, 840, 420}, RECT{546, 280, 1366, 728}}) {
                editor.selection_ = bounds;
                ToolbarView view;
                bar.Layout(area, area, bounds, view, nullptr);
                const auto main = bar.main_, copy = bar.controlBounds_[index(ToolbarButton::Copy)];
                Check(!IsRectEmpty(&main) && !IsRectEmpty(&copy) && bar.IsGrip(center(bar.grip_)), "缺少主栏、复制按钮或拖柄");
                const bool sample = dpi == 144 && EqualRect(&bounds, &frame.bounds);
                if (sample) save(L"06-全屏主栏.png");
                for (const auto tool : {EditTool::Rectangle, EditTool::Arrow, EditTool::Text}) {
                    view.tool = tool;
                    for (const bool palette : {false, true}) {
                        view.paletteOpen = palette;
                        bar.Layout(area, area, bounds, view, nullptr);
                        Check(EqualRect(&bar.main_, &main) && EqualRect(&bar.controlBounds_[index(ToolbarButton::Copy)], &copy),
                              "展开参数和颜色后主栏或复制按钮发生位移");
                        Check(!IsRectEmpty(&bar.options_) && (!palette || !IsRectEmpty(&bar.palette_)), "工具选项未显示");
                        checkLayout(area);
                        if (sample && tool == EditTool::Rectangle && palette) save(L"06-展开形状与色板.png");
                    }
                }
            }
        }
        const ToolbarArea narrow{{0, 0, 420, 600}, 96};
        editor.selection_ = narrow.bounds;
        ToolbarView view;
        bar.Layout(narrow, narrow, editor.selection_, view, nullptr);
        checkLayout(narrow);
        Check(visible(ToolbarButton::Select) && visible(ToolbarButton::More) &&
              !visible(ToolbarButton::Reselect) && bar.overflow_[index(ToolbarButton::Reselect)],
              "窄屏未将低频工具折叠到更多菜单");
        save(L"06-窄屏折叠.png", 420, 600);

        // 在同一工作区拖动到可用空白位置。再将主栏拖出画布，实际位置仍须可操作。
        const ToolbarArea wide{frame.bounds, 144};
        editor.selection_ = frame.bounds;
        bar.Layout(wide, wide, editor.selection_, view, nullptr);
        const auto before = bar.main_;
        bar.MoveBy({-80, -160});
        bar.Layout(wide, wide, editor.selection_, view, nullptr);
        Check(!EqualRect(&before, &bar.main_) && bar.IsGrip(center(bar.grip_)), "拖动后主栏未移动或拖柄失效");
        checkLayout(wide);
        save(L"06-拖动主栏.png");
        bar.MoveBy({10000, 10000});
        bar.Layout(wide, wide, editor.selection_, view, nullptr);
        checkLayout(wide);

        editor.PressButton(ToolbarButton::Pen);
        // 回到真实工作区和显示器 DPI，经过遮罩的拖拽入口验证取消时只还原工具栏位置。
        editor.LayoutPanel();
        const auto originalBar = bar.main_;
        const auto grip = center(bar.grip_);
        editor.BeginDrag({grip.x + frame.bounds.left, grip.y + frame.bounds.top});
        Check(editor.drag_ == SelectionOverlay::Drag::Toolbar && GetCapture() == editor.window_,
              "点击拖柄没有开始移动工具栏");
        editor.UpdateDrag({grip.x + frame.bounds.left - 80, grip.y + frame.bounds.top - 140});
        Check(!EqualRect(&bar.main_, &originalBar), "拖拽没有改变主栏位置");
        MSG cancel{};
        cancel.hwnd = editor.window_;
        cancel.message = WM_KEYDOWN;
        cancel.wParam = VK_ESCAPE;
        Check(editor.HandleKey(cancel) && editor.drag_ == SelectionOverlay::Drag::None &&
              GetCapture() != editor.window_ && EqualRect(&bar.main_, &originalBar) &&
              EqualRect(&editor.selection_, &frame.bounds) && !editor.invalidated(),
              "Esc 没有还原主栏或误取消了截图");
        MSG toggle{};
        toggle.hwnd = editor.window_;
        toggle.message = WM_KEYDOWN;
        toggle.wParam = VK_F4;
        Check(editor.HandleKey(toggle) && !visible(ToolbarButton::Copy) && IsRectEmpty(&bar.main_) &&
              IsRectEmpty(&bar.dimension_), "F4 没有隐藏工具栏及标签");
        for (const POINT corner : {POINT{0, 0}, POINT{1365, 0}, POINT{0, 727}, POINT{1365, 727}}) {
            Check(!bar.Contains(corner), "隐藏面板仍然拦截角落");
            editor.BeginDrag(corner);
            Check(editor.drag_ == SelectionOverlay::Drag::Mark, "画笔不能从全屏选区角落起笔");
            editor.EndDrag({corner.x ? corner.x - 26 : 26, corner.y ? corner.y - 26 : 26});
            Check(!visible(ToolbarButton::Copy), "落笔后工具栏自动弹回");
        }
        save(L"06-隐藏工具栏四角标注.png");
        Check(editor.HandleKey(toggle) && visible(ToolbarButton::Copy) && editor.HasAnnotations(),
              "F4 未能恢复工具栏或丢失标注");
        editor.shortcuts_[ShortcutIndex(Shortcut::Undo)] = {0, VK_F4};
        Check(editor.HandleKey(toggle) && visible(ToolbarButton::Copy) && editor.history_.can_redo(),
              "F4 覆盖了用户自定义的快捷键");
    }

    // 工具栏拖动中可能同步重绘。等 UpdateDrag 返回后才读更新区会漏掉已被 BeginPaint
    // 消费的部分，因此在真实 WM_PAINT 之前记录更新区，将同一绘制入口提交到保留上一帧
    // 内容的 DIB。这里不主动使任何区域失效，也不截断系统的窗口过程。
    struct ToolbarPaintProbe {
        SelectionOverlay& editor;
        Surface& screen;
        PaintBuffer buffer;
        std::exception_ptr failure;

        void Paint(HWND window) {
            Region dirty(CreateRectRgn(0, 0, 0, 0));
            Check(dirty && GetUpdateRgn(window, dirty.get(), FALSE) != ERROR, "无法取得工具栏实际更新区");
            RECT box{};
            if (GetRgnBox(dirty.get(), &box) == NULLREGION) return;
            const auto dc = screen.dc();
            const int saved = SaveDC(dc);
            Check(saved && SelectClipRgn(dc, dirty.get()) != ERROR, "无法设置工具栏重绘裁剪区");
            // BeginPaint 的目的 DC 会裁掉当前子控件，旧控件移开后留下的位置应由父窗补齐。
            if (GetWindowLongPtrW(window, GWL_STYLE) & WS_CLIPCHILDREN) {
                for (HWND child = GetWindow(window, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
                    RECT rect{};
                    if (!IsWindowVisible(child) || !GetWindowRect(child, &rect)) continue;
                    MapWindowPoints(nullptr, window, reinterpret_cast<POINT*>(&rect), 2);
                    ExcludeClipRect(dc, rect.left, rect.top, rect.right, rect.bottom);
                }
            }
            {
                BufferedPaint paint(buffer, dc, box);
                editor.PaintSelection(paint.dc());
            }
            RestoreDC(dc, saved);
        }

        static LRESULT CALLBACK Proc(HWND window, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR data) noexcept {
            auto& self = *reinterpret_cast<ToolbarPaintProbe*>(data);
            if (msg == WM_PAINT && !self.failure) {
                try { self.Paint(window); }
                catch (...) { self.failure = std::current_exception(); }
            }
            if (msg == WM_NCDESTROY) RemoveWindowSubclass(window, Proc, id);
            return DefSubclassProc(window, msg, wp, lp);
        }
    };

    // 每次移动均在鼠标处理返回时和系统清空已有重绘请求后各核对一遍。第一遍捕获快速移动
    // 中露出的旧底板，第二遍捕获松手仍未消失的边缘、按钮、调色板、数值和尺寸提示。
    // 只把当前可见的原生子窗口绘制到新位置，旧位置一直保留，直至生产代码真正发起重绘。
    static void TestToolbarDragPaint(HINSTANCE instance) {
        const UniqueHandle<HWND, DestroyWindow> owner(CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"拖影测试",
            WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, nullptr));
        DesktopFrame frame;
        frame.bounds = {0, 0, 1366, 728};
        Check(owner && frame.image.Resize(1366, 728) == S_OK, "无法创建工具栏拖影测试场景");
        for (int y = 0; y < 728; ++y) {
            auto* row = frame.image.pixels().data() + y * 1366;
            std::fill_n(row, 1366, y < 116 ? 0xff244f70u : y % 48 < 2 ? 0xffadc5d9u : 0xffe7eff6u);
            if (y > 135 && y % 48 >= 18 && y % 48 < 29)
                std::fill_n(row + 82, 320 + (y / 48) % 4 * 136, 0xff91adc5u);
        }
        enum class Scene { Palette, Selection, Hover };
        bool immediateError = false, settledError = false;
        for (const auto scene : {Scene::Palette, Scene::Selection, Scene::Hover}) {
            SelectionOverlay editor;
            Surface screen(1366, 728), reference(1366, 728), before(1366, 728);
            ToolbarPaintProbe probe{editor, screen, {}, {}};
            struct CloseEditor {
                SelectionOverlay& overlay;
                ~CloseEditor() { overlay.Close(); }
            } cleanup{editor};
            Check(editor.Open(instance, owner.get(), frame, {640, 312}, DefaultShortcuts()) == S_OK,
                  "无法打开工具栏拖影测试窗口");
            auto& bar = editor.toolbar_;
            const bool palette = scene == Scene::Palette, hover = scene == Scene::Hover;
            const RECT selection{180, 180, 1120, 460};
            if (hover) editor.hoverWindow_ = {32, 8, 1310, 636};
            else editor.ChooseArea(selection);
            if (palette) {
                editor.PressButton(ToolbarButton::Pen);
                editor.PressButton(ToolbarButton::Color);
                editor.Status(L"已复制 HEX 色值");
                Check(!IsRectEmpty(&bar.palette_) && !IsRectEmpty(&bar.options_) && !IsRectEmpty(&bar.status_) &&
                      !IsRectEmpty(&bar.sizeLabel_), "拖动测试缺少参数、色板、文字或状态标签");
            }
            const auto flush = [&] {
                Check(RedrawWindow(editor.window_, nullptr, nullptr, RDW_UPDATENOW | RDW_ALLCHILDREN) != FALSE,
                      "无法处理工具栏已有重绘请求");
            };
            flush();
            editor.PaintSelection(screen.dc());
            screen.DrawChildren(editor.window_);
            const auto controls = bar.controlBounds_;
            if (palette) {
                Check(BitBlt(before.dc(), 0, 0, 1366, 728, screen.dc(), 0, 0, SRCCOPY), "无法保存拖动前的按钮图标");
                screen.SaveEvidence(nullptr, L"26-拖动前.png");
            }
            Check(SetWindowSubclass(editor.window_, ToolbarPaintProbe::Proc, 1, reinterpret_cast<DWORD_PTR>(&probe)),
                  "无法监测工具栏拖动重绘");
            const auto initial = bar.main_, label = bar.dimension_;
            const POINT start{(bar.grip_.left + bar.grip_.right) / 2, (bar.grip_.top + bar.grip_.bottom) / 2};
            const auto copy = bar.controls_[static_cast<std::size_t>(ToolbarButton::Copy)];
            // 即使父窗重绘和完整参考都漏掉按钮，也不能把空底板判为正确。将新位置的关键
            // 图标与拖动前真实子控件的非底色像素比较，允许系统文字抗锯齿在边缘略有变化。
            const auto verifyIcons = [&] {
                const auto surface = bar.colors_.surface;
                const auto background = RGB(GetBValue(surface), GetGValue(surface), GetRValue(surface));
                for (const auto button : {ToolbarButton::Cancel, ToolbarButton::Copy, ToolbarButton::Blue, ToolbarButton::Size}) {
                    const auto index = static_cast<std::size_t>(button);
                    const auto old = controls[index], now = bar.controlBounds_[index];
                    Check(!IsRectEmpty(&old) && now.right - now.left == old.right - old.left &&
                          now.bottom - now.top == old.bottom - old.top, "拖动时按钮或色板丢失");
                    int ink = 0, matching = 0;
                    for (LONG y = old.top; y < old.bottom; ++y) {
                        for (LONG x = old.left; x < old.right; ++x) {
                            const auto pixel = before.Pixel(x, y);
                            if (pixel == background) continue;
                            ++ink;
                            if (screen.Pixel(now.left + x - old.left, now.top + y - old.top) == pixel) ++matching;
                        }
                    }
                    Check(ink > 10 && matching * 2 >= ink, "拖动中的关闭图标、复制按钮、色块或笔宽滑块没有随栏显示");
                }
            };
            const auto verify = [&](bool settled, const wchar_t* file) {
                if (probe.failure) std::rethrow_exception(probe.failure);
                screen.DrawChildren(editor.window_);
                editor.PaintSelection(reference.dc());
                reference.DrawChildren(editor.window_);
                Check(GdiFlush() != FALSE, "无法同步工具栏拖动绘制");
                if (file) screen.SaveEvidence(nullptr, file);
                if (palette && settled) verifyIcons();
                bool& failed = settled ? settledError : immediateError;
                if (failed) return;
                for (int y = 0; y < 728; ++y) {
                    for (int x = 0; x < 1366; ++x) {
                        if (screen.Pixel(x, y) == reference.Pixel(x, y)) continue;
                        std::cerr << (settled ? "重绘后" : "拖动中") << "工具栏残影，场景 " << static_cast<int>(scene)
                                  << "，首个差异像素 " << x << ',' << y << '\n';
                        screen.SaveEvidence(nullptr, settled ? L"26-异常-重绘后残影.png" : L"26-异常-拖动残影.png");
                        reference.SaveEvidence(nullptr, settled ? L"26-参考-重绘后.png" : L"26-参考-拖动中.png");
                        failed = true;
                        return;
                    }
                }
            };
            editor.BeginDrag(start);
            Check(editor.drag_ == SelectionOverlay::Drag::Toolbar && GetCapture() == editor.window_,
                  "未从真实工具栏拖柄开始拖动");
            // 先跨越选区边缘，再以数个相邻位置擦过尺寸标签和抓手。既覆盖整体错位，
            // 也覆盖相邻两帧高度重叠、只露出一两行旧像素的情形。
            const auto move = [&](LONG x, LONG y, const wchar_t* file = nullptr) {
                editor.UpdateDrag({start.x + x - initial.left, start.y + y - initial.top});
                verify(false, file);
                flush();
                verify(true, nullptr);
            };
            move(108, 308, palette ? L"26-拖动中.png" : nullptr);
            move(109, 309);
            move(114, 314);
            move(108, label.top);
            if (!hover) {
                Check(!EqualRect(&label, &bar.dimension_), "工具栏未经过尺寸标签，缺少避让测试");
                move(108, selection.top - 3);
            }
            const POINT end{start.x + 126 - initial.left, start.y + 368 - initial.top};
            editor.EndDrag(end);
            Check(editor.drag_ == SelectionOverlay::Drag::None && GetCapture() != editor.window_ &&
                  (hover || IsWindowVisible(copy)), "拖动结束后未释放捕获或未恢复真实按钮");
            verify(false, nullptr);
            flush();
            verify(true, palette ? L"26-松开后.png" : hover ? L"26-悬停底图恢复.png" : L"26-选区抓手恢复.png");
            RemoveWindowSubclass(editor.window_, ToolbarPaintProbe::Proc, 1);
        }
        Check(!settledError, "处理待绘制区域后仍有工具栏残影");
        Check(!immediateError, "工具栏移动时旧位置未及时恢复");
    }

    // 只和本线程的原生“更多”弹出菜单交互。菜单循环内的异常不能越过窗口过程，
    // 因此先收起菜单，再在发起测试的调用栈上报告失败。
    struct OutputMenuProbe {
        const CaptureToolbar* toolbar = nullptr;
        bool conflict = false;
        bool checked = false;
        bool escapeSent = false;
        const wchar_t* evidence = nullptr;
        const wchar_t* groupedEvidence = nullptr;
        const wchar_t* quickEvidence = nullptr;
        std::exception_ptr failure;
        static constexpr UINT_PTR timer = 0x504f;

        // 逐项读取原生弹出菜单，核对命令 ID、可用状态和说明。折叠的按钮必须恰好出现一次，
        // 当前不可用的操作不可经菜单绕过。首尾、连续分隔线都会产生没有内容的分组。
        bool Inspect(HMENU menu) const noexcept {
            if (!toolbar) return false;
            constexpr UINT base = 4000;
            constexpr UINT command = base + static_cast<UINT>(ToolbarButton::SaveAndCopy);
            constexpr UINT quick = base + static_cast<UINT>(ToolbarButton::QuickSave);
            const auto* expected = conflict ? L"保存并复制" : L"保存并复制（Ctrl+Shift+S）";
            const auto* quickLabel = conflict ? L"快速保存" : L"快速保存（Ctrl+Alt+S）";
            const int count = GetMenuItemCount(menu);
            if (count < 2 || GetMenuItemID(menu, 0) != command || GetMenuItemID(menu, 1) != quick) return false;
            std::array<bool, CaptureToolbar::kCount> seen{};
            bool separated = true;
            for (int n = 0; n < count; ++n) {
                const UINT state = GetMenuState(menu, n, MF_BYPOSITION);
                if (state & MF_SEPARATOR) {
                    if (separated) return false;
                    separated = true;
                    continue;
                }
                separated = false;
                const UINT id = GetMenuItemID(menu, n);
                if (id < base || id - base >= seen.size()) return false;
                const auto index = id - base;
                wchar_t caption[256]{};
                if (seen[index] || !GetMenuStringW(menu, id, caption, 256, MF_BYCOMMAND) ||
                    lstrcmpW(caption, toolbar->tooltipText_[index].data()) ||
                    ((state & (MF_DISABLED | MF_GRAYED)) != 0) != !IsWindowEnabled(toolbar->controls_[index]))
                    return false;
                if (id == command && (lstrcmpW(caption, expected) || (state & (MF_DISABLED | MF_GRAYED)))) return false;
                if (id == quick && (lstrcmpW(caption, quickLabel) || (state & (MF_DISABLED | MF_GRAYED)))) return false;
                if (id == base + static_cast<UINT>(ToolbarButton::SnapWindow) &&
                    bool(state & MF_CHECKED) != toolbar->view_.snapWindow) return false;
                if (id == base + static_cast<UINT>(ToolbarButton::Magnifier) &&
                    bool(state & MF_CHECKED) != toolbar->view_.magnifier) return false;
                seen[index] = true;
            }
            return !separated && seen == toolbar->overflow_;
        }

        static LRESULT CALLBACK Proc(HWND window, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR data) noexcept {
            auto& self = *reinterpret_cast<OutputMenuProbe*>(data);
            if (msg == WM_INITMENUPOPUP) self.checked = self.Inspect(reinterpret_cast<HMENU>(wp));
            if (msg == WM_ENTERIDLE && wp == MSGF_MENU && !self.escapeSent) {
                try {
                    const HWND popup = reinterpret_cast<HWND>(lp);
                    RECT client{};
                    Check(self.checked && GetWindowThreadProcessId(popup, nullptr) == GetCurrentThreadId() &&
                          GetClientRect(popup, &client), "更多菜单分组、命令范围、可用状态或快捷键说明不准确");
                    if (self.evidence || self.groupedEvidence || self.quickEvidence) {
                        Surface screen(client.right, client.bottom);
                        SendMessageW(popup, WM_PRINT, reinterpret_cast<WPARAM>(screen.dc()), PRF_CLIENT | PRF_ERASEBKGND);
                        if (self.evidence) screen.SaveEvidence(popup, self.evidence);
                        if (self.groupedEvidence) screen.SaveEvidence(popup, self.groupedEvidence);
                        if (self.quickEvidence) screen.SaveEvidence(popup, self.quickEvidence);
                    }
                    // WM_ENTERIDLE 后系统会等待新消息。仅调用 EndMenu 可能要等到保护定时器到期才返回。
                    // 给本线程的菜单循环投递 Esc，立即唤醒并按真实键盘路径收起菜单，不向系统注入输入。
                    self.escapeSent = PostMessageW(window, WM_KEYDOWN, VK_ESCAPE, 1) != FALSE;
                    Check(self.escapeSent, "无法向更多菜单投递 Esc");
                } catch (...) {
                    self.failure = std::current_exception();
                    EndMenu();
                    PostMessageW(window, WM_NULL, 0, 0);
                }
                return 0;
            }
            if (msg == WM_TIMER && wp == timer) { self.escapeSent = false; EndMenu(); return 0; }
            if (msg == WM_NCDESTROY) RemoveWindowSubclass(window, Proc, id);
            return DefSubclassProc(window, msg, wp, lp);
        }
    };

    // 普通截图、长图与用户改键三种情况均使用真实窗口。只读取投递的消息并模拟返回编辑，
    // 不创建应用控制器，不触发保存对话框或剪贴板写入。
    static void TestSaveAndCopy(HINSTANCE instance) {
        const UniqueHandle<HWND, DestroyWindow> owner(CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"输出测试",
            WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, nullptr));
        DesktopFrame frame;
        frame.bounds = {0, 0, 1200, 750};
        Check(owner && frame.image.Resize(1200, 750) == S_OK, "创建组合输出测试画面失败");
        std::ranges::fill(frame.image.pixels(), 0xffe4edf6u);
        const RECT bounds{150, 95, 1060, 510};
        for (const bool document : {false, true}) for (const bool conflict : {false, true}) {
            OutputMenuProbe probe;
            probe.conflict = conflict;
            if (!document) probe.evidence = conflict ? L"07-自定义快捷键优先.png" : L"07-保存并复制.png";
            if (!document) probe.quickEvidence = conflict ? L"25-改键后更多菜单.png" : L"25-快速保存菜单.png";
            else if (!conflict) probe.quickEvidence = L"25-长图快速保存菜单.png";
            auto keys = DefaultShortcuts();
            if (conflict) {
                keys[ShortcutIndex(Shortcut::Save)] = {MOD_CONTROL | MOD_SHIFT, 'S'};
                keys[ShortcutIndex(Shortcut::Pin)] = {MOD_CONTROL | MOD_ALT, 'S'};
            }
            SelectionOverlay editor;
            struct CloseEditor {
                SelectionOverlay& overlay;
                ~CloseEditor() { overlay.Close(); }
            } cleanup{editor};
            const auto opened = document ? editor.OpenEditor(instance, owner.get(), frame, bounds, keys, AnnotationHistory{})
                                         : editor.Open(instance, owner.get(), frame, {150, 95}, keys);
            Check(opened == S_OK, "无法创建输出测试会话");
            if (!document) {
                editor.selection_ = bounds;
                editor.LayoutPanel();
                if (!conflict) {
                    // 窄屏下组合输出必须能和已折叠的低频工具同时出现。
                    const ToolbarArea narrow{{0, 0, 520, 650}, 96};
                    editor.toolbar_.Layout(narrow, narrow, bounds, ToolbarView{}, nullptr);
                }
            }
            const auto expect = [&](OverlayAction expected) {
                MSG action{};
                Check(PeekMessageW(&action, owner.get(), kOverlayAction, kOverlayAction, PM_REMOVE) &&
                      action.wParam == static_cast<WPARAM>(expected) && action.lParam == reinterpret_cast<LPARAM>(editor.window_) &&
                      !PeekMessageW(&action, owner.get(), kOverlayAction, kOverlayAction, PM_REMOVE),
                      "输出命令丢失、重复或被错误映射");
                editor.Retry(nullptr);
            };
            const HWND more = editor.toolbar_.controls_[static_cast<std::size_t>(ToolbarButton::More)];
            probe.toolbar = &editor.toolbar_;
            if (!document) probe.groupedEvidence = conflict ? L"18-常规更多菜单.png" : L"18-窄屏更多菜单.png";
            else if (!conflict) probe.groupedEvidence = L"18-长图更多菜单.png";
            Check(IsWindowVisible(more) && SetWindowSubclass(editor.window_, OutputMenuProbe::Proc, 1,
                  reinterpret_cast<DWORD_PTR>(&probe)) && SetTimer(editor.window_, OutputMenuProbe::timer, 2000, nullptr),
                  "未找到可用的更多菜单");
            if (conflict) {
                MSG key{};
                key.hwnd = editor.window_;
                key.message = WM_SYSKEYDOWN;
                key.wParam = VK_F10;
                BYTE state[256]{};
                SetFocus(editor.window_);
                Check(SetKeyboardState(state) && editor.HandleKey(key) && GetFocus() == editor.window_,
                      "F10 未打开菜单或关闭后未恢复画布键盘操作");
            } else SendMessageW(more, BM_CLICK, 0, 0);
            KillTimer(editor.window_, OutputMenuProbe::timer);
            if (probe.failure) std::rethrow_exception(probe.failure);
            Check(probe.escapeSent && !editor.pending_ && !editor.invalidated(), "Esc 未正常收起更多菜单或退出了截图");
            editor.PressButton(ToolbarButton::SaveAndCopy);
            expect(OverlayAction::SaveAndCopy);
            // 用户把 Ctrl+Alt+S 绑定给贴图后，菜单仍须保留快速保存入口，按键则只触发贴图。
            editor.PressButton(ToolbarButton::QuickSave);
            expect(OverlayAction::QuickSave);
            const auto shortcut = [&](UINT key, UINT modifiers, OverlayAction expected) {
                BYTE state[256]{};
                state[VK_CONTROL] = 0x80;
                if (modifiers & MOD_SHIFT) state[VK_SHIFT] = 0x80;
                if (modifiers & MOD_ALT) state[VK_MENU] = 0x80;
                MSG msg{};
                msg.hwnd = editor.window_;
                msg.message = modifiers & MOD_ALT ? WM_SYSKEYDOWN : WM_KEYDOWN;
                msg.wParam = key;
                Check(SetKeyboardState(state) && editor.HandleKey(msg), "未处理输出快捷键");
                expect(expected);
                if (modifiers & MOD_ALT) {
                    msg.lParam = MAKELPARAM(1, KF_REPEAT);
                    Check(editor.HandleKey(msg) && !editor.pending_, "按住快速保存快捷键触发了重复输出");
                }
                state[VK_CONTROL] = state[VK_SHIFT] = state[VK_MENU] = 0;
                SetKeyboardState(state);
            };
            shortcut('S', MOD_SHIFT, conflict ? OverlayAction::Save : OverlayAction::SaveAndCopy);
            shortcut('S', MOD_ALT, conflict ? OverlayAction::Pin : OverlayAction::QuickSave);
            shortcut('C', 0, OverlayAction::Copy);
            if (!conflict) {
                shortcut('S', 0, OverlayAction::Save);
                shortcut('T', 0, OverlayAction::Pin);
            }
        }
    }

    // 模拟两笔横跨左右裁剪线的实心标注。按行核对整个合成图，防止裁掉左边栏后使用
    // 原宽度作为输出步长，或将标注额外平移一次。整个过程只接收分段命令，不触发文件对话框。
    static void TestSideCrop(HINSTANCE instance) {
        using Drag = SelectionOverlay::Drag;
        using Button = ToolbarButton;
        const UniqueHandle<HWND, DestroyWindow> owner(CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"分段输出测试",
            WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, nullptr));
        DesktopFrame frame;
        frame.bounds = {0, 0, 520, 3400};
        Check(owner && frame.image.Resize(520, 3400) == S_OK, "无法准备四边裁剪图像");
        for (int y = 0; y < 3400; ++y) {
            auto* row = frame.image.pixels().data() + y * 520;
            std::fill_n(row, 520, 0xffd2e4f1u);
            std::fill(row + 70, row + 450, y % 64 < 2 ? 0xffd5e1ebu : 0xfffbfcfeu);
            if (y % 64 >= 23 && y % 64 < 34)
                std::fill_n(row + 104, 155 + (y / 64) % 4 * 31, 0xff8eabc2u);
            row[71] = 0xff214000u | static_cast<std::uint32_t>(y);
        }
        SelectionOverlay editor;
        struct CloseEditor {
            SelectionOverlay& overlay;
            ~CloseEditor() { overlay.Close(); }
        } cleanup{editor};
        Check(editor.OpenEditor(instance, owner.get(), frame, {60, 80, 580, 620}, DefaultShortcuts(),
                                AnnotationHistory{}) == S_OK, "无法打开四边裁剪窗口");
        const auto press = [](HWND button) {
            Check(IsWindowVisible(button) && IsWindowEnabled(button), "裁剪或分段导出按钮不可见");
            SendMessageW(button, BM_CLICK, 0, 0);
        };
        const auto save = [&](const wchar_t* name) {
            RECT client{};
            GetClientRect(editor.window_, &client);
            Surface screen(client.right, client.bottom);
            editor.PaintEditor(screen.dc());
            screen.SaveEvidence(editor.window_, name);
        };
        press(editor.actualButton_);
        editor.CenterDocumentRow(1700);
        editor.PressButton(Button::Rectangle);
        editor.PressButton(Button::Solid);
        editor.PressButton(Button::Red);
        editor.BeginDrag({30, 1620});
        editor.EndDrag({174, 1664});
        editor.PressButton(Button::Blue);
        editor.BeginDrag({350, 1740});
        editor.EndDrag({493, 1780});
        editor.PressButton(Button::Select);
        Image baseline;
        Check(editor.Render(baseline) == S_OK && baseline.pixels()[1640 * 520 + 75] == 0xffef4444u &&
              baseline.pixels()[1750 * 520 + 441] == 0xff3b82f6u, "两笔跨界标注未正确提交");
        const auto checkOutput = [&](RECT area) {
            const auto source = editor.viewport_.SourceBounds();
            Image output;
            Check(EqualRect(&editor.selection_, &area) && EqualRect(&source, &area) &&
                  editor.Render(output) == S_OK && output.width() == area.right - area.left &&
                  output.height() == area.bottom - area.top, "四边裁剪的视口与实际输出尺寸不一致");
            for (int y = 0; y < output.height(); ++y) {
                const auto* actual = output.pixels().data() + y * output.width();
                const auto* expected = baseline.pixels().data() + (area.top + y) * 520 + area.left;
                Check(std::equal(actual, actual + output.width(), expected), "四边裁剪导致标注、行或列偏移");
            }
        };
        const auto drag = [&](bool left, bool overview, LONG delta) {
            const auto guides = editor.CropGeometry(overview);
            const auto rect = left ? guides.leftGrip : guides.rightGrip;
            const POINT center{(rect.left + rect.right) / 2, (rect.top + rect.bottom) / 2};
            const auto hit = editor.HitCropGrip(center);
            Check(!IsRectEmpty(&rect) && hit.edge == (left ? Drag::CropLeft : Drag::CropRight) &&
                  hit.overview == overview, "不能独立命中左右裁剪拖柄");
            editor.BeginCropDrag(hit, center.x);
            Check(editor.IsCropDrag() && GetCapture() == editor.window_, "左右裁剪拖动没有捕获鼠标");
            editor.UpdateCropDrag(center.x + delta);
        };
        press(editor.cropButton_);
        Check(editor.cropping_ && !IsWindowVisible(editor.splitButton_), "未应用裁剪时仍能分段导出");
        editor.SetCropPreview({0, 160, 520, 3240});
        drag(true, false, 70);
        editor.FinishCropDrag(true);
        drag(false, false, -70);
        editor.FinishCropDrag(true);
        const RECT cropped{70, 160, 450, 3240};
        Check(EqualRect(&editor.cropPreview_, &cropped) && EqualRect(&editor.selection_, &frame.bounds),
              "左右裁剪预览像素不准确或提前改写了输出");
        save(L"22-长图-左右边界预览.png");
        // 从缩略图拖过另一侧只能收窄至一列。失去鼠标捕获时须恢复最近一次预览。
        for (const bool left : {true, false}) {
            drag(left, true, left ? 10000 : -10000);
            Check(editor.cropPreview_.right - editor.cropPreview_.left == 1, "横向裁剪允许空图或翻转");
            ReleaseCapture();
            Check(!editor.IsCropDrag() && EqualRect(&editor.cropPreview_, &cropped), "失去捕获未恢复左右边界");
        }
        press(editor.applyCropButton_);
        checkOutput(cropped);
        save(L"22-长图-四边裁剪保留标注.png");
        editor.Command(Shortcut::Undo);
        checkOutput(frame.bounds);
        save(L"22-长图-撤销恢复完整标注.png");
        editor.Command(Shortcut::Redo);
        checkOutput(cropped);
        press(editor.splitButton_);
        MSG action{};
        Check(PeekMessageW(&action, owner.get(), kOverlayAction, kOverlayAction, PM_REMOVE) &&
              action.wParam == static_cast<WPARAM>(OverlayAction::Split) &&
              action.lParam == reinterpret_cast<LPARAM>(editor.window_) &&
              !PeekMessageW(&action, owner.get(), kOverlayAction, kOverlayAction, PM_REMOVE),
              "分段按钮未向当前长图投递唯一的分段导出请求");
        editor.Retry(nullptr);
        checkOutput(cropped);
    }

    // 主动结束有缺口的采集后，状态与窗口标题都应说明范围。继续编辑清除提示后，标题仍保留。
    // 对照模拟画面的所有像素，确保这些警示永远不会进入用户保存的截图。
    static void TestPartialEditor(HINSTANCE instance) {
        DesktopFrame frame;
        frame.bounds = {0, 0, 480, 1600};
        Check(frame.image.Resize(480, 1600) == S_OK, "无法准备部分长图");
        for (int y = 0; y < 1600; ++y)
            std::fill_n(frame.image.pixels().data() + 480 * y, 480, (y / 90) % 2 ? 0xfff7f9fbu : 0xffe4edf6u);
        SelectionOverlay editor;
        Check(editor.OpenEditor(instance, nullptr, frame, {0, 0, 480, 600},
                                DefaultShortcuts(), AnnotationHistory{}, true) == S_OK, "无法打开部分结果");
        RECT client{};
        GetClientRect(editor.window_, &client);
        Surface screen(client.right, client.bottom);
        editor.PaintEditor(screen.dc());
        screen.SaveEvidence(editor.window_, L"10-部分长图编辑.png");
        Check(editor.status_ && std::wstring_view(editor.status_).find(L"仅保留已截部分") != std::wstring_view::npos,
              "部分结果未显示提示");
        editor.PressButton(ToolbarButton::Arrow);
        wchar_t caption[80]{};
        GetWindowTextW(editor.window_, caption, 80);
        Image output;
        Check(std::wstring_view(caption).find(L"仅保留已截部分") != std::wstring_view::npos &&
              editor.Render(output) == S_OK && std::ranges::equal(output.pixels(), frame.image.pixels()),
              "部分结果的标题或导出像素错误");
        editor.Close();
    }

    // 从工具栏提交标注，再经选择工具、真实键盘分发及文字编辑框修改。长图故意滚到中段，
    // 使视口坐标和原图坐标不同。所有检查使用独立的模拟底图，合成图中不应带有选择框或手柄。
    static void TestObjectEditing(HINSTANCE instance) {
        const UniqueHandle<HWND, DestroyWindow> owner(CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"标注编辑测试",
            WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, nullptr));
        Check(bool(owner), "无法创建标注编辑测试窗口");
        for (const bool document : {false, true}) {
            using Button = ToolbarButton;
            using Drag = SelectionOverlay::Drag;
            constexpr std::uint32_t paper = 0xfff5f8fbu, red = 0xffef4444u, blue = 0xff3b82f6u, green = 0xff4ade80u;
            DesktopFrame frame;
            frame.bounds = {0, 0, 1200, document ? 2400 : 850};
            Check(frame.image.Resize(frame.bounds.right, frame.bounds.bottom) == S_OK, "创建标注测试底图失败");
            std::ranges::fill(frame.image.pixels(), paper);
            SelectionOverlay editor;
            struct CloseEditor {
                SelectionOverlay& overlay;
                ~CloseEditor() { overlay.Close(); }
            } cleanup{editor};
            const RECT area{120, 105, 1040, 560};
            const auto opened = document
                ? editor.OpenEditor(instance, owner.get(), frame, area, DefaultShortcuts(), AnnotationHistory{})
                : editor.Open(instance, owner.get(), frame, {120, 105}, DefaultShortcuts());
            Check(opened == S_OK, "打开标注编辑窗口失败");
            if (document) editor.CenterDocumentRow(1250);
            else {
                editor.BeginDrag({area.left, area.top});
                editor.EndDrag({area.right - 1, area.bottom - 1});
            }
            const auto at = [document](LONG x, LONG y) { return POINT{x, y + (document ? 950 : 0)}; };
            const RECT bounds = document ? frame.bounds : area;
            const auto draw = [&](Button tool, Button color, POINT first, POINT last) {
                editor.PressButton(tool);
                if (tool == Button::Rectangle) editor.PressButton(Button::Solid);
                editor.PressButton(color);
                editor.BeginDrag(first);
                editor.EndDrag(last);
            };
            const auto evidence = [&](const wchar_t* name) {
                RECT client{};
                GetClientRect(editor.window_, &client);
                Surface screen(client.right, client.bottom);
                if (document) editor.PaintEditor(screen.dc());
                else editor.PaintSelection(screen.dc());
                const auto file = std::wstring(document ? L"12-长图-" : L"12-普通-") + name + L".png";
                screen.SaveEvidence(editor.window_, file.c_str());
            };
            const auto key = [&](UINT code, bool ctrl = false) {
                BYTE state[256]{};
                if (ctrl) state[VK_CONTROL] = 0x80;
                MSG msg{};
                msg.hwnd = editor.window_;
                msg.message = WM_KEYDOWN;
                msg.wParam = code;
                Check(SetKeyboardState(state) && editor.HandleKey(msg), "对象编辑按键未处理");
                state[VK_CONTROL] = 0;
                SetKeyboardState(state);
            };
            Image output;
            const auto render = [&] {
                Check(EqualRect(&editor.selection_, &bounds) && editor.Render(output) == S_OK &&
                      output.width() == bounds.right - bounds.left && output.height() == bounds.bottom - bounds.top,
                      "编辑标注改变了选区或输出尺寸");
            };
            const auto pixel = [&](POINT point) {
                return output.pixels()[static_cast<std::size_t>(point.y - bounds.top) * output.width() + point.x - bounds.left];
            };
            const auto select = [&](POINT point) {
                editor.PressButton(Button::Select);
                editor.BeginDrag(point);
                Check(editor.drag_ == Drag::Object, "已提交的标注被当作选区或长图平移");
                editor.EndDrag(point);
                Check(editor.selectedId_ && editor.history_.Find(editor.selectedId_), "点选后未保留对象");
                return editor.selectedId_;
            };
            const auto overlap = at(395, 290), body = at(265, 257);
            draw(Button::Rectangle, Button::Red, at(220, 220), at(430, 310));
            draw(Button::Rectangle, Button::Blue, at(360, 270), at(560, 355));
            draw(Button::Arrow, Button::Black, at(790, 345), at(598, 245));
            editor.PressButton(Button::Text);
            editor.BeginDrag(at(245, 410));
            Check(editor.textEdit_ && SetWindowTextW(editor.textEdit_, L"待确认") && editor.FinishText(true),
                  "提交初始文字标注失败");
            render();
            Check(pixel(body) == red && pixel(overlap) == blue, "矩形实际层级或填充颜色错误");
            Image baseline;
            Check(editor.Render(baseline) == S_OK, "无法生成编辑前的合成像素");
            const auto restored = [&] {
                render();
                Check(std::ranges::equal(output.pixels(), baseline.pixels()), "撤销后像素、叠放次序或文字未精确还原");
            };

            // 选中下层红块，置顶后应覆盖蓝块，置底后恢复。单击本身不能占用撤销步数。
            const auto lower = select(body);
            restored();
            key(VK_HOME);
            render();
            Check(pixel(overlap) == red, "置顶后重叠区没有显示所选对象");
            evidence(L"置顶");
            select(body);
            key(VK_END);
            restored();
            key('Z', true);
            render();
            Check(pixel(overlap) == red, "撤销置底没有恢复置顶效果");
            key('Y', true);
            restored();
            Check(select(overlap) != lower, "重叠区没有优先命中最上层");
            key(VK_DELETE);
            render();
            Check(pixel(overlap) == red && pixel(at(495, 327)) == paper, "删除对象没有露出下层标注与原图");
            key('Z', true);
            restored();

            // 单独调整颜色与填充，各自可撤销。拖动途中按 Esc 只取消位移，提交后应能重做。
            select(body);
            editor.PressButton(Button::Green);
            render();
            Check(pixel(body) == green && pixel(overlap) == blue, "改色影响了错误的对象或层级");
            editor.PressButton(Button::Outline);
            render();
            Check(pixel(body) == paper, "改为空心后仍覆盖内部像素");
            key('Z', true);
            render();
            Check(pixel(body) == green, "撤销填充同时撤销了颜色");
            key('Z', true);
            restored();
            const auto moved = at(330, 190);
            select(body);
            editor.BeginDrag(body);
            editor.UpdateDrag(moved);
            key(VK_ESCAPE);
            restored();
            editor.BeginDrag(body);
            editor.UpdateDrag(moved);
            editor.EndDrag(moved);
            render();
            Check(pixel(body) == paper && pixel(moved) == red && editor.selectedId_ == lower, "移动后原位残留或对象编号改变");
            key('Z', true);
            restored();
            key('Y', true);
            render();
            Check(pixel(moved) == red && pixel(body) == paper, "重做没有恢复位移");
            evidence(L"移动矩形");
            key('Z', true);
            restored();

            // 选择箭身后分别调节两端，始终通过稳定编号重新查询当前版本，避免复用历史内部指针。
            const auto arrow = select(at(694, 295));
            editor.BeginDrag(at(598, 245));
            Check(editor.drag_ == Drag::Last, "箭头尖端未独立命中");
            editor.EndDrag(at(555, 190));
            editor.BeginDrag(at(790, 345));
            Check(editor.drag_ == Drag::First, "箭尾未独立命中");
            editor.EndDrag(at(730, 405));
            const auto* changed = editor.history_.Find(arrow);
            Check(changed && changed->first.x == 730 && changed->first.y == at(730, 405).y &&
                  changed->last.x == 555 && changed->last.y == at(555, 190).y, "调整箭头端点时移动了另一端");
            evidence(L"箭头端点");
            key('Z', true);
            key('Z', true);
            restored();

            // 只在实际字形上触发双击入口。Esc 放弃新草稿，重新修改后以同一编号替换原文。
            POINT ink{};
            for (int y = 410; y < 455 && !ink.x; ++y)
                for (int x = 245; x < 335; ++x)
                    if (pixel(at(x, y)) != paper) { ink = at(x, y); break; }
            Check(ink.x != 0, "未找到原文字像素");
            const auto text = select(ink);
            const auto editText = [&] {
                Check(editor.EditTextAt(ink) && editor.textEdit_ && editor.draft_.text == L"待确认",
                      "双击未打开原文字内容");
                SendMessageW(editor.textEdit_, EM_SETSEL, 0, -1);
                SendMessageW(editor.textEdit_, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L"请在周五确认"));
            };
            editText();
            SendMessageW(editor.textEdit_, WM_KEYDOWN, VK_ESCAPE, 0);
            restored();
            editText();
            evidence(L"双击修改文字");
            Check(editor.FinishText(true), "无法确认改字");
            const auto* replacement = editor.history_.Find(text);
            Check(replacement && replacement->text == L"请在周五确认", "文字未原位替换");
            key('Z', true);
            restored();
            // 撤销后双击查看原文，未改字就离开，不应新增空操作或破坏待重做的真实改字。
            Check(editor.history_.can_redo() && editor.EditTextAt(ink) && editor.textEdit_ &&
                  editor.FinishText(true) && editor.history_.can_redo(), "未改文字就提交仍占用历史并清除了重做");
            key('Y', true);
            const auto* redone = editor.history_.Find(text);
            Check(redone && redone->text == L"请在周五确认", "查看文字后不能重做原来的改字操作");
            key('Z', true);
            restored();
            editor.PressButton(Button::Select);
            editor.BeginDrag(at(895, 443));
            Check(editor.drag_ == (document ? Drag::Pan : Drag::Move), "点击空白处不再能移动选区或平移长图");
            editor.AbortDrag();
        }
    }

    // 在尺寸对话框自己的模态消息循环中填写真实编辑框。只操作本测试线程上由遮罩打开的
    // 窗口，验证错误时保留现场、取消时不改选区。异常回到调用方后再抛出，避免穿过窗口过程。
    struct SizeProbe {
        static constexpr UINT_PTR timer = 0x5053;
        UINT initialWidth{}, initialHeight{}, width{}, height{};
        bool cancel = false, checked = false;
        std::exception_ptr failure;

        static LRESULT CALLBACK Proc(HWND owner, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) noexcept {
            if (msg != WM_TIMER || wp != timer) return DefSubclassProc(owner, msg, wp, lp);
            auto& self = *reinterpret_cast<SizeProbe*>(data);
            const HWND dialog = FindWindowW(L"#32770", nullptr);
            if (!dialog || GetWindow(dialog, GW_OWNER) != owner || !IsWindowVisible(dialog) ||
                GetWindowThreadProcessId(dialog, nullptr) != GetCurrentThreadId()) return 0;
            KillTimer(owner, timer);
            try {
                Check(GetDlgItemInt(dialog, IDC_SELECTION_WIDTH, nullptr, FALSE) == self.initialWidth &&
                      GetDlgItemInt(dialog, IDC_SELECTION_HEIGHT, nullptr, FALSE) == self.initialHeight,
                      "尺寸对话框没有带入当前物理像素宽高");
                const auto type = [&](UINT width, UINT height) {
                    Check(SetDlgItemInt(dialog, IDC_SELECTION_WIDTH, width, FALSE) &&
                          SetDlgItemInt(dialog, IDC_SELECTION_HEIGHT, height, FALSE), "无法输入选区宽高");
                };
                if (self.cancel) {
                    // 宽度为零和高度超出整张截图应分别提示，不许悄悄裁小、套用或关窗。
                    for (const bool badWidth : {true, false}) {
                        type(badWidth ? 0u : self.width, badWidth ? self.height : 851u);
                        SendDlgItemMessageW(dialog, IDOK, BM_CLICK, 0, 0);
                        wchar_t hint[256]{};
                        Check(IsWindowVisible(dialog) && GetDlgItemTextW(dialog, IDC_SELECTION_HINT, hint, 256) &&
                              std::wcsstr(hint, badWidth ? L"宽度" : L"高度") &&
                              GetFocus() == GetDlgItem(dialog, badWidth ? IDC_SELECTION_WIDTH : IDC_SELECTION_HEIGHT),
                              "非法宽高未提示对应字段并移入输入焦点");
                    }
                }
                type(self.width, self.height);
                if (!self.cancel) {
                    RECT client{};
                    Check(GetClientRect(dialog, &client) != FALSE, "读取选区宽高窗口失败");
                    Surface screen(client.right, client.bottom);
                    SendMessageW(dialog, WM_PRINT, reinterpret_cast<WPARAM>(screen.dc()), PRF_CLIENT | PRF_ERASEBKGND);
                    screen.SaveEvidence(dialog, L"16-输入物理像素宽高.png");
                }
                Check(GetDlgItem(dialog, IDOK) && GetDlgItem(dialog, IDCANCEL), "尺寸输入框缺少应用或取消按钮");
                SendDlgItemMessageW(dialog, self.cancel ? IDCANCEL : IDOK, BM_CLICK, 0, 0);
                self.checked = true;
            } catch (...) {
                self.failure = std::current_exception();
            }
            // 正常时 EndDialog 已结束模态循环。若验证失败或按钮没有响应，则退出，避免测试挂起。
            if (IsWindowVisible(dialog)) PostMessageW(dialog, WM_CLOSE, 0, 0);
            return 0;
        }
    };

    // 在遮罩背后放置真实的无边框顶层窗口，窗口识别经由正式的 Z 序查询。
    // 冻结画面按同一矩形合成，不读屏、不移动系统鼠标，也不修改自动识别偏好。
    static void TestWindowSelection(HINSTANCE instance) {
        using Button = ToolbarButton;
        const UniqueHandle<HWND, DestroyWindow> owner(CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"选区测试",
            WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, nullptr));
        const UniqueHandle<HWND, DestroyWindow> target(CreateWindowExW(0, L"STATIC", L"模拟窗口",
            WS_POPUP, 140, 126, 860, 430, nullptr, nullptr, instance, nullptr));
        RECT bounds{};
        DesktopFrame frame;
        frame.bounds = {0, 0, 1200, 850};
        Check(owner && target && GetWindowRect(target.get(), &bounds) &&
              bounds.left == 140 && bounds.top == 126 && bounds.right == 1000 && bounds.bottom == 556 &&
              frame.image.Resize(1200, 850) == S_OK, "无法创建自动识别窗口的模拟场景");
        ShowWindow(target.get(), SW_SHOWNOACTIVATE);
        std::ranges::fill(frame.image.pixels(), 0xffdce8f2u);
        for (LONG y = bounds.top; y < bounds.bottom; ++y) {
            const auto color = y < 188 ? 0xff255572u : y % 54 < 2 ? 0xffdce6efu : 0xfffcfdffu;
            auto* row = frame.image.pixels().data() + y * 1200;
            std::fill(row + bounds.left, row + bounds.right, color);
            if (y > 216 && y % 54 >= 21 && y % 54 < 32)
                std::fill_n(row + 192, 260 + (y / 54) % 3 * 116, 0xffacc6dau);
        }
        SelectionOverlay editor;
        struct CloseEditor {
            SelectionOverlay& overlay;
            ~CloseEditor() { overlay.Close(); }
        } cleanup{editor};
        const POINT start{260, 240};
        Check(editor.Open(instance, owner.get(), frame, start, DefaultShortcuts()) == S_OK, "无法打开精确选区遮罩");
        const auto evidence = [&](const wchar_t* file) {
            Surface screen(1200, 850);
            editor.PaintSelection(screen.dc());
            screen.SaveEvidence(editor.window_, file);
        };
        const auto expect = [&](RECT rect, const char* reason) {
            Check(EqualRect(&editor.selection_, &rect) && !editor.pending_ && !editor.invalidated(), reason);
        };
        const auto key = [&](UINT code, bool ctrl = false, bool shift = false) {
            // 只修改隔离线程消息队列的键盘状态，让生产匹配逻辑处理 Ctrl、Shift 组合。
            BYTE state[256]{};
            if (ctrl) state[VK_CONTROL] = 0x80;
            if (shift) state[VK_SHIFT] = 0x80;
            MSG msg{};
            msg.hwnd = editor.window_;
            msg.message = WM_KEYDOWN;
            msg.wParam = code;
            Check(SetKeyboardState(state) && editor.HandleKey(msg), "精确选区快捷键未被遮罩消费");
            state[VK_CONTROL] = state[VK_SHIFT] = 0;
            SetKeyboardState(state);
        };

        editor.HoverWindow(start);
        Check(EqualRect(&editor.hoverWindow_, &bounds) && IsRectEmpty(&editor.selection_),
              "悬停未识别遮罩背后的可见窗口，或提前提交了选区");
        evidence(L"16-悬停预选窗口.png");
        editor.HoverWindow({90, 340});
        Check(IsRectEmpty(&editor.hoverWindow_), "移出窗口后仍保留悬停框");
        editor.HoverWindow(start);
        editor.BeginDrag(start);
        editor.EndDrag(start);
        expect(bounds, "原地单击未选中完整窗口");
        evidence(L"16-单击选中窗口.png");

        // 即使只移动一个物理像素，也应当按首尾像素框选，不得套用悬停窗口范围。
        editor.PressButton(Button::Reselect);
        editor.HoverWindow(start);
        editor.BeginDrag(start);
        editor.EndDrag({261, 241});
        expect({260, 240, 262, 242}, "极短拖动被误判为窗口单击");
        editor.PressButton(Button::Reselect);
        editor.HoverWindow(start);
        editor.BeginDrag(start);
        editor.UpdateDrag({420, 350});
        editor.EndDrag({799, 539});
        expect({260, 240, 800, 540}, "窗口内部拖动不能按实际指针范围框选");
        key(VK_LEFT);
        expect({259, 240, 799, 540}, "方向键移动未保持原宽高");
        key(VK_DOWN, false, true);
        expect({259, 250, 799, 550}, "Shift 加方向键未移动十像素");
        key(VK_RIGHT, true);
        expect({259, 250, 800, 550}, "Ctrl 加方向键未固定左边并调整宽度");
        key(VK_UP, true, true);
        const RECT adjusted{259, 250, 800, 540};
        expect(adjusted, "Ctrl、Shift 加方向键未按十像素调整高度");
        evidence(L"16-自由框选后微调.png");

        const auto inputSize = [&](bool cancel) {
            SizeProbe probe{};
            probe.initialWidth = 541;
            probe.initialHeight = 290;
            probe.width = 640;
            probe.height = 360;
            probe.cancel = cancel;
            Check(SetWindowSubclass(editor.window_, SizeProbe::Proc, 1, reinterpret_cast<DWORD_PTR>(&probe)) &&
                  SetTimer(editor.window_, SizeProbe::timer, 40, nullptr), "无法监视尺寸对话框");
            if (cancel) key('D', true);
            else editor.PressButton(Button::ExactSize);
            KillTimer(editor.window_, SizeProbe::timer);
            RemoveWindowSubclass(editor.window_, SizeProbe::Proc, 1);
            if (probe.failure) std::rethrow_exception(probe.failure);
            Check(probe.checked, "未打开精确尺寸对话框");
        };
        inputSize(true);
        expect(adjusted, "取消输入尺寸改变了原选区");
        inputSize(false);
        expect({259, 250, 899, 610}, "应用宽高后未按左上角锚定物理像素");
        Image output;
        Check(editor.Render(output) == S_OK && output.width() == 640 && output.height() == 360,
              "选区显示尺寸和实际输出尺寸不一致");
        evidence(L"16-精确选区640×360.png");
        editor.SetLastArea({780, 560, 1210, 850});
        Check(IsRectEmpty(&editor.lastArea_), "屏幕布局变化后仍可复用不完整的选区");
        const RECT last{780, 560, 1200, 850};
        editor.SetLastArea(last);
        editor.PressButton(Button::ReuseArea);
        expect(last, "未复用上一次截图的原始物理范围");
        key(VK_RIGHT, false, true);
        key(VK_DOWN, true);
        expect(last, "贴边选区越过冻结帧或改变了宽高");
        editor.PressButton(Button::Reselect);
        key('R', true);
        expect(last, "等待框选时不能通过快捷键复用上次选区");
        evidence(L"16-复用上次选区.png");

        // 直接模拟关闭偏好的会话状态，避免调用会持久化用户选项的开关命令。
        editor.PressButton(Button::Reselect);
        editor.snapWindow_ = false;
        editor.HoverWindow(start);
        editor.BeginDrag(start);
        editor.EndDrag(start);
        Check(IsRectEmpty(&editor.hoverWindow_) && IsRectEmpty(&editor.selection_),
              "关闭识别后单击仍自动选中了窗口");
    }

    // 第一次手工框选后销毁窗口，第二次只传递物理范围。两张冻结帧使用不同的内容，
    // 验证“再截上次区域”读取的是新屏幕，而且可以继续编辑，绝不自动保存或发布旧图。
    static void TestRepeatSelection(HINSTANCE instance) {
        const UniqueHandle<HWND, DestroyWindow> owner(CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"重复截图测试",
            WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, nullptr));
        Check(bool(owner), "无法创建重复截图测试窗口");
        constexpr RECT area{155, 124, 1055, 574};
        RECT previous{};
        for (const bool repeat : {false, true}) {
            DesktopFrame frame;
            frame.bounds = {0, 0, 1200, 850};
            Check(frame.image.Resize(1200, 850) == S_OK, "无法创建重复截图底图");
            std::ranges::fill(frame.image.pixels(), 0xffe8eff5u);
            for (LONG y = area.top; y < area.bottom; ++y) {
                auto* row = frame.image.pixels().data() + y * frame.image.width();
                const LONG offset = y - area.top;
                std::fill(row + area.left, row + area.right, offset < 68 ?
                          (repeat ? 0xff116556u : 0xff2d5989u) : 0xffffffffu);
                if (offset >= 93 && offset % 56 < 22) {
                    const LONG length = 160 + ((offset / 56) * (repeat ? 97 : 51)) % 540;
                    std::fill_n(row + area.left + 45, length, repeat ? 0xff63bca2u : 0xff759fcbu);
                }
            }
            SelectionOverlay editor;
            struct CloseEditor {
                SelectionOverlay& overlay;
                ~CloseEditor() { overlay.Close(); }
            } cleanup{editor};
            Check(editor.Open(instance, owner.get(), frame, {area.left, area.top}, DefaultShortcuts(), false) == S_OK,
                  "无法打开重复截图窗口");
            if (!repeat) {
                Check(!editor.ReuseLastArea() && IsRectEmpty(&editor.selection_), "首次截图凭空出现了历史范围");
                editor.PressButton(ToolbarButton::QuickSave);
                Check(!editor.pending_, "无选区时仍允许快速保存");
                editor.BeginDrag({area.left, area.top});
                editor.EndDrag({area.right - 1, area.bottom - 1});
                previous = editor.selection_;
            } else {
                editor.SetLastArea({area.left, area.top, 1210, area.bottom});
                Check(!editor.ReuseLastArea() && IsRectEmpty(&editor.selection_),
                      "显示器变化后将超界的旧选区静默裁短");
                editor.SetLastArea(previous);
                Check(editor.ReuseLastArea(), "新截图未恢复上次区域");
            }
            Image output;
            Check(EqualRect(&editor.selection_, &area) && !editor.pending_ && !editor.invalidated() &&
                  !editor.HasAnnotations() && editor.Render(output) == S_OK &&
                  output.width() == area.right - area.left && output.height() == area.bottom - area.top,
                  "复用范围改变尺寸、携带旧标注或直接退出截图");
            for (int y = 0; y < output.height(); ++y) {
                const auto* row = output.pixels().data() + y * output.width();
                const auto* source = frame.image.pixels().data() + (area.top + y) * frame.image.width() + area.left;
                Check(std::equal(row, row + output.width(), source), "重复截图仍使用原画面或偏移了物理坐标");
            }
            Surface screen(1200, 850);
            editor.PaintSelection(screen.dc());
            screen.SaveEvidence(editor.window_, repeat ? L"25-原区域新画面.png" : L"25-首次框选.png");
            if (repeat) {
                editor.NudgeSelection(VK_RIGHT, false, false);
                Check(editor.selection_.left == area.left + 1 && editor.selection_.right == area.right + 1,
                      "复用区域后不能继续编辑");
            }
        }
    }

    // 使用单像素色样与实际提交的实心标注区分原图、合成图和经过缩放的屏幕像素。
    // 复制入口只接收当前测试线程的内存记录器。失败重试、按键重复都不触碰系统剪贴板。
    static void TestMagnifier(HINSTANCE instance) {
        using Button = ToolbarButton;
        const UniqueHandle<HWND, DestroyWindow> owner(CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"取色测试",
            WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, nullptr));
        Check(bool(owner), "无法创建放大镜测试窗口");
        struct ColorSink {
            HWND owner{};
            wchar_t text[48]{};
            unsigned calls{};
            HRESULT result = S_OK;
        };
        static thread_local ColorSink sink;
        for (const bool document : {false, true}) {
            DesktopFrame frame;
            frame.bounds = {0, 0, 1200, document ? 3200 : 850};
            Check(frame.image.Resize(frame.bounds.right, frame.bounds.bottom) == S_OK, "无法创建放大镜测试图片");
            std::ranges::fill(frame.image.pixels(), 0xffd8e6f0u);
            const LONG row = document ? 1600 : 360;
            const POINT sample{524, row}, marked{600, row};
            for (LONG y = row - 134; y < row + 135; ++y) {
                auto* pixels = frame.image.pixels().data() + y * 1200;
                std::fill_n(pixels + 320, 560, y % 44 < 2 ? 0xffcedbeau : 0xfffcfdffu);
                if (y >= row - 24 && y <= row + 24) std::fill_n(pixels + 500, 49, 0xff4b88acu);
            }
            frame.image.pixels()[row * 1200 + sample.x] = 0xff0c2238u;
            SelectionOverlay editor;
            struct CloseEditor {
                SelectionOverlay& overlay;
                ~CloseEditor() { overlay.Close(); }
            } cleanup{editor};
            const RECT area{160, 112, 1020, 565};
            const auto opened = document
                ? editor.OpenEditor(instance, owner.get(), frame, area, DefaultShortcuts(), AnnotationHistory{})
                : editor.Open(instance, owner.get(), frame, sample, DefaultShortcuts(), false);
            Check(opened == S_OK, "无法打开放大镜测试遮罩");
            sink = {};
            editor.colorCopy_ = [](HWND window, const wchar_t* text) noexcept -> HRESULT {
                ++sink.calls;
                sink.owner = window;
                if (!text || std::wcslen(text) >= std::size(sink.text)) return E_INVALIDARG;
                std::copy_n(text, std::wcslen(text) + 1, sink.text);
                return sink.result;
            };
            if (document) editor.CenterDocumentRow(row);
            else {
                editor.BeginDrag({area.left, area.top});
                editor.EndDrag({area.right - 1, area.bottom - 1});
            }
            editor.PressButton(Button::Rectangle);
            editor.PressButton(Button::Solid);
            editor.PressButton(Button::Red);
            editor.BeginDrag({588, row - 24});
            editor.EndDrag({720, row + 24});
            editor.PressButton(Button::Select);
            Image baseline;
            Check(editor.Render(baseline) == S_OK && editor.HasAnnotations(), "未生成标注合成参考图");
            const auto key = [&](UINT code, bool shift = false, bool repeat = false) {
                Check(editor.colorCopy_ != nullptr, "取色测试缺少隔离复制入口");
                BYTE state[256]{};
                if (shift) state[VK_SHIFT] = 0x80;
                MSG msg{};
                msg.hwnd = editor.window_;
                msg.message = WM_KEYDOWN;
                msg.wParam = code;
                msg.lParam = repeat ? MAKELPARAM(1, KF_REPEAT) : 1;
                Check(SetKeyboardState(state) && editor.HandleKey(msg), "取色按键没有经过编辑器处理");
                state[VK_SHIFT] = 0;
                SetKeyboardState(state);
            };
            const auto copy = [&](const wchar_t* expected, bool shift = false) {
                const auto before = sink.calls;
                key('C', shift);
                Check(sink.calls == before + 1 && sink.owner == editor.window_ && !lstrcmpW(sink.text, expected) &&
                      !editor.pending_ && !editor.invalidated(), "取色格式、通道顺序或复制次数不正确");
                key('C', shift, true);
                Check(sink.calls == before + 1, "按住取色键时发生重复复制");
            };
            const auto pointAt = [&](POINT source) {
                if (!document) return source;
                const auto pixel = editor.viewport_.ToClient({source.x, source.y, source.x + 1, source.y + 1});
                return POINT{pixel.left, pixel.top};
            };
            MONITORINFO monitor{};
            monitor.cbSize = sizeof(monitor);
            RECT visible{};
            Check(GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &monitor) &&
                  IntersectRect(&visible, &frame.bounds, &monitor.rcMonitor), "无法读取放大镜测试屏幕范围");
            const auto inspect = [&](POINT source, const wchar_t* file, std::uint32_t color) {
                RECT client{}, clipped{};
                const auto point = pointAt(source);
                editor.UpdateLens(point);
                const auto lens = editor.lens_;
                const auto work = document ? editor.viewport_.canvas : visible;
                Check(GetClientRect(editor.window_, &client) && IntersectRect(&clipped, &work, &lens) &&
                      EqualRect(&clipped, &lens) && !PtInRect(&lens, point) &&
                      editor.samplePixel_.x == source.x && editor.samplePixel_.y == source.y,
                      "放大镜越过客户区、挡住取样点或选错原图像素");
                if (!file) return;
                Surface screen(client.right, client.bottom);
                if (document) editor.PaintEditor(screen.dc());
                else editor.PaintSelection(screen.dc());
                // 网格中心在完整面板 236 × 240 逻辑像素的 (118, 84)，按实际面板尺寸换算。
                const LONG x = lens.left + (lens.right - lens.left) / 2;
                const LONG y = lens.top + MulDiv(lens.bottom - lens.top, 84, 240);
                GdiFlush();
                Check(screen.Pixel(x, y) == color, "放大镜中心像素与实际合成颜色不一致");
                screen.SaveEvidence(editor.window_, file);
            };
            key('M');
            Check(editor.magnifier_, "M 未开启放大镜");
            if (!document) {
                // 四角都位于选区外。此处肉眼可见的是暗色遮罩，复制和中心格仍需使用冻结帧颜色。
                for (const POINT edge : {POINT{0, 0}, POINT{visible.right - 1, 0}, POINT{0, visible.bottom - 1}})
                    inspect(edge, nullptr, 0);
                inspect({visible.right - 1, visible.bottom - 1}, L"17-普通-右下角.png", 0xd8e6f0u);
                copy(L"#D8E6F0");
            }
            const auto zoom = [&](double scale) {
                auto& view = editor.viewport_;
                const auto before = view;
                view.zoom = scale;
                view.scrollX = marked.x * scale - (view.canvas.right - view.canvas.left) / 2.0;
                view.scrollY = row * scale - (view.canvas.bottom - view.canvas.top) / 2.0;
                view.Clamp();
                editor.RefreshEditorView(before);
                Check(view.scrollY > 0 && view.zoom == scale, "长图未进入缩放和滚动后的测试视口");
            };
            if (document) zoom(0.5);
            inspect(sample, document ? L"17-长图-缩小取单像素.png" : L"17-普通-单像素取色.png", 0x0c2238u);
            copy(L"#0C2238");
            copy(L"rgb(12, 34, 56)", true);
            if (document) zoom(2.0);
            inspect(marked, document ? L"17-长图-放大取标注.png" : L"17-普通-标注取色.png", 0xef4444u);
            sink.result = E_FAIL;
            copy(L"#EF4444");
            Check(editor.status_ && std::wcsstr(editor.status_, L"重试"), "复制失败未保留重试入口");
            sink.result = S_OK;
            copy(L"#EF4444");
            Image output;
            Check(editor.Render(output) == S_OK && output.width() == baseline.width() && output.height() == baseline.height() &&
                  std::ranges::equal(output.pixels(), baseline.pixels()), "放大镜或色值提示污染了导出结果");
            editor.PressButton(Button::Magnifier);
            Check(!editor.magnifier_ && IsRectEmpty(&editor.lens_), "工具栏关闭放大镜后还有残影范围");
            editor.PressButton(Button::Magnifier);
            inspect(marked, nullptr, 0);
            // C 正在用于输入文字时必须交回原生控件。裁剪中的画布有另一套鼠标语义，也不能取色。
            const auto calls = sink.calls;
            if (document) editor.BeginCrop();
            else {
                editor.PressButton(Button::Text);
                editor.BeginDrag(sample);
            }
            editor.UpdateLens(pointAt(sample));
            MSG message{};
            message.hwnd = document ? editor.window_ : editor.textEdit_;
            message.message = WM_KEYDOWN;
            message.wParam = 'C';
            Check(message.hwnd && IsRectEmpty(&editor.lens_) && !editor.HandleKey(message) && sink.calls == calls,
                  "输入文字或裁剪时仍显示放大镜或截获了 C 键");
            if (document) editor.EndCrop(false);
            else editor.FinishText(false);
            key(VK_ESCAPE);
            Check(!editor.magnifier_ && !editor.pending_ && !editor.invalidated(), "Esc 没有先退出取色模式");
        }
    }

    // 用同一套原图坐标操作普通选区和滚到中段的缩放长图。两个编辑窗口依次创建，
    // 仅通过隔离注册表共享工具样式。标注内容、自动序号和撤销记录必须留在各自的窗口中。
    static void TestNewAnnotations(HINSTANCE instance) {
        using Button = ToolbarButton;
        const UniqueHandle<HWND, DestroyWindow> owner(CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"标注工具测试",
            WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, nullptr));
        Check(bool(owner), "创建标注工具测试窗口失败");
        constexpr std::uint32_t paper = 0xfff5f8fbu, black = 0xff0f172au, red = 0xffef4444u;
        for (const bool document : {false, true}) {
            const auto at = [document](LONG x, LONG y) { return POINT{x, y + (document ? 950 : 0)}; };
            DesktopFrame frame;
            frame.bounds = {0, 0, 1200, document ? 2600 : 850};
            Check(frame.image.Resize(frame.bounds.right, frame.bounds.bottom) == S_OK, "创建新工具测试底图失败");
            std::ranges::fill(frame.image.pixels(), paper);
            // 用深浅交错的短行模拟表单正文。荧光笔应保留行间明暗，遮挡则应完全消除明暗差异。
            for (const int row : {220, 310}) {
                for (int y = row - 4; y < row + 4; ++y) {
                    const auto offset = static_cast<std::size_t>(at(0, y).y) * frame.image.width();
                    for (int x = 302; x < 920; x += 74)
                        std::fill_n(frame.image.pixels().data() + offset + x, 56, 0xff8294acu);
                }
            }
            SelectionOverlay editor;
            struct CloseEditor {
                SelectionOverlay& overlay;
                ~CloseEditor() { overlay.Close(); }
            } cleanup{editor};
            const RECT area{120, 105, 1040, 620};
            const auto opened = document
                ? editor.OpenEditor(instance, owner.get(), frame, area, DefaultShortcuts(), AnnotationHistory{})
                : editor.Open(instance, owner.get(), frame, {area.left, area.top}, DefaultShortcuts(), false);
            Check(opened == S_OK, "无法打开标注工具测试窗口");
            if (document) {
                editor.viewport_.zoom = 0.75;
                editor.CenterDocumentRow(at(0, 360).y);
                Check(editor.viewport_.scrollY > 0, "长图未滚到新工具测试区域");
            } else {
                editor.BeginDrag({area.left, area.top});
                editor.EndDrag({area.right - 1, area.bottom - 1});
            }
            const RECT bounds = document ? frame.bounds : area;
            const auto evidence = [&](const wchar_t* name) {
                RECT client{};
                GetClientRect(editor.window_, &client);
                Surface screen(client.right, client.bottom);
                if (document) editor.PaintEditor(screen.dc());
                else editor.PaintSelection(screen.dc());
                const auto file = std::wstring(document ? L"23-长图-" : L"23-普通-") + name + L".png";
                screen.SaveEvidence(editor.window_, file.c_str());
            };
            Image output;
            const auto render = [&] {
                Check(editor.Render(output) == S_OK && output.width() == bounds.right - bounds.left &&
                      output.height() == bounds.bottom - bounds.top, "新工具改变了原图输出范围");
            };
            const auto pixel = [&](POINT p) {
                return output.pixels()[static_cast<std::size_t>(p.y - bounds.top) * output.width() + p.x - bounds.left];
            };
            const auto select = [&](POINT point, EditTool expected) {
                editor.PressButton(Button::Select);
                editor.BeginDrag(point);
                Check(editor.drag_ == SelectionOverlay::Drag::Object, "未命中新工具标注");
                editor.EndDrag(point);
                const auto* mark = editor.history_.Find(editor.selectedId_);
                Check(mark && mark->tool == expected, "选中了错误的标注");
                return editor.selectedId_;
            };
            const auto slider = editor.toolbar_.controls_[static_cast<std::size_t>(Button::Size)];
            const auto adjust = [&](int value) {
                Check(IsWindowVisible(slider) && IsWindowEnabled(slider), "标注参数滑块不可用");
                SendMessageW(slider, TBM_SETPOS, TRUE, value);
                SendMessageW(editor.window_, WM_HSCROLL, TB_ENDTRACK, reinterpret_cast<LPARAM>(slider));
                Check(editor.toolbar_.SliderValue() == value, "松开滑块后参数未保留");
            };
            const auto verifyNumber = [&](POINT center, int expected) {
                const auto* mark = editor.history_.HitTest(center, 0);
                Check(mark && mark->tool == EditTool::Number && mark->number == expected &&
                      mark->first.x == center.x && mark->first.y == center.y && mark->textSize == 30 &&
                      mark->color == kToolbarColors[3], "自动序号、圆心或大小与输入不符");
            };

            // 连续单击无需拖动。一笔撤销后不能跳号，重新应用后接着原序号递增。
            const auto one = at(235, 220), two = at(235, 310);
            editor.PressButton(Button::Number);
            Check(editor.history_.NextNumber() == 1 && IsWindowVisible(slider) &&
                  editor.toolbar_.SliderValue() == (document ? 30 : 24), "首个编号或跨窗口字号错误");
            if (!document) {
                editor.PressButton(Button::Blue);
                adjust(30);
            }
            for (const auto center : {one, two}) {
                editor.BeginDrag(center);
                editor.EndDrag(center);
            }
            verifyNumber(one, 1);
            verifyNumber(two, 2);
            editor.Command(Shortcut::Undo);
            Check(!editor.history_.HitTest(two, 0) && editor.history_.NextNumber() == 2, "撤销编号仍占用序号");
            editor.Command(Shortcut::Redo);
            verifyNumber(two, 2);
            Check(editor.history_.NextNumber() == 3, "重做后自动序号未恢复");

            // 在弯曲草稿上按住 Shift，最终笔迹应退回一条水平线。导出像素分别取自
            // 原来的浅色底和深色短行，防止重复叠色、实心覆盖或只在预览中出现笔迹。
            editor.PressButton(Button::Highlighter);
            Check(editor.style_.color == (document ? 2u : 1u) && editor.toolbar_.SliderValue() == (document ? 20 : 16),
                  "荧光笔初始颜色或独立笔宽错误");
            if (!document) {
                editor.PressButton(Button::Green);
                adjust(20);
            }
            editor.BeginDrag(at(290, 220));
            editor.UpdateDrag(at(405, 186));
            editor.UpdateDrag(at(524, 246), true);
            editor.EndDrag(at(724, 232), true);
            const auto light = at(366, 220);
            const auto* stroke = editor.history_.HitTest(light, 0);
            Check(stroke && stroke->tool == EditTool::Highlighter && stroke->width == 20 &&
                  stroke->path.size() == 2 && stroke->last.y == light.y, "Shift 荧光笔未转为水平直线");
            render();
            const auto tinted = pixel(light);
            Check(tinted != paper && tinted != 0xff4ade80u && tinted != pixel(at(335, 220)) &&
                  pixel(at(335, 220)) != 0xff8294acu && pixel(at(405, 186)) == paper,
                  "荧光笔未透出原内容、未混色或保留了折线路径");
            evidence(L"荧光笔");

            // 反向拖出遮挡，两个端点及不同底色处均须不透明，边界外的像素须保持原样。
            editor.PressButton(Button::Redact);
            Check(editor.style_.color == 5 && !IsWindowVisible(slider), "实心遮挡默认颜色错误或显示了无效滑块");
            const auto left = at(438, 288), right = at(755, 332);
            editor.BeginDrag(right);
            editor.EndDrag(left);
            render();
            Check(pixel(left) == black && pixel(right) == black && pixel(at(530, 310)) == black &&
                  pixel(at(590, 310)) == black && pixel(at(437, 288)) == paper, "实心遮挡漏出原文或越界");
            select(at(550, 310), EditTool::Redact);
            editor.PressButton(Button::Red);
            render();
            Check(pixel(left) == red && pixel(right) == red, "既有遮挡改色后边界失效");
            editor.PressButton(Button::Redact);
            Check(editor.style_.color == 5, "编辑现有遮挡改写了新遮挡的默认颜色");
            editor.Command(Shortcut::Undo);
            render();
            Check(pixel(at(530, 310)) == black, "撤销遮挡改色后未恢复原色");

            // 移动荧光笔时整条路径一起移动。移动编号保留数字；删除末号再撤销，只恢复该对象。
            const auto moved = at(366, 250);
            select(light, EditTool::Highlighter);
            editor.BeginDrag(light);
            editor.EndDrag(moved);
            render();
            Check(pixel(light) == paper && pixel(moved) == tinted, "移动荧光笔留下残影或未移动路径");
            editor.Command(Shortcut::Undo);
            select(one, EditTool::Number);
            editor.BeginDrag(one);
            editor.EndDrag(at(190, 220));
            verifyNumber(at(190, 220), 1);
            editor.Command(Shortcut::Undo);
            verifyNumber(one, 1);
            select(two, EditTool::Number);
            editor.RemoveObject();
            Check(editor.history_.NextNumber() == 2 && !editor.history_.HitTest(two, 0), "删除编号后序号错误");
            editor.Command(Shortcut::Undo);
            verifyNumber(two, 2);

            // 每种工具使用不等长的横纵位移，先切换 Shift 检查实时草稿，再检查正式提交的端点。
            // 线段和箭头命中中点，实心矩形和椭圆命中中心，均不依赖抗锯齿边缘的颜色。
            const auto constrained = [&](Button button, EditTool tool, POINT first, POINT last) {
                editor.PressButton(button);
                if (button == Button::Rectangle || button == Button::Ellipse) editor.PressButton(Button::Solid);
                editor.PressButton(Button::Red);
                editor.BeginDrag(first);
                editor.UpdateDrag(last, true);
                const auto end = editor.draft_.last;
                Check(end.x != first.x && std::abs(end.x - first.x) == std::abs(end.y - first.y) &&
                      (end.x < first.x) == (last.x < first.x) && (end.y < first.y) == (last.y < first.y),
                      "按住 Shift 后角度、正方形或正圆约束错误");
                editor.UpdateDrag(last, false);
                Check(editor.draft_.last.x == last.x && editor.draft_.last.y == last.y, "松开 Shift 后仍强制吸附");
                editor.EndDrag(last, true);
                const POINT center{(first.x + end.x) / 2, (first.y + end.y) / 2};
                const auto* mark = editor.history_.HitTest(center, 2);
                Check(mark && mark->tool == tool && mark->last.x == end.x && mark->last.y == end.y,
                      "Shift 预览与提交后的标注不一致");
            };
            constrained(Button::Line, EditTool::Line, at(206, 404), at(326, 496));
            constrained(Button::Arrow, EditTool::Arrow, at(430, 517), at(550, 425));
            constrained(Button::Rectangle, EditTool::Rectangle, at(634, 403), at(748, 493));
            constrained(Button::Ellipse, EditTool::Ellipse, at(958, 517), at(844, 427));
            editor.PressButton(Button::Highlighter);
            Check(editor.style_.color == 2 && editor.toolbar_.SliderValue() == 20, "切换工具丢失荧光笔样式");
            editor.PressButton(Button::Number);
            Check(editor.style_.color == 3 && editor.toolbar_.SliderValue() == 30 &&
                  editor.history_.NextNumber() == 3, "其他标注影响了编号样式或自动序号");
            render();
            Check(pixel(light) == tinted && pixel(at(530, 310)) == black &&
                  pixel(at(691, 460)) == red && pixel(at(901, 460)) == red, "编辑后旧标注或新形状未正确输出");
            evidence(L"自动编号与约束绘制");
        }
    }

    // Open 和 Resume 会尝试激活编辑窗口，在独立桌面运行这组用例，避免抢占用户焦点。
    // 创建失败时直接报错。测试线程退出后再关闭桌面，始终不切换用户的输入桌面。
    static void TestRecoveryOnPrivateDesktop(HINSTANCE instance) {
        const auto name = L"Picolet_Paint_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64());
        const UniqueHandle<HDESK, CloseDesktop> desktop(CreateDesktopW(name.c_str(), nullptr, nullptr, 0,
            DESKTOP_CREATEWINDOW | DESKTOP_CREATEMENU | DESKTOP_ENUMERATE | DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS,
            nullptr));
        Check(bool(desktop), "无法创建恢复测试桌面");
        std::exception_ptr failure;
        std::thread thread([&] {
            try {
                Check(SetThreadDesktop(desktop.get()) != FALSE, "无法绑定恢复测试桌面");
                TestInterruptedSelection(instance);
                TestTextAnchor(instance);
                TestToolbarPlacement(instance);
                TestToolbarDragPaint(instance);
                TestSaveAndCopy(instance);
                TestPartialEditor(instance);
                TestSideCrop(instance);
                TestObjectEditing(instance);
                TestWindowSelection(instance);
                TestRepeatSelection(instance);
                TestMagnifier(instance);
                TestNewAnnotations(instance);
            } catch (...) { failure = std::current_exception(); }
        });
        thread.join();
        if (failure) std::rethrow_exception(failure);
    }

    static void TestSelection(HINSTANCE instance) {
        DesktopFrame frame; frame.bounds = {0, 0, 1200, 850};
        Check(SUCCEEDED(frame.image.Resize(1200, 850)), "创建普通截图测试帧失败");
        for (std::size_t i = 0; i < frame.image.pixels().size(); ++i) frame.image.pixels()[i] = 0xff000000u | ((i * 191) & 0xffffff);
        SelectionOverlay editor; Prepare(editor, frame, instance, false);
        editor.selection_ = {120, 180, 620, 600};
        const ToolbarArea area{{0, 0, 1200, 850}, 96};
        editor.toolbar_.Layout(area, area, editor.selection_, ToolbarView{}, nullptr);
        Surface screen(1200, 850), reference(1200, 850);
        editor.PaintSelection(screen.dc());
        for (const auto selection : {RECT{350, 280, 850, 700}, RECT{250, 0, 900, 600}, RECT{80, 100, 700, 700}}) {
            Clear(editor.toolbar_);
            const auto previous = editor.selection_; editor.selection_ = selection;
            editor.toolbar_.LayoutDimension(area, selection); editor.RepaintSelection(previous, false);
            PaintDirty(editor.window_, screen, editor.paintBuffer_, [&](HDC dc) { editor.PaintSelection(dc); });
            editor.PaintSelection(reference.dc()); screen.Equals(reference, "移动/拉伸选区的标签或底图有残影");
        }
        editor.Close();
    }

    static void TestPanel(HINSTANCE instance) {
        LongCaptureSession panel;
        const auto window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"Picolet.LongCapture", L"屏幕外预览测试", WS_POPUP | WS_CLIPCHILDREN,
            -20000, -20000, 238, 590, nullptr, nullptr, instance, &panel);
        Check(window != nullptr, "创建隐藏预览浮窗失败");
        panel.font_.reset(CreateUiFont(96));
        const auto button = [&] { return CreateWindowExW(0, L"BUTTON", L"自动滚动", WS_CHILD, 0, 0, 1, 1, window, nullptr, instance, nullptr); };
        panel.autoButton_ = button();
        panel.finishButton_ = button(); panel.cancelButton_ = button(); panel.Layout();
        ShowWindow(window, SW_SHOWNOACTIVATE);
        auto image = std::make_shared<Image>(); Check(SUCCEEDED(image->Resize(60, 200)), "创建预览失败");
        std::ranges::fill(image->pixels(), 0xffd1e8f2u);
        CapturePipelineSnapshot next; next.width = 1400; next.height = 42500; next.preview = image; next.viewport = {0, 0, 1400, 900};
        panel.UpdateSnapshot(next); panel.Status(L"正在连续跟踪");
        Surface screen(238, 590), reference(238, 590); panel.PaintContents(screen.dc());
        ValidateRect(window, nullptr);
        ++next.revision; ++next.stats.captured; ++next.stats.processed; ++next.lastFrameTick;
        panel.UpdateSnapshot(next); panel.Status(L"正在连续跟踪");
        Check(!Dirty(window), "仅统计或相同提示变化导致浮窗刷新");
        for (const auto top : {10000L, 35000L, 4000L}) {
            next.viewport = {0, top, 1400, top + 900}; panel.UpdateSnapshot(next);
            CheckNoOverlap(window, panel.DimensionRect(), "定位更新刷新了尺寸文字");
            CheckNoOverlap(window, panel.StatusRect(), "定位更新刷新了提示文字");
            PaintDirty(window, screen, panel.paintBuffer_, [&](HDC dc) { panel.PaintContents(dc); });
            panel.PaintContents(reference.dc()); screen.Equals(reference, "预览定位框移动有残影");
        }
        next.height = 43000; panel.UpdateSnapshot(next);
        PaintDirty(window, screen, panel.paintBuffer_, [&](HDC dc) { panel.PaintContents(dc); });
        panel.PaintContents(reference.dc()); screen.Equals(reference, "预览尺寸文字更新有残影");
        panel.Pause(L"暂停"); ValidateRect(window, nullptr); ValidateRect(panel.autoButton_, nullptr);
        panel.Pause(L"暂停"); Check(!Dirty(window) && !Dirty(panel.autoButton_), "重复暂停刷新了相同文字");
        panel.Close();
    }

    static void TestAutomaticDirection() {
        // 通过浮窗的生产方法处理滚轮和采集反馈，使用固定时钟与快照，避免向桌面发送输入。
        LongCaptureSession panel;
        Check(panel.RecentDirection() == ScrollDirection::Unknown, "新会话已有方向记录");
        panel.snapshot_.lastMotionDirection = ScrollDirection::Up;
        Check(panel.RecentDirection() == ScrollDirection::Up, "仅有画面位移时未能识别向上滚动");
        panel.automatic_ = panel.pendingAuto_ = true;
        panel.HandleManualWheel(-WHEEL_DELTA);
        Check(!panel.automatic_ && !panel.pendingAuto_ && panel.RecentDirection() == ScrollDirection::Down,
              "手动滚轮未暂停自动滚动或未更新最近方向");
        panel.snapshot_.lastMotionTick = panel.lastWheelAt_ + 1;
        Check(panel.RecentDirection() == ScrollDirection::Up, "较新的实际位移未更新滚动方向");

        LongCaptureSession probe;
        probe.automatic_ = probe.pendingAuto_ = true;
        probe.commandAt_ = 1000;
        probe.still_ = 2;
        probe.CheckAutomaticResponse(2799);
        Check(probe.pendingAuto_ && probe.autoDirection_ == ScrollDirection::Unknown, "等待静止画面的时间不足");
        probe.CheckAutomaticResponse(2800);
        Check(probe.automatic_ && !probe.pendingAuto_ && probe.autoDirection_ == ScrollDirection::Up && probe.still_ == 0,
              "首次向下滚动无位移时未尝试向上");
        probe.pendingAuto_ = true;
        probe.still_ = 2;
        probe.CheckAutomaticResponse(2800);
        Check(!probe.automatic_ && probe.autoDirection_ == ScrollDirection::Up, "上下均无位移时未暂停");

        LongCaptureSession moving;
        moving.automatic_ = moving.pendingAuto_ = true;
        moving.commandAt_ = 1000;
        moving.snapshot_.stats.processed = moving.snapshot_.stats.motion = 1;
        moving.snapshot_.lastFrameTick = 1180;
        moving.CheckAutomaticResponse(1180);
        Check(moving.autoDirection_ == ScrollDirection::Down, "向下滚动产生位移后未锁定方向");
        moving.pendingAuto_ = true;
        moving.commandMotion_ = 1;
        moving.still_ = 2;
        moving.CheckAutomaticResponse(1180);
        Check(!moving.automatic_ && moving.autoDirection_ == ScrollDirection::Down, "向下滚动到边界后自动换向");
    }

    static void TestCaptureInputProtection(HINSTANCE instance) {
        // 隐藏窗口仅用作命中结果。通过实际过滤入口验证事件去向，无需安装钩子或向桌面发送输入。
        LongCaptureSession panel;
        const HWND window = CreateWindowExW(WS_EX_NOACTIVATE, L"Picolet.LongCapture", L"输入保护测试", WS_POPUP,
            -20000, -20000, 238, 590, nullptr, nullptr, instance, &panel);
        const UniqueHandle<HWND, DestroyWindow> target(CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"原窗口", WS_POPUP,
            -20000, -20000, 100, 100, nullptr, nullptr, instance, nullptr));
        panel.inputWindow_ = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP, L"Picolet.LongCaptureInput", L"选区输入窗口", WS_POPUP,
            -20000, -20000, 100, 100, nullptr, nullptr, instance, &panel);
        Check(window && target && panel.inputWindow_, "创建输入保护测试窗口失败");
        panel.area_ = {0, 0, 100, 100};
        panel.target_ = target.get();
        MSLLHOOKSTRUCT pointer{};
        pointer.pt = {30, 30};
        Check(panel.FilterMouse(WM_LBUTTONDOWN, pointer, panel.inputWindow_, 0), "选区左键按下传到了原窗口");
        pointer.pt = {110, 30};
        Check(panel.FilterMouse(WM_LBUTTONUP, pointer, window, 0), "移出选区后漏放了已拦截的鼠标抬起");
        pointer.pt = {30, 30};
        Check(!panel.FilterMouse(WM_LBUTTONDOWN, pointer, window, 0) &&
              !panel.FilterMouse(WM_LBUTTONUP, pointer, target.get(), 0), "覆盖选区的浮窗按压被拦截或无法释放");
        pointer.mouseData = MAKEWPARAM(0, XBUTTON1);
        Check(panel.FilterMouse(WM_XBUTTONDOWN, pointer, target.get(), 0) &&
              panel.FilterMouse(WM_XBUTTONUP, pointer, target.get(), 0), "鼠标侧键仍能操作原窗口");
        pointer.mouseData = MAKEWPARAM(0, WHEEL_DELTA);
        Check(!panel.FilterMouse(WM_MOUSEWHEEL, pointer, panel.inputWindow_, 0) &&
              panel.FilterMouse(WM_MOUSEWHEEL, pointer, panel.inputWindow_, MOD_CONTROL) &&
              panel.FilterMouse(WM_MOUSEHWHEEL, pointer, panel.inputWindow_, 0), "普通滚动未放行或缩放、横向滚动未拦截");

        Check(panel.FilterKey(WM_KEYDOWN, {0, 'A'}, true) && panel.FilterKey(WM_KEYUP, {0, 'A'}, false),
              "原窗口仍可接收输入或切换前台后漏放抬键");
        Check(!panel.FilterKey(WM_KEYDOWN, {0, 'A'}, false) &&
              !panel.FilterKey(WM_SYSKEYDOWN, {MOD_ALT, VK_TAB}, true), "非原窗口输入或切换窗口键被拦截");
        Check(panel.FilterKey(WM_KEYDOWN, {0, VK_RETURN}, true) &&
              panel.FilterKey(WM_KEYDOWN, {0, VK_RETURN}, true) &&
              panel.FilterKey(WM_KEYUP, {0, VK_RETURN}, true), "完成键未由采集会话接收");
        MSG command{};
        Check(PeekMessageW(&command, window, WM_APP, 0xBFFF, PM_REMOVE) &&
              command.wParam == static_cast<WPARAM>(ScrollAction::Finish) &&
              !PeekMessageW(&command, window, WM_APP, 0xBFFF, PM_REMOVE), "按住完成键时未触发或重复触发了采集命令");

        // 源窗口含两层子控件，验证转发保留负屏幕坐标和小于一格的滚动量。
        const HWND container = CreateWindowExW(0, L"STATIC", nullptr, WS_CHILD | WS_VISIBLE,
            10, 10, 80, 80, target.get(), nullptr, instance, nullptr);
        const HWND list = CreateWindowExW(0, L"LISTBOX", nullptr, WS_CHILD | WS_VISIBLE,
            10, 10, 60, 60, container, nullptr, instance, nullptr);
        Check(container && list, "创建嵌套滚动控件失败");
        ShowWindow(target.get(), SW_SHOWNOACTIVATE);
        POINT point{30, 35};
        ClientToScreen(target.get(), &point);
        MSG wheel{};
        Check(panel.ForwardWheel(point, -36) && PeekMessageW(&wheel, list, WM_MOUSEWHEEL, WM_MOUSEWHEEL, PM_REMOVE) &&
              GET_WHEEL_DELTA_WPARAM(wheel.wParam) == -36 && GET_X_LPARAM(wheel.lParam) == point.x &&
              GET_Y_LPARAM(wheel.lParam) == point.y, "滚轮未送达命中的子控件或转发参数错误");
    }
};
}

int main() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES | ICC_BAR_CLASSES}; InitCommonControlsEx(&controls);
    ULONG_PTR token = 0; const Gdiplus::GdiplusStartupInput input;
    if (Gdiplus::GdiplusStartup(&token, &input, nullptr) != Gdiplus::Ok) return 1;
    int result = 0;
    try {
        const IsolatedPaintSettings settings;
        const auto instance = GetModuleHandleW(nullptr);
        Check(SelectionOverlay::Register(instance, nullptr) && LongCaptureSession::Register(instance, nullptr), "注册绘制测试窗口失败");
        TestBuffer(); PaintTestAccess::TestToolbar(instance); PaintTestAccess::TestEditor(instance);
        PaintTestAccess::TestEditorCrop(instance);
        PaintTestAccess::TestRecoveryOnPrivateDesktop(instance);
        PaintTestAccess::TestSelection(instance); PaintTestAccess::TestPanel(instance);
        PaintTestAccess::TestAutomaticDirection(); PaintTestAccess::TestCaptureInputProtection(instance);
        std::cout << "缓冲、裁剪、局部重绘和缩略图缓存测试通过。\n";
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; result = 1; }
    Gdiplus::GdiplusShutdown(token);
    return result;
}
