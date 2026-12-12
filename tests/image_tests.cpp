#include <picolet/capture/capture_edit.h>
#include <picolet/capture/gif.h>
#include <picolet/capture/png_export.h>
#include <picolet/capture/split.h>
#include <picolet/desktop/export.h>
#include <picolet/desktop/gif_clipboard.h>
#include <picolet/desktop/hotkeys.h>
#include <picolet/desktop/image_view.h>
#include "hdr_color.h"
#include "magnifier.h"
#include "pin_shadow.h"
#include "pin_reader.h"
#include "pixel_color.h"
#include "precision.h"
#include "split_preview.h"
#include <picolet/win32.h>
#include "sample_file.h"

#include <wincodec.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <climits>
#include <chrono>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <stdexcept>

using namespace picolet;

namespace {

void Check(bool passed, const char* message) {
    if (!passed) {
        throw std::runtime_error(message);
    }
}

void TestCrop() {
    DesktopFrame frame;
    frame.bounds = {-3, -2, 1, 1};
    Check(SUCCEEDED(frame.image.Resize(4, 3)), "创建测试帧失败");
    constexpr std::array<std::uint32_t, 12> colors{
        0xff112233, 0xff445566, 0xff778899, 0xffaabbcc,
        0xff102030, 0xff405060, 0xff708090, 0xffa0b0c0,
        0xff123456, 0xff234567, 0xff345678, 0xff456789,
    };
    std::ranges::copy(colors, frame.image.pixels().begin());

    // 从主屏坐标向左上反向拖动，终点和起点的像素都必须出现在输出里。
    const RECT selection = SelectionRect({0, 0}, {-2, -1}, frame.bounds);
    const RECT expected{-2, -1, 1, 1};
    Check(EqualRect(&selection, &expected) != FALSE, "反向拖拽得到错误的物理坐标");
    Image cropped;
    Check(SUCCEEDED(CropImage(frame, selection, cropped)), "裁剪负坐标选区失败");
    Check(cropped.width() == 3 && cropped.height() == 2, "裁剪尺寸错误");
    const std::array expectedColors{colors[5], colors[6], colors[7], colors[9], colors[10], colors[11]};
    Check(std::ranges::equal(cropped.pixels(), expectedColors), "裁剪漏像素、取错位置或行方向错误");

    const RECT clipped = SelectionRect({-50, -50}, {50, 50}, frame.bounds);
    Check(EqualRect(&clipped, &frame.bounds) != FALSE, "越界拖动未裁到桌面边缘");
    const RECT click = SelectionRect({-2, -2}, {-2, -2}, frame.bounds);
    Check(IsRectEmpty(&click) != FALSE, "单击应保留框选状态");
}

void TestHdrColor() {
    using HalfPixel = std::array<std::uint16_t, 4>;
    // 两块屏幕分别将相同的 SDR 色块合成到 80 和 240 尼特。每行末尾的像素用来检验填充处理。
    const std::array<HalfPixel, 8> at80{{
        {0x3b80, 0x3b80, 0x3b80, 0}, {0x3c00, 0x3c00, 0x3c00, 0},
        {0x4000, 0x4000, 0x4000, 0}, {0x7bff, 0, 0, 0},
        {0x4400, 0x4400, 0x4400, 0}, {0x3800, 0x3400, 0x7c00, 0},
        {0x4000, 0x3c00, 0x3800, 0}, {0, 0, 0x7bff, 0},
    }};
    const std::array<HalfPixel, 8> at240{{
        {0x41a0, 0x41a0, 0x41a0, 0}, {0x4200, 0x4200, 0x4200, 0},
        {0x4600, 0x4600, 0x4600, 0}, {0, 0x7bff, 0, 0},
        {0x4a00, 0x4a00, 0x4a00, 0}, {0x3e00, 0x3a00, 0xbc00, 0},
        {0x4600, 0x4200, 0x3e00, 0}, {0, 0, 0x7bff, 0},
    }};
    constexpr std::uint32_t padding = 0x12345678;
    std::array<std::uint32_t, 8> first, second;
    first.fill(padding);
    second.fill(padding);
    constexpr auto sourcePitch = 4 * sizeof(HalfPixel);
    Check(ConvertHdrPixels(std::as_bytes(std::span(at80)), sourcePitch, 1000, first, 4, 3, 2) == S_OK &&
          ConvertHdrPixels(std::as_bytes(std::span(at240)), sourcePitch, 3000, second, 4, 3, 2) == S_OK,
          "浮点截图转换失败");
    constexpr std::array<std::uint32_t, 8> expected{
        0xfff3f3f3, 0xfff8f8f8, 0xfffcfcfc, padding,
        0xfffdfdfd, 0xffbc8900, 0xfffcb987, padding,
    };
    Check(first == expected && second == expected, "参考白校正、近白色阶、高光或 BGRA 行距不正确");
    const auto truncated = std::as_bytes(std::span(at80)).first(sourcePitch + 2 * sizeof(HalfPixel));
    Check(ConvertHdrPixels(truncated, sourcePitch, 1000, first, 4, 3, 2) == E_INVALIDARG && first == expected,
          "不完整的输入行修改了目标图像");
}

void TestCaptureDisplay() {
    DesktopFrame frame;
    frame.displays = {{nullptr, {-5, -5, 0, 3}, 3000}, {nullptr, {0, 0, 8, 4}, 0}};
    const auto* hdr = frame.FindDisplay({-5, -3, 0, 1});
    const auto* sdr = frame.FindDisplay({0, 0, 4, 2});
    Check(hdr && hdr->sdrWhiteLevel == 3000 && sdr && sdr->sdrWhiteLevel == 0,
          "选区未绑定到对应显示器的参考白");
    Check(!frame.FindDisplay({-1, 0, 1, 2}) && !frame.FindDisplay({1, -1, 2, 1}),
          "跨屏或包含屏幕空隙的选区应拒绝绑定单屏长截图");
}

void TestSelectionAdjustments() {
    const RECT desktop{-1920, -240, 2560, 1440};
    const RECT selection{-180, -140, 220, 60};
    const RECT moved = MoveSelection(selection, {-4000, 1600}, desktop);
    const RECT expectedMove{-1920, 1240, -1520, 1440};
    Check(EqualRect(&moved, &expectedMove), "移动越界后未保持选区尺寸");

    const RECT expanded = ResizeSelection(selection, EdgeLeft | EdgeTop, {-4000, -4000}, desktop);
    const RECT expectedExpand{-1920, -240, 220, 60};
    Check(EqualRect(&expanded, &expectedExpand), "左上角缩放移动了对边或超出屏幕");

    const RECT reduced = ResizeSelection(selection, EdgeRight | EdgeBottom, {-4000, -4000}, desktop);
    const RECT expectedReduce{-180, -140, -179, -139};
    Check(EqualRect(&reduced, &expectedReduce), "缩放越过对边后没有保留最小的单像素选区");
}

void TestPrecisionSelection() {
    // 仅以合成的物理坐标验证边界和命中判定，不查询用户所在桌面的任何窗口。
    const auto equal = [](RECT actual, RECT expected) { return EqualRect(&actual, &expected) != FALSE; };
    constexpr RECT bounds{-1920, -240, 2560, 1440};
    constexpr RECT selected{-35, -14, 35, 10};
    Check(equal(ExactSelection(selected, 640, 360, bounds), {-35, -14, 605, 346}) &&
          equal(ExactSelection(selected, 1, 1, bounds), {-35, -14, -34, -13}),
          "指定像素尺寸未保持负坐标左上角或丢失单像素边界");
    Check(equal(ExactSelection({2559, -20, 2560, 80}, 640, 360, bounds), {1920, -20, 2560, 340}) &&
          equal(ExactSelection({2500, 1430, 2560, 1440}, 1024, 768, bounds), {1536, 672, 2560, 1440}) &&
          equal(ExactSelection({-2600, -480, 12, 34}, 800, 600, bounds), {-1920, -240, -1120, 360}) &&
          equal(ExactSelection(selected, 4480, 1680, bounds), bounds),
          "越界指定尺寸没有逐轴平移，或被错误裁小");
    for (const auto size : {SIZE{0, 1}, SIZE{1, -1}, SIZE{4481, 1680}, SIZE{4480, 1681}, SIZE{LONG_MAX, LONG_MAX}})
        Check(equal(ExactSelection(selected, size.cx, size.cy, bounds), {}), "接受了非法或超出全屏的指定尺寸");
    Check(equal(ExactSelection(selected, 1, 1, {}), {}) &&
          equal(ExactSelection({LONG_MAX, 0, 0, 0}, LONG_MAX, 1, {LONG_MIN, 0, LONG_MAX, 1}), {0, 0, LONG_MAX, 1}),
          "空边界或超大坐标的尺寸验证发生溢出");

    constexpr RECT window{-100, -70, 300, 200}, visible{-92, -62, 292, 192};
    constexpr RECT frozen{-75, -200, 320, 100};
    Check(equal(precision::VisibleBounds(window, visible, {-75, -62}, frozen), {-75, -62, 292, 100}) &&
          equal(precision::VisibleBounds(window, {}, {0, 0}, frozen), {-75, -70, 300, 100}),
          "窗口选区未使用可见外框、未裁至冻结帧或未回退到原窗口范围");
    Check(equal(precision::VisibleBounds(window, visible, {292, 30}, frozen), {}) &&
          equal(precision::VisibleBounds(window, visible, {0, -63}, frozen), {}) &&
          equal(precision::VisibleBounds(window, visible, {-76, 30}, frozen), {}) &&
          equal(precision::VisibleBounds(window, visible, {0, 100}, frozen), {}),
          "鼠标落在阴影或冻结帧以外仍命中了窗口");
    Check(precision::IsShellClass(L"Progman") && precision::IsShellClass(L"WorkerW") &&
          precision::IsShellClass(L"Shell_TrayWnd") && precision::IsShellClass(L"Shell_SecondaryTrayWnd") &&
          !precision::IsShellClass(L"CabinetWClass") && !precision::IsShellClass(L"STATIC"),
          "未排除桌面外壳或错误过滤了资源管理器和模拟窗口");
}

void TestPixelColor() {
    Check(!lstrcmpW(PixelColorText(0x000c2238u, false).data(), L"#0C2238") &&
          !lstrcmpW(PixelColorText(0x550c2238u, true).data(), L"rgb(12, 34, 56)") &&
          !lstrcmpW(PixelColorText(0xff000000u, false).data(), L"#000000") &&
          !lstrcmpW(PixelColorText(0x00ffffffu, true).data(), L"rgb(255, 255, 255)") &&
          !lstrcmpW(PixelColorText(0x80abcdefu, false).data(), L"#ABCDEF"),
          "取色文字的通道顺序、透明度、大小写或前导零错误");

    DesktopFrame frame;
    frame.bounds = {-270, -12, 50, 12};
    Check(frame.image.Resize(320, 24) == S_OK, "创建取色底图失败");
    std::ranges::fill(frame.image.pixels(), 0xff112233u);
    AnnotationHistory history;
    const POINT sample{-14, 0};  // 位于横向第 256 像素，检查跨块绘制和负坐标偏移。
    Annotation fill;
    fill.tool = EditTool::Rectangle; fill.clip = frame.bounds; fill.filled = true;
    fill.first = {-15, -10}; fill.last = {0, 10}; fill.color = RGB(171, 3, 79);
    Check(history.PixelAt(frame, sample) == 0xff112233u && history.Commit(frame, std::move(fill)) == S_OK &&
          !lstrcmpW(PixelColorText(history.PixelAt(frame, sample), false).data(), L"#AB034F"),
          "取色没有使用标注后的颜色");
    Annotation mosaic;
    // 正好一块 12×12 的马赛克，一半是原底色，另一半是刚画好的实心矩形。
    mosaic.tool = EditTool::Mosaic; mosaic.clip = frame.bounds; mosaic.first = {-21, -3}; mosaic.last = {-10, 8};
    Check(history.Commit(frame, std::move(mosaic)) == S_OK, "创建取色用马赛克失败");
    const RECT crop{-28, -7, 9, 10};
    Image result;
    Check(history.Render(frame, crop, result) == S_OK, "生成取色对照图失败");
    for (LONG y = crop.top; y < crop.bottom; ++y) for (LONG x = crop.left; x < crop.right; ++x) {
        const auto index = static_cast<std::size_t>(y - crop.top) * result.width() + x - crop.left;
        Check(history.PixelAt(frame, {x, y}) == result.pixels()[index], "取色器与最终导出画面不同");
    }
    Check(!lstrcmpW(PixelColorText(history.PixelAt(frame, sample), true).data(), L"rgb(94, 18, 65)") &&
          history.Undo(frame) == S_OK && history.PixelAt(frame, sample) == 0xffab034fu &&
          history.Redo(frame) == S_OK && history.PixelAt(frame, sample) == 0xff5e1241u,
          "打码、撤销或重做后取到了旧颜色");
}

void TestColorClipboard() {
    // 仅操作测试自己分配的全局内存。用本地回调模拟系统接管、排他占用和写入失败。
    const auto run = [](const wchar_t* text, int busy, HRESULT publishResult, int opens, DWORD delay, HRESULT expected) {
        int attempts = 0, publications = 0, closes = 0;
        DWORD waited = 0;
        UINT format = 0;
        GlobalMemory received;
        const auto status = picolet::detail::PublishColorText(text,
            [&]() noexcept {
                if (++attempts > busy) return true;
                SetLastError(ERROR_BUSY);
                return false;
            },
            [&](DWORD ms) noexcept { waited += ms; },
            [&](UINT type, HGLOBAL memory) noexcept {
                ++publications;
                format = type;
                if (publishResult == S_OK) received.reset(memory);
                return publishResult;
            },
            [&]() noexcept { ++closes; });
        const bool opened = opens > busy;
        Check(status == expected && attempts == opens && waited == delay && publications == (opened ? 1 : 0) &&
              closes == publications && (!opened || format == CF_UNICODETEXT) && bool(received) == (expected == S_OK),
              "取色复制重试次数、关闭动作或内存接管错误");
        if (received) {
            const auto bytes = (std::wcslen(text) + 1) * sizeof(wchar_t);
            const auto* actual = GlobalLock(received.get());
            const bool equal = actual && GlobalSize(received.get()) >= bytes && !std::memcmp(actual, text, bytes);
            if (actual) GlobalUnlock(received.get());
            Check(equal, "模拟接收方未读到完整的 Unicode 颜色值和终止符");
        }
    };
    run(PixelColorText(0xffabcdefu, false).data(), 0, S_OK, 1, 0, S_OK);
    run(PixelColorText(0xff0c2238u, true).data(), 2, S_OK, 3, 45, S_OK);
    run(L"#ABCDEF", 4, S_OK, 4, 90, HRESULT_FROM_WIN32(ERROR_BUSY));
    run(L"#ABCDEF", 1, E_ACCESSDENIED, 2, 15, E_ACCESSDENIED);
    run(nullptr, 0, S_OK, 0, 0, E_INVALIDARG);
    run(L"", 0, S_OK, 0, 0, E_INVALIDARG);
}

void TestMagnifierPosition() {
    for (const auto dpi : {96u, 192u}) {
        const RECT work{-Dip(840, dpi), -Dip(230, dpi), -Dip(40, dpi), Dip(370, dpi)};
        const POINT center{(work.left + work.right) / 2, (work.top + work.bottom) / 2};
        const auto check = [&](POINT point, std::span<const RECT> avoid) {
            const auto placement = PlaceMagnifier(point, work, avoid, dpi);
            RECT overlap{};
            const auto gap = Dip(16, dpi);
            const RECT reserved{point.x - gap, point.y - gap, point.x + gap, point.y + gap};
            Check(placement.right - placement.left == Dip(236, dpi) && placement.bottom - placement.top == Dip(240, dpi) &&
                  placement.left >= work.left && placement.right <= work.right && placement.top >= work.top &&
                  placement.bottom <= work.bottom && !IntersectRect(&overlap, &placement, &reserved),
                  "放大镜未按 DPI 显示完整尺寸、压住指针或超出负坐标工作区");
            for (const auto& blocked : avoid)
                Check(!IntersectRect(&overlap, &placement, &blocked), "放大镜遮挡了工具栏或状态提示");
            return placement;
        };
        for (const LONG x : {work.left, work.right - 1})
            for (const LONG y : {work.top, work.bottom - 1}) check({x, y}, {});
        const std::array avoid{RECT{}, check(center, {})};
        check(center, avoid);
        const std::array blocked{work};
        const auto covered = PlaceMagnifier(center, work, blocked, dpi);
        RECT narrow = work, shortArea = work;
        narrow.right = narrow.left + Dip(236, dpi) - 1;
        shortArea.bottom = shortArea.top + Dip(240, dpi) - 1;
        const auto tooNarrow = PlaceMagnifier({work.left, work.top}, narrow, {}, dpi);
        const auto tooShort = PlaceMagnifier({work.left, work.top}, shortArea, {}, dpi);
        Check(IsRectEmpty(&covered) && IsRectEmpty(&tooNarrow) && IsRectEmpty(&tooShort),
              "工作区过小或全被占用时仍显示了残缺的放大镜");
    }
}

// 桌面左侧的小屏和混合缩放不应改变原图坐标。滚动和缩放只读图，不改变窗口宽高。
void TestPinReader() {
    constexpr RECT work{-1342, 12, -12, 714};
    Check(!PreferPinReader({400, 600}, work) && !PreferPinReader({25, 300}, work) &&
          !PreferPinReader({1400, 2000}, work) && PreferPinReader({1920, 30000}, work),
          "自动阅读模式未区分普通截图和超长图");
    for (const UINT dpi : {96u, 120u, 144u, 192u}) {
        auto view = MakePinReader({1920, 30000}, work, dpi);
        const auto fixed = view.canvas;
        Check(view.zoom < 1 && view.Visible().top == 0 && view.Visible().right == 1920 &&
              fixed.right + kPinShadowInset <= 1354 && fixed.bottom + kPinShadowInset + Dip(34, dpi) <= 726,
              "阅读视窗没有从图首适应宽度，或超出屏幕");
        const POINT cursor{300, 210};
        for (int i = 0; i < 4; ++i) ReadPinWheel(view, cursor, -30, 0, dpi);
        Check(view.scrollY == Dip(90, dpi) && view.scrollX == 0, "触摸板小步滚动量丢失");
        const auto before = view.ToImage(cursor);
        ReadPinWheel(view, cursor, WHEEL_DELTA, MK_CONTROL, dpi);
        const auto after = view.ToImage(cursor);
        Check(std::abs(before.x - after.x) <= 2 && std::abs(before.y - after.y) <= 2,
              "阅读缩放没有保留光标下的图像位置");
        ReadPinWheel(view, cursor, -12000, MK_SHIFT, dpi);
        ReadPinWheel(view, cursor, -120000, 0, dpi);
        Check(view.Visible().right == 1920 && view.Visible().bottom == 30000 && EqualRect(&view.canvas, &fixed),
              "阅读无法到达图末或窗口大小变化");
        view.FitWidth();
        Check(view.Visible().left == 0 && view.Visible().top == 0, "适应宽度没有回到图首");
    }
}

void TestPinShadow() {
    constexpr LONG inset = kPinShadowInset;
    static_assert(inset == 12);
    constexpr LONG width = 2 * inset + 3;
    constexpr LONG height = 2 * inset + 2;
    std::array<std::uint32_t, width * height> surface;
    surface.fill(0xffb0b0b0u);
    const auto pixel = [&](LONG x, LONG y) -> std::uint32_t& {
        return surface[static_cast<std::size_t>(y) * width + x];
    };
    constexpr std::array<std::uint32_t, 6> image{
        0x00123456u, 0xffffffffu, 0x8f000000u,
        0x7fab34cdu, 0x00ffffffu, 0x00435719u,
    };
    for (LONG y = 0; y < 2; ++y) {
        for (LONG x = 0; x < 3; ++x) pixel(inset + x, inset + y) = image[y * 3 + x];
    }

    ApplyPinShadow(surface, {width, height});

    for (LONG y = 0; y < 2; ++y) {
        for (LONG x = 0; x < 3; ++x) {
            Check(pixel(inset + x, inset + y) == (image[y * 3 + x] | 0xff000000u),
                  "贴图主体必须完全不透明并保留颜色");
        }
    }
    Check(pixel(inset - 1, inset) == 0x66262626u, "阴影内缘应为 40% 不透明度的预乘深灰色");
    Check((pixel(inset - 6, inset) >> 24) == 30, "阴影的透明度应按距离二次衰减");
    std::uint32_t previousAlpha = 255;
    for (LONG distance = 1; distance <= inset; ++distance) {
        const auto side = pixel(inset - distance, inset);
        const auto alpha = side >> 24;
        Check(alpha < previousAlpha, "阴影从内向外必须逐渐变淡");
        Check(side == pixel(inset + 2 + distance, inset) && side == pixel(inset, inset - distance) &&
              side == pixel(inset, inset + 1 + distance), "图片四周的渐变宽度应相等");
        previousAlpha = alpha;
    }
    const auto corner = pixel(inset - 1, inset - 1);
    Check(corner != 0 && corner < pixel(inset - 1, inset) && corner == pixel(inset + 3, inset + 2),
          "四角应以更远的径向距离淡出");
    Check(pixel(0, inset) == 0 && pixel(1, 1) == 0, "阴影外缘应完全透明且颜色为零");

    constexpr LONG tinySize = 2 * inset + 1;
    std::array<std::uint32_t, tinySize * tinySize> tiny{};
    tiny[inset * tinySize + inset] = 0x00102030u;
    ApplyPinShadow(tiny, {tinySize, tinySize});
    Check(tiny[inset * tinySize + inset] == 0xff102030u &&
          tiny[inset * tinySize + inset + 1] == 0x66262626u, "单像素贴图的内容和阴影应各自完整");
}

void TestAnnotations() {
    DesktopFrame frame;
    frame.bounds = {-12, -6, 12, 6};
    Check(SUCCEEDED(frame.image.Resize(24, 12)), "创建标注测试帧失败");
    for (int y = 0; y < frame.image.height(); ++y) {
        for (int x = 0; x < frame.image.width(); ++x) {
            frame.image.pixels()[static_cast<std::size_t>(y) * 24 + x] = (x % 2) ? 0xffffffff : 0xff000000;
        }
    }

    // 先画笔再打码，比较马赛克和未遮挡区域，随后撤销并移动选区检查标注是否留在原处。
    AnnotationHistory history;
    Annotation stroke;
    stroke.tool = EditTool::Pen;
    stroke.clip = frame.bounds;
    stroke.first = {-10, 0};
    stroke.last = {5, 0};
    stroke.path = {stroke.first, stroke.last};
    stroke.color = RGB(255, 0, 0);
    Check(history.Commit(frame, std::move(stroke)) == S_OK, "无法提交画笔标注");
    Image annotated;
    Check(SUCCEEDED(history.Render(frame, frame.bounds, annotated)), "合成标注图失败");
    Check(annotated.pixels()[6 * 24 + 4] == 0xffff0000, "画笔颜色、坐标或透明度错误");

    const RECT tile{-12, -6, 0, 6};
    Annotation mosaic;
    mosaic.tool = EditTool::Mosaic;
    mosaic.clip = frame.bounds;
    mosaic.first = {tile.left, tile.top};
    mosaic.last = {tile.right - 1, tile.bottom - 1};
    Check(history.Commit(frame, std::move(mosaic)) == S_OK, "无法提交马赛克标注");
    Image composed;
    Check(SUCCEEDED(history.Render(frame, frame.bounds, composed)), "合成马赛克图失败");
    std::uint32_t red = 0, green = 0, blue = 0;
    for (std::size_t y = 0; y < 12; ++y) {
        for (std::size_t x = 0; x < 12; ++x) {
            const auto pixel = annotated.pixels()[y * 24 + x];
            red += (pixel >> 16) & 0xff;
            green += (pixel >> 8) & 0xff;
            blue += pixel & 0xff;
        }
    }
    const auto average = 0xff000000u | ((red / 144) << 16) | ((green / 144) << 8) | (blue / 144);
    for (std::size_t y = 0; y < 12; ++y) {
        for (std::size_t x = 0; x < 24; ++x) {
            const auto offset = y * 24 + x;
            Check(composed.pixels()[offset] == (x < 12 ? average : annotated.pixels()[offset]),
                  "马赛克没有处理已合成的像素或改变了范围外的内容");
        }
    }
    Check(SUCCEEDED(history.Render(frame, {-4, -2, 2, 2}, composed)) && composed.pixels()[0] == average,
          "改变选区后重算了马赛克块或移动了标注");

    // 先打码后裁剪。第一次撤销只能恢复范围，不能让原来的敏感像素重新出现。
    const RECT cropped{-4, -2, 2, 2};
    RECT selection = cropped;
    Check(history.patches().size() == 1, "小图不应分配多个合成块");
    const auto* patch = history.patches().front().image.pixels().data();
    Check(history.CommitCrop(frame.bounds, cropped) == S_OK && lstrcmpW(history.UndoLabel(), L"裁剪") == 0 &&
          history.Undo(frame) == E_POINTER && history.Undo(frame, &selection) == S_OK &&
          EqualRect(&selection, &frame.bounds) && lstrcmpW(history.UndoLabel(), L"马赛克") == 0 &&
          lstrcmpW(history.RedoLabel(), L"裁剪") == 0 && history.patches().front().image.pixels().data() == patch &&
          history.Render(frame, selection, composed) == S_OK && composed.pixels()[0] == average,
          "撤销裁剪未恢复完整范围或误撤了马赛克");
    Check(history.CommitCrop(selection, selection) == S_FALSE && history.CommitCrop(selection, {}) == E_INVALIDARG &&
          history.Redo(frame) == E_POINTER && history.Redo(frame, &selection) == S_OK &&
          EqualRect(&selection, &cropped) && history.Render(frame, selection, composed) == S_OK &&
          composed.width() == 6 && composed.height() == 4 && composed.pixels()[0] == average,
          "无变化或非法裁剪破坏了重做，或重做裁剪改变了遮挡");
    Check(history.Undo(frame, &selection) == S_OK && EqualRect(&selection, &frame.bounds),
          "无法再次撤销裁剪");

    Check(history.Undo(frame) == S_OK && SUCCEEDED(history.Render(frame, frame.bounds, composed)) &&
          std::ranges::equal(composed.pixels(), annotated.pixels()), "撤销马赛克没有恢复上一笔");
    Check(history.Redo(frame) == S_OK && SUCCEEDED(history.Render(frame, frame.bounds, composed)) &&
          composed.pixels()[6 * 24 + 4] == average && lstrcmpW(history.RedoLabel(), L"裁剪") == 0,
          "重做马赛克没有按原顺序合成或丢失了后续裁剪");
    Check(history.Undo(frame) == S_OK, "重做后无法再次撤销");
    Check(history.Undo(frame) == S_OK && history.empty() && SUCCEEDED(history.Render(frame, frame.bounds, composed)) &&
          std::ranges::equal(composed.pixels(), frame.image.pixels()), "撤销所有标注没有恢复原图");
    Check(!history.can_undo() && !*history.UndoLabel() && history.can_redo() &&
          history.CommitCrop(frame.bounds, cropped) == S_OK && history.empty() && history.can_undo() &&
          !history.can_redo() && !*history.RedoLabel(), "仅裁剪时错误判断标注状态或未清除原重做分支");
    Check(history.CommitCrop(cropped, frame.bounds, true) == S_OK && lstrcmpW(history.UndoLabel(), L"恢复整图") == 0 &&
          history.Undo(frame, &selection) == S_OK && EqualRect(&selection, &cropped) &&
          history.Undo(frame, &selection) == S_OK && EqualRect(&selection, &frame.bounds) && !history.can_undo(),
          "恢复整图未作为独立步骤撤销");
    history.Clear();
    Check(!history.can_undo() && !history.can_redo(), "清空后仍保留裁剪记录");
}

void TestReselectHistory() {
    DesktopFrame frame;
    frame.bounds = {0, 0, 16, 12};
    Check(frame.image.Resize(16, 12) == S_OK, "创建重选测试底图失败");
    AnnotationHistory history;
    const auto add = [&](RECT clip, POINT first, POINT last) {
        Annotation box;
        box.tool = EditTool::Rectangle;
        box.filled = true;
        box.clip = clip;
        box.first = first;
        box.last = last;
        Check(history.Commit(frame, std::move(box)) == S_OK, "创建重选测试标注失败");
    };
    const RECT second{1, 1, 13, 9}, third{2, 2, 14, 10};
    add(frame.bounds, {2, 2}, {4, 4});
    add(frame.bounds, {7, 3}, {10, 6});
    Image original, current;
    std::vector<RECT> masks;
    Check(history.Render(frame, frame.bounds, original) == S_OK &&
          history.Reselect(frame.bounds, {}) == E_INVALIDARG && !history.empty() &&
          history.Reselect(frame.bounds, second) == S_OK && history.empty() &&
          history.GifMasks(second, masks) == S_OK && masks.empty() && history.patches().empty(),
          "取消或完成重选后，标注及录制遮挡状态错误");
    add(second, {5, 5}, {9, 8});
    Image middle;
    Check(history.Render(frame, second, middle) == S_OK && middle.pixels()[2 * 12 + 2] == 0xff000000u &&
          history.GifMasks(second, masks) == S_OK && masks.size() == 1, "旧选区标注进入了重选后的合成图");
    Check(history.Reselect(second, third) == S_OK && lstrcmpW(history.UndoLabel(), L"重选") == 0,
          "第二次重选未成为独立动作");
    RECT selection = third;
    DesktopFrame broken;
    broken.bounds = frame.bounds;
    Check(history.Undo(frame) == E_POINTER && FAILED(history.Undo(broken, &selection)) &&
          EqualRect(&selection, &third) && history.empty(), "重建失败却改变了选区或历史");
    Check(history.Undo(frame, &selection) == S_OK && EqualRect(&selection, &second) &&
          history.Render(frame, selection, current) == S_OK && std::ranges::equal(current.pixels(), middle.pixels()) &&
          history.Undo(frame) == S_OK && history.empty(), "未恢复中间选区或无法单独撤销这一段的标注");

    // 游标停在中间选区的第一笔之前。只迁移这一笔的重做记录，不能跨过前后的重选边界。
    DesktopFrame target;
    target.bounds = {0, 0, 12, 8};
    AnnotationHistory mapped;
    Check(CropImage(frame, second, target.image) == S_OK &&
          history.MapToLongImage(frame, second, {0, 0, 0, 8, 8}, target, mapped) == S_OK &&
          !mapped.can_undo() && mapped.Redo(target) == S_OK && !mapped.can_redo() &&
          mapped.Render(target, target.bounds, current) == S_OK && std::ranges::equal(current.pixels(), middle.pixels()),
          "迁移长图时携带了其他选区的历史或丢失当前选区的重做分支");
    Check(history.Undo(frame, &selection) == S_OK && EqualRect(&selection, &frame.bounds) &&
          history.Render(frame, selection, current) == S_OK && std::ranges::equal(current.pixels(), original.pixels()) &&
          history.GifMasks(selection, masks) == S_OK && masks.size() == 2, "撤销首次重选未恢复原有两笔标注");
    Check(history.Redo(frame, &selection) == S_OK && EqualRect(&selection, &second) && history.empty() &&
          history.Redo(frame) == S_OK && history.Redo(frame, &selection) == S_OK &&
          EqualRect(&selection, &third) && history.empty() && !history.can_redo(), "重做多次重选时串入旧标注");
    Check(history.Undo(frame, &selection) == S_OK && history.Reselect(second, second) == S_OK &&
          history.empty() && !history.can_redo(), "同范围重选未清除当前标注或未替换旧分支");
}

void TestAnnotationObjects() {
    DesktopFrame frame;
    frame.bounds = {-32, -24, 32, 24};
    Check(frame.image.Resize(64, 48) == S_OK, "创建对象测试底图失败");
    AnnotationHistory history;
    Annotation box;
    box.tool = EditTool::Rectangle; box.clip = frame.bounds; box.filled = true;
    box.first = {-24, -16}; box.last = {8, 16}; box.color = RGB(255, 0, 0);
    Check(history.Commit(frame, std::move(box)) == S_OK && box.id && history.Find(box.id), "新增对象没有分配稳定编号");
    Annotation outline = *history.Find(box.id);
    outline.filled = false; outline.color = RGB(0, 0, 0); outline.width = 3;
    outline.first = {-16, -12}; outline.last = {16, 12};
    Check(history.Commit(frame, std::move(outline)) == S_OK && outline.id != box.id &&
          history.HitTest({0, 0}, 0) == history.Find(box.id) && history.HitTest({-16, 0}, 0) == history.Find(outline.id) &&
          !history.HitTest({11, 0}, 0) && history.HitTest({11, 0}, 6) == history.Find(outline.id) &&
          !history.HitTest({-16, 0}, -1), "空心笔画命中、同色笔画、顶层优先或物理像素容差错误");
    const auto bounds = history.Bounds(box.id);
    const RECT expected{-24, -16, 9, 17};
    Check(EqualRect(&bounds, &expected), "负坐标实心矩形外框错误");
    Check(history.Reorder(frame, box.id, true) == S_OK && history.HitTest({-16, 0}, 0) == history.Find(box.id) &&
          history.Reorder(frame, box.id, false) == S_OK && history.Undo(frame) == S_OK &&
          history.Reorder(frame, box.id, true) == S_FALSE && history.can_redo() &&
          history.Redo(frame) == S_OK && history.HitTest({-16, 0}, 0) == history.Find(outline.id),
          "置顶、置底或调层撤销破坏了对象顺序");

    Annotation changed = *history.Find(box.id);
    changed.first.x += 2; changed.last.x += 2; changed.color = RGB(0, 255, 0);
    std::vector<DesktopFrame> draft;
    const auto* original = history.patches().front().image.pixels().data();
    Check(history.Preview(frame, changed, draft) == S_OK && original == history.patches().front().image.pixels().data() &&
          history.Find(box.id)->color == RGB(255, 0, 0) && history.Replace(frame, std::move(changed), L"修改样式") == S_OK &&
          draft.size() == 1 && history.PixelAt(frame, {-24, 0}) == 0xff000000u,
          "移动预览没有清除旧位置或提前改变原图");
    Image committed;
    Check(history.Render(frame, draft.front().bounds, committed) == S_OK &&
          std::ranges::equal(draft.front().image.pixels(), committed.pixels()) &&
          !lstrcmpW(history.UndoLabel(), L"修改样式") && history.Undo(frame) == S_OK &&
          history.Find(box.id)->first.x == -24 && history.Find(box.id)->color == RGB(255, 0, 0),
          "改动预览改变原图、未按原层级合成或撤销没有恢复原对象");
    DesktopFrame broken; broken.bounds = frame.bounds;
    Check(FAILED(history.Replace(broken, Annotation(*history.Find(box.id)), L"移动标注")) &&
          history.Remove(frame, 0) == E_INVALIDARG && history.Redo(frame) == S_OK &&
          history.Find(box.id)->first.x == -22 && history.Find(box.id)->color == RGB(0, 255, 0),
          "失败操作破坏了重做分支或重做未恢复修改");
    const RECT crop{-30, -20, 30, 20};
    RECT selection = frame.bounds;
    Check(history.CommitCrop(frame.bounds, crop) == S_OK && history.Remove(frame, box.id) == S_OK &&
          !history.Find(box.id) && !history.HitTest({0, 0}, 0) && history.Reselect(crop, frame.bounds) == S_OK &&
          history.empty() && history.Undo(frame, &selection) == S_OK && history.Find(outline.id) &&
          !history.Find(box.id) && history.Undo(frame) == S_OK && history.Find(box.id) &&
          history.Undo(frame, &selection) == S_OK && EqualRect(&selection, &frame.bounds),
          "删除、裁剪、重选交错后恢复了错误的对象");
    Check(history.Undo(frame) == S_OK && history.Undo(frame) == S_OK && history.Undo(frame) == S_OK &&
          history.Undo(frame) == S_OK && !history.Find(outline.id), "对象撤销次序错误");
    Annotation copy = *history.Find(box.id);
    Check(history.Commit(frame, std::move(copy)) == S_OK && copy.id > outline.id && !history.can_redo(),
          "新分支复用了旧对象编号或未截断重做");
}

void TestAnnotationInk() {
    DesktopFrame frame;
    frame.bounds = {-40, -30, 60, 50};
    Check(frame.image.Resize(100, 80) == S_OK, "创建命中测试底图失败");
    for (const auto tool : {EditTool::Line, EditTool::Arrow, EditTool::Pen, EditTool::Ellipse, EditTool::Text}) {
        AnnotationHistory history;
        Annotation mark;
        mark.tool = tool; mark.clip = {-20, -15, 36, 25}; mark.color = RGB(255, 255, 255);
        mark.first = {-16, -12}; mark.last = {24, 18}; mark.textSize = 16;
        if (tool == EditTool::Pen) mark.path = {mark.first, {10, -20}, mark.last};
        if (tool == EditTool::Text) mark.text = L"图 A";
        Check(history.Commit(frame, std::move(mark)) == S_OK, "准备命中对象失败");
        Image image;
        Check(history.Render(frame, frame.bounds, image) == S_OK, "渲染命中测试对象失败");
        const auto bounds = history.Bounds(mark.id);
        bool seen = false;
        // 对照真实合成像素抽样，包括文字留白、箭头端点、椭圆中部和超出 clip 的画笔折线。
        for (LONG y = -18; y < 28; y += 3) for (LONG x = -24; x < 40; x += 3) {
            const auto index = static_cast<std::size_t>(y + 30) * image.width() + x + 40;
            const bool ink = image.pixels()[index] != frame.image.pixels()[index];
            Check((history.HitTest({x, y}, 0) != nullptr) == ink, "命中检测与绘制的实际笔画不一致");
            if (ink) {
                seen = true;
                Check(PtInRect(&bounds, {x, y}) != FALSE, "选择外框漏掉了笔画");
            }
        }
        Check(seen, "实际笔画抽样没有命中");
        if (tool == EditTool::Text) {
            Annotation hidden = *history.Find(mark.id);
            hidden.text.clear();
            std::vector<DesktopFrame> preview;
            Check(history.Preview(frame, hidden, preview) == S_OK && preview.size() == 1 &&
                  std::ranges::all_of(preview.front().image.pixels(), [](auto pixel) { return pixel == 0xff000000u; }) &&
                  !history.patches().empty(), "改字时未隐藏旧文字或丢失了原始图层");
        }
    }
}

void TestObjectMigration() {
    DesktopFrame frame;
    frame.bounds = {-32, -24, 32, 24};
    Check(frame.image.Resize(64, 48) == S_OK, "创建对象迁移底图失败");
    AnnotationHistory history;
    Annotation base;
    base.tool = EditTool::Rectangle; base.filled = true; base.clip = frame.bounds;
    base.first = {-24, -16}; base.last = {6, 16}; base.color = RGB(255, 0, 0);
    Check(history.Commit(frame, std::move(base)) == S_OK, "创建迁移图层失败");
    Annotation box = *history.Find(base.id);
    box.color = RGB(0, 200, 0); box.first = {-16, -10}; box.last = {20, 11};
    Check(history.Commit(frame, std::move(box)) == S_OK, "创建交叠图层失败");
    Annotation mosaic;
    mosaic.tool = EditTool::Mosaic; mosaic.clip = frame.bounds; mosaic.first = {-28, -12}; mosaic.last = {22, 14};
    Check(history.Commit(frame, std::move(mosaic)) == S_OK, "创建依赖下层的马赛克失败");
    Annotation moved = *history.Find(base.id);
    moved.first.x += 8; moved.last.x += 8;
    Check(history.Replace(frame, std::move(moved), L"移动标注") == S_OK &&
          history.Reorder(frame, box.id, true) == S_OK && history.Remove(frame, base.id) == S_OK &&
          history.Undo(frame) == S_OK && history.Undo(frame) == S_OK, "准备对象迁移重做分支失败");
    DesktopFrame target;
    target.bounds = {0, 0, 64, 48};
    AnnotationHistory mapped;
    Check(CropImage(frame, frame.bounds, target.image) == S_OK &&
          history.MapToLongImage(frame, frame.bounds, {0, 0, 0, 48, 48}, target, mapped) == S_OK &&
          mapped.Find(base.id) && mapped.Find(base.id)->tool == EditTool::Pixels &&
          mapped.Remove(target, base.id) == E_ACCESSDENIED && mapped.Reorder(target, base.id, true) == E_ACCESSDENIED &&
          mapped.Replace(target, Annotation(*mapped.Find(base.id)), L"修改样式") == E_ACCESSDENIED &&
          mapped.HitTest({18, 9}, 0) == mapped.Find(base.id) && !mapped.HitTest({9, 9}, 0),
          "迁移后编号、只读限制或命中区域错误");
    const auto verify = [&] {
        Image actual, expected;
        Check(history.Render(frame, frame.bounds, expected) == S_OK && mapped.Render(target, target.bounds, actual) == S_OK &&
              std::ranges::equal(actual.pixels(), expected.pixels()) && !lstrcmpW(history.UndoLabel(), mapped.UndoLabel()) &&
              !lstrcmpW(history.RedoLabel(), mapped.RedoLabel()), "迁移后修改、调层或删除的像素或动作名称改变");
    };
    verify();
    while (history.can_redo()) {
        Check(history.Redo(frame) == S_OK && mapped.Redo(target) == S_OK, "迁移丢失重做操作");
        verify();
    }
    while (history.can_undo()) {
        Check(history.Undo(frame) == S_OK && mapped.Undo(target) == S_OK, "迁移丢失撤销操作");
        verify();
    }
    Check(mapped.empty(), "撤销迁移图层后仍有对象");
}

void TestMosaicDraft() {
    DesktopFrame frame;
    frame.bounds = {-20, -14, 8, 10};
    Check(SUCCEEDED(frame.image.Resize(28, 24)), "创建马赛克预览测试帧失败");
    for (std::size_t i = 0; i < frame.image.pixels().size(); ++i) {
        frame.image.pixels()[i] = i % 2 ? 0xff00ff00u : 0xff0000ffu;
    }

    // 用红色标注区分底图和合成图，同时准备一笔可重做的标注。
    AnnotationHistory history;
    Annotation box;
    box.tool = EditTool::Rectangle;
    box.clip = frame.bounds;
    box.filled = true;
    box.color = RGB(255, 0, 0);
    box.first = {-16, -10};
    box.last = {-10, -4};
    Check(history.Commit(frame, Annotation(box)) == S_OK, "创建预览下方的标注失败");
    box.first = {1, 5};
    box.last = {3, 7};
    Check(history.Commit(frame, std::move(box)) == S_OK && history.Undo(frame) == S_OK && history.can_redo(),
          "创建预览时的重做分支失败");
    Image before;
    Check(history.Render(frame, frame.bounds, before) == S_OK, "读取预览前的图像失败");

    Annotation mosaic;
    mosaic.tool = EditTool::Mosaic;
    mosaic.clip = {-24, -18, 7, 9};
    mosaic.first = {-1, 4};
    mosaic.last = {-22, -16};
    const RECT area = SelectionRect(mosaic.first, mosaic.last, mosaic.clip);
    Image preview;
    Check(history.RenderMosaicDraft(frame, area, preview) == S_OK && preview.width() == 20 && preview.height() == 19,
          "反向拖动的马赛克预览未按冻结帧边界裁剪");
    Check((preview.pixels()[0] & 0x00ff0000u) != 0, "马赛克预览没有使用已提交的标注像素");

    const RECT smaller = SelectionRect(mosaic.first, {-8, -3}, mosaic.clip);
    Image shrunk;
    Check(history.RenderMosaicDraft(frame, smaller, shrunk) == S_OK && shrunk.width() == 8 && shrunk.height() == 8 &&
          std::ranges::all_of(shrunk.pixels(), [](auto pixel) { return pixel == 0xff007f7fu; }),
          "缩小草稿时没有按新的边界重新取样");
    Check(history.RenderMosaicDraft(frame, {}, shrunk) == S_FALSE && shrunk.width() == 8,
          "空草稿不应覆盖上次生成的图像");

    Image after;
    Check(history.Render(frame, frame.bounds, after) == S_OK && std::ranges::equal(before.pixels(), after.pixels()),
          "移动马赛克草稿改变了已提交的图像");
    Check(history.Redo(frame) == S_OK && history.Undo(frame) == S_OK, "马赛克草稿改变了撤销或重做记录");
    Check(history.Commit(frame, std::move(mosaic)) == S_OK && !history.can_redo() &&
          history.Render(frame, area, after) == S_OK && std::ranges::equal(preview.pixels(), after.pixels()),
          "马赛克预览与提交后的边缘块像素不一致");
}

void TestSparsePatches() {
    DesktopFrame frame;
    frame.bounds = {-80, -31, 80, 19969};
    Check(frame.image.Resize(160, 20000) == S_OK, "创建稀疏分块测试底图失败");
    AnnotationHistory history;
    Annotation text;
    text.tool = EditTool::Text; text.first = {-65, -20}; text.clip = frame.bounds;
    text.text = L"短文字"; text.textSize = 16;
    Check(history.Commit(frame, std::move(text)) == S_OK && history.patches().size() == 1 &&
          history.patches()[0].image.height() < 64 && history.patches()[0].image.width() < 100,
          "短文字按长图剩余高度分配了合成像素");
    const auto* top = history.patches()[0].image.pixels().data();
    Annotation box;
    box.tool = EditTool::Rectangle; box.filled = true; box.color = RGB(255, 0, 0);
    box.clip = frame.bounds; box.first = {-46, 19820}; box.last = {9, 19871};
    Check(history.Commit(frame, std::move(box)) == S_OK && history.patches().size() == 2 &&
          history.patches()[0].image.pixels().data() == top && history.patches()[1].image.height() == 52,
          "远距新增修改了顶部像素，或为中间空白分配了画面");
    const auto* bottom = history.patches()[1].image.pixels().data();
    Annotation moved = *history.Find(box.id);
    moved.first.y -= 12000; moved.last.y -= 12000;
    std::vector<DesktopFrame> preview;
    Check(history.Preview(frame, moved, preview) == S_OK && preview.size() == 2 &&
          preview[0].image.pixels()[0] == 0xffff0000u && preview[1].image.pixels()[0] == 0xff000000u &&
          history.patches()[1].image.pixels().data() == bottom, "跨区域预览未清理旧位置或改动了已提交像素");
    DesktopFrame invalid;
    invalid.bounds = frame.bounds;
    Check(FAILED(history.Replace(invalid, Annotation(moved), L"移动标注")) &&
          FAILED(history.Preview(invalid, moved, preview)) && preview.size() == 2 &&
          history.patches()[1].image.pixels().data() == bottom && history.Find(box.id)->first.y == 19820 &&
          history.PixelAt(frame, {-45, 19821}) == 0xffff0000u, "重建失败后丢失旧块或原始预览");
    Check(history.Replace(frame, std::move(moved), L"移动标注") == S_OK && history.patches().size() == 2 &&
          history.PixelAt(frame, {-45, 7821}) == 0xffff0000u && history.PixelAt(frame, {-45, 19821}) == 0xff000000u &&
          history.PixelAt(frame, {-81, -31}) == 0 && history.PixelAt(frame, {0, 19969}) == 0 &&
          history.PixelAt(invalid, {0, 0}) == 0 && history.Undo(frame) == S_OK && history.Redo(frame) == S_OK &&
          history.Remove(frame, box.id) == S_OK && history.patches().size() == 1 &&
          history.patches()[0].image.pixels().data() == top, "跨块移动、撤销、重做或删除重建了无关块");

    // 首帧的一笔被拆分到固定头、正文和固定尾，三部分之间没有需要覆盖的像素。
    DesktopFrame source;
    source.bounds = {-80, -31, 80, 49};
    AnnotationHistory original, mapped;
    Annotation stripe;
    stripe.tool = EditTool::Rectangle; stripe.filled = true; stripe.clip = source.bounds;
    stripe.first = {-67, -30}; stripe.last = {-51, 47}; stripe.color = RGB(255, 0, 0);
    DesktopFrame target;
    target.bounds = {0, 0, 160, 20000};
    target.image = std::move(frame.image);
    Check(source.image.Resize(160, 80) == S_OK && original.Commit(source, std::move(stripe)) == S_OK &&
          original.MapToLongImage(source, source.bounds, {10, 10, 9800, 80, 20000}, target, mapped) == S_OK &&
          mapped.patches().size() == 3 && mapped.PixelAt(target, {20, 2}) == 0xffff0000u &&
          mapped.PixelAt(target, {20, 9810}) == 0xffff0000u && mapped.PixelAt(target, {20, 19997}) == 0xffff0000u &&
          mapped.PixelAt(target, {20, 9000}) == 0xff000000u && !mapped.HitTest({20, 9000}, 3),
          "跨段迁移合成了长图空白区或固定区域定位错误");
}

void TestTiledMosaic() {
    DesktopFrame frame;
    frame.bounds = {-340, -301, 195, 228};
    Check(frame.image.Resize(535, 529) == S_OK, "创建跨块马赛克底图失败");
    for (std::size_t i = 0; i < frame.image.pixels().size(); ++i)
        frame.image.pixels()[i] = 0xff000000u | ((static_cast<std::uint32_t>(i) * 71947u) & 0xffffffu);
    AnnotationHistory history;
    Annotation box;
    box.tool = EditTool::Rectangle; box.filled = true; box.clip = frame.bounds;
    box.first = {-94, -51}; box.last = {-89, -49}; box.color = RGB(255, 0, 0);
    Check(history.Commit(frame, std::move(box)) == S_OK, "创建跨块打码下方的对象失败");
    // 两笔马赛克原点不同，12 像素的取样块在横纵方向都跨过 256 像素边界。
    constexpr RECT masks[]{{-335, -294, 182, 218}, {-339, -298, 193, 226}};
    for (const auto& area : masks) {
        Annotation mosaic;
        mosaic.tool = EditTool::Mosaic; mosaic.clip = frame.bounds;
        mosaic.first = {area.left, area.top}; mosaic.last = {area.right - 1, area.bottom - 1};
        Check(history.Commit(frame, std::move(mosaic)) == S_OK, "创建跨块打码失败");
    }
    const auto verify = [&] {
        // 对照组在整块未拆分的画面上按笔画顺序调用原始马赛克运算，逐像素检查所有接缝。
        AnnotationHistory base, empty;
        DesktopFrame expected;
        expected.bounds = frame.bounds;
        Check(base.Commit(frame, Annotation(*history.Find(box.id))) == S_OK &&
              base.Render(frame, frame.bounds, expected.image) == S_OK, "创建打码对照图失败");
        for (const auto& area : masks) {
            Image mosaic;
            Check(empty.RenderMosaicDraft(expected, area, mosaic) == S_OK, "计算完整打码对照图失败");
            for (int y = 0; y < mosaic.height(); ++y) {
                const auto offset = static_cast<std::size_t>(area.top - frame.bounds.top + y) * frame.image.width() +
                                    area.left - frame.bounds.left;
                std::copy_n(mosaic.pixels().begin() + static_cast<std::size_t>(y) * mosaic.width(), mosaic.width(),
                            expected.image.pixels().begin() + offset);
            }
        }
        Image actual;
        Check(history.Render(frame, frame.bounds, actual) == S_OK &&
              std::ranges::equal(actual.pixels(), expected.image.pixels()), "跨块马赛克出现接缝或上层未随底色更新");
        for (LONG y = -56; y < -28; ++y) for (LONG x = -95; x < -72; ++x) {
            const auto offset = static_cast<std::size_t>(y - frame.bounds.top) * frame.image.width() + x - frame.bounds.left;
            Check(history.PixelAt(frame, {x, y}) == actual.pixels()[offset], "缩略图采样和合成图的接缝像素不同");
        }
    };
    verify();
    const auto* distantPatch = history.patches().back().image.pixels().data();
    Annotation changed = *history.Find(box.id);
    changed.color = RGB(0, 255, 0);
    Check(history.Replace(frame, std::move(changed), L"修改颜色") == S_OK &&
          history.patches().back().image.pixels().data() == distantPatch, "局部改色重建了远处的马赛克块");
    verify();
    Check(history.Undo(frame) == S_OK, "跨块改色无法撤销");
    verify();
}

void TestNumberAnnotations() {
    DesktopFrame frame;
    frame.bounds = {-256, -40, 64, 60};
    Check(frame.image.Resize(320, 100) == S_OK, "创建序号底图失败");
    std::ranges::fill(frame.image.pixels(), 0xff999999u);
    AnnotationHistory history;
    Annotation number;
    number.tool = EditTool::Number;
    number.clip = frame.bounds;
    number.first = number.last = {0, 0};  // 单击在左右两个分块的交界处。
    number.color = RGB(0, 18, 80);
    Check(history.NextNumber() == 1 && history.Commit(frame, Annotation(number)) == E_INVALIDARG,
          "初始序号错误或允许提交零号");
    number.number = history.NextNumber();
    Check(history.Commit(frame, std::move(number)) == S_OK && history.NextNumber() == 2 &&
          !lstrcmpW(history.UndoLabel(), L"序号"), "单击未提交序号或没有继续编号");
    const RECT expected{-16, -16, 17, 17};
    const auto bounds = history.Bounds(number.id);
    Check(EqualRect(&expected, &bounds) && history.HitTest({0, 0}, 0) == history.Find(number.id) &&
          !history.HitTest({-16, -16}, 0) && history.PixelAt(frame, {-12, 0}) == 0xff001250u,
          "圆形序号的边界、圆心或圆外命中错误");
    Image badge;
    Check(history.Render(frame, bounds, badge) == S_OK &&
          std::ranges::any_of(badge.pixels(), [](auto p) { return (p & 0xf0f0f0u) == 0xf0f0f0u; }),
          "深色圆内缺少浅色数字");
    Annotation other = *history.Find(number.id);
    other.first = other.last = {-80, 0};
    other.color = RGB(255, 222, 0);
    other.number = 18;
    Check(history.Commit(frame, std::move(other)) == S_OK && history.NextNumber() == 19 &&
          history.Render(frame, history.Bounds(other.id), badge) == S_OK &&
          std::ranges::any_of(badge.pixels(), [](auto p) { return !(p & 0xf0f0f0u); }),
          "浅底缺少深色数字或没有按最大序号续排");
    Check(history.Remove(frame, other.id) == S_OK && history.NextNumber() == 2 &&
          history.Undo(frame) == S_OK && history.NextNumber() == 19 &&
          history.Undo(frame) == S_OK && history.NextNumber() == 2, "删除和撤销没有更新下一个序号");
    DesktopFrame target;
    target.bounds = {0, 0, 320, 100};
    AnnotationHistory mapped;
    Check(CropImage(frame, frame.bounds, target.image) == S_OK &&
          history.MapToLongImage(frame, frame.bounds, {0, 0, 0, 100, 100}, target, mapped) == S_OK &&
          mapped.NextNumber() == 2 && mapped.Redo(target) == S_OK && mapped.NextNumber() == 19 &&
          mapped.Redo(target) == S_OK && mapped.NextNumber() == 2, "迁移后序号丢失或重做分支提前参与计数");
    RECT selection{-20, -20, 20, 20};
    Check(history.Reselect(frame.bounds, selection) == S_OK && history.NextNumber() == 1 &&
          history.Undo(frame, &selection) == S_OK && history.NextNumber() == 2, "重选没有重新起号或撤销未恢复编号");
}

void TestHighlighter() {
    DesktopFrame frame;
    frame.bounds = {-256, -256, 64, 64};
    Check(frame.image.Resize(320, 320) == S_OK, "创建荧光笔底图失败");
    std::ranges::fill(frame.image.pixels(), 0xffffffffu);
    AnnotationHistory history;
    Annotation mark;
    mark.tool = EditTool::Highlighter;
    mark.clip = {-60, -44, 35, 33};
    mark.width = 16;
    mark.color = RGB(255, 0, 0);
    mark.path = {{-80, 0}, {42, 0}, {-80, 0}, {0, 0}, {0, -50}, {0, 40}};
    mark.first = mark.path.front();
    mark.last = mark.path.back();
    Check(history.Commit(frame, std::move(mark)) == S_OK && !lstrcmpW(history.UndoLabel(), L"荧光笔"),
          "无法提交荧光笔");
    const auto ink = history.PixelAt(frame, {0, 0});
    Check((ink & 0xffff0000u) == 0xffff0000u && (ink & 255u) >= 152 && (ink & 255u) <= 154 &&
          history.PixelAt(frame, {-42, 0}) == ink && history.PixelAt(frame, {0, -25}) == ink &&
          history.PixelAt(frame, {-61, 0}) == 0xffffffffu && history.HitTest({-30, 6}, 0) == history.Find(mark.id) &&
          !history.HitTest({-30, 10}, 0) && !history.HitTest({-61, 0}, 0), "同笔折返叠色、透明度、笔宽或命中范围错误");

    // 对照组在未分块的内存位图上一次性绘制草稿，逐像素比较四块交界处和 clip 边缘。
    const auto info = frame.image.BitmapInfo();
    void* bits = nullptr;
    const BitmapHandle bitmap(CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0));
    const MemoryDc dc(CreateCompatibleDC(nullptr));
    Check(bitmap && bits && dc && SelectObject(dc.get(), bitmap.get()), "创建荧光笔草稿画布失败");
    std::memcpy(bits, frame.image.pixels().data(), frame.image.byte_size());
    DrawAnnotationDraft(dc.get(), *history.Find(mark.id), {frame.bounds.left, frame.bounds.top});
    Image rendered;
    Check(GdiFlush() && history.Render(frame, frame.bounds, rendered) == S_OK, "荧光笔草稿或成图合成失败");
    for (std::size_t i = 0; i < rendered.pixels().size(); ++i)
        Check((static_cast<const std::uint32_t*>(bits)[i] | 0xff000000u) == rendered.pixels()[i],
              "荧光笔分块与整图草稿出现接缝");
    Check(history.Commit(frame, Annotation(*history.Find(mark.id))) == S_OK &&
          (history.PixelAt(frame, {0, 0}) & 255u) < (ink & 255u) &&
          history.Undo(frame) == S_OK && history.PixelAt(frame, {0, 0}) == ink, "不同笔未叠色或撤销未还原笔画");
    DesktopFrame target;
    target.bounds = {0, 0, 320, 600};
    AnnotationHistory mapped;
    Check(target.image.Resize(320, 600) == S_OK &&
          history.MapToLongImage(frame, frame.bounds, {12, 12, 190, 320, 600}, target, mapped) == S_OK &&
          mapped.PixelAt(target, {256, 434}) == ink && mapped.Redo(target) == S_OK &&
          (mapped.PixelAt(target, {256, 434}) & 255u) < (ink & 255u), "荧光笔迁移或重做丢失原有混色");
    Annotation point = *history.Find(mark.id);
    point.first = point.last = {-30, -30};
    point.path.clear();
    Check(history.Commit(frame, std::move(point)) == S_OK && history.PixelAt(frame, {-30, -30}) == ink &&
          history.HitTest({-30, -30}, 0) == history.Find(point.id), "单击荧光笔没有绘制可命中的圆点");
}

void TestRedact() {
    DesktopFrame frame;
    frame.bounds = {-60, -5, 60, 45};
    Check(frame.image.Resize(120, 50) == S_OK, "创建遮挡底图失败");
    for (std::size_t i = 1; i < frame.image.pixels().size(); i += 2) frame.image.pixels()[i] = 0xffff00ffu;
    Annotation mark;
    mark.tool = EditTool::Redact;
    mark.color = RGB(0, 0, 0);
    mark.first = {12, 41}; mark.last = {4, -5}; mark.clip = {6, -5, 15, 45};
    AnnotationHistory history;
    std::vector<RECT> masks;
    const RECT recording{8, -3, 14, 45}, expected{0, 0, 5, 45};
    Check(history.Commit(frame, std::move(mark)) == S_OK && !lstrcmpW(history.UndoLabel(), L"遮挡") &&
          history.HitTest({12, 41}, 0) == history.Find(mark.id) && !history.HitTest({5, 0}, 0) &&
          history.GifMasks(recording, masks) == S_OK && masks.size() == 1 && EqualRect(&masks[0], &expected),
          "反向遮挡、末端、裁剪或 GIF 遮挡范围错误");
    for (LONG y = -5; y < 42; ++y) for (LONG x = 6; x <= 12; ++x)
        Check(history.PixelAt(frame, {x, y}) == 0xff000000u, "纯色遮挡残留底图像素");
    Check(history.Undo(frame) == S_OK && history.GifMasks(recording, masks) == S_OK && masks.empty() &&
          history.Redo(frame) == S_OK && history.GifMasks(recording, masks) == S_OK && masks.size() == 1,
          "GIF 遮挡没有跟随撤销和重做");

    // 旧底图中一半像素与遮挡同色。更换底图后，折到头、正文和尾的三段仍须完整遮住。
    DesktopFrame target;
    target.bounds = {0, 0, 120, 90};
    Check(target.image.Resize(120, 90) == S_OK, "分配遮挡迁移目标失败");
    std::ranges::fill(target.image.pixels(), 0xffffffffu);
    AnnotationHistory mapped;
    Check(history.MapToLongImage(frame, frame.bounds, {8, 8, 28, 50, 90}, target, mapped) == S_OK &&
          mapped.GifMasks(target.bounds, masks) == S_OK && masks.size() == 3, "遮挡迁移丢失了头尾固定区域");
    for (LONG y = 0; y < 90; ++y) for (LONG x = 66; x < 73; ++x) {
        const bool hidden = y < 8 || (y >= 28 && y < 62) || (y >= 82 && y < 87);
        Check(mapped.PixelAt(target, {x, y}) == (hidden ? 0xff000000u : 0xffffffffu),
              "迁移后的遮挡在同色像素处漏出新底图，或误遮挡了新增正文");
    }
}

void TestAnnotationTextBounds() {
    DesktopFrame frame;
    frame.bounds = {-320, -160, -60, 64};
    Check(frame.image.Resize(260, 224) == S_OK, "无法分配文字定位测试底图");
    Annotation mark;
    mark.tool = EditTool::Text;
    mark.first = mark.last = {-300, -150};
    mark.clip = frame.bounds;
    const RECT anchor = AnnotationTextBounds(mark);
    Check(anchor.left == mark.first.x && anchor.top == mark.first.y &&
          anchor.right > anchor.left && anchor.bottom > anchor.top, "空文字未标出负坐标下的首行起点");
    AnnotationHistory history;
    Check(history.Commit(frame, Annotation(mark)) == S_FALSE && history.empty() && !history.can_undo() &&
          history.patches().empty() && !history.HitTest(mark.first, 2), "空文字起点被当作正式标注");
    mark.text = L"中";
    const RECT first = AnnotationTextBounds(mark);
    Check(EqualRect(&anchor, &first), "空文字起点与真实中文字的排版大小不符");
    mark.text = L"中\r\n中";
    const RECT two = AnnotationTextBounds(mark);
    Check(two.left == first.left && two.top == first.top && two.bottom > first.bottom,
          "手动换行后未从原起点向下扩展");
    mark.clip.right = mark.first.x + 2 * (first.right - first.left);
    mark.text = L"中 中 中 中";
    const RECT wrapped = AnnotationTextBounds(mark);
    std::vector<DesktopFrame> preview;
    Check(history.Preview(frame, mark, preview) == S_OK && !preview.empty() && !mark.id &&
          history.empty() && !history.can_undo(), "试排新文字不应提交历史或分配标注编号");
    Annotation stored = mark;
    Check(wrapped.bottom > first.bottom && wrapped.right <= mark.clip.right &&
          history.Commit(frame, std::move(stored)) == S_OK, "窄选区文字未按成品行宽自动折行");
    const auto committed = history.Bounds(stored.id);
    Check(EqualRect(&committed, &wrapped), "文字定位外框与提交后的排版不符");
    Check(preview.size() == history.patches().size(), "换行预览与成品分块数量不同");
    for (std::size_t i = 0; i < preview.size(); ++i) {
        const auto& patch = history.patches()[i];
        Check(EqualRect(&preview[i].bounds, &patch.bounds) &&
              std::ranges::equal(preview[i].image.pixels(), patch.image.pixels()), "换行预览与成品像素不符");
    }
    mark.clip.left = mark.first.x + 3;
    mark.clip.top = mark.first.y + 2;
    const RECT partial = AnnotationTextBounds(mark);
    Check(partial.left == mark.clip.left && partial.top == mark.clip.top &&
          partial.right == wrapped.right && partial.bottom == wrapped.bottom, "左上角被裁剪改变了原有文字的排版");
    mark.clip.left = frame.bounds.left;
    mark.clip.top = frame.bounds.top;

    // 将相同文字平移到裁剪后长图的正文深处。接口只返回原图范围，视口单独应用缩放和滚动。
    OffsetRect(&mark.clip, 600, 50200);
    mark.first = mark.last = {300, 50050};
    RECT expected = wrapped;
    OffsetRect(&expected, 600, 50200);
    ImageViewport view;
    view.canvas = {10, 30, 410, 330};
    view.image = {1200, 12000};
    view.sourceOrigin = {200, 50000};
    view.scrollX = 8;
    view.scrollY = 12;
    for (const double zoom : {0.5, 2.0}) {
        view.zoom = zoom;
        const auto original = AnnotationTextBounds(mark);
        const auto shown = view.ToClient(original);
        Check(EqualRect(&original, &expected) && shown.left == 2 + static_cast<LONG>(100 * zoom) &&
              shown.top == 18 + static_cast<LONG>(50 * zoom), "长图文字范围已提前缩放或错误扣除了裁剪原点");
    }

    mark.clip = {300, 50050, 302, 50053};
    const RECT clipped = AnnotationTextBounds(mark);
    mark.text.clear();
    const RECT tiny = AnnotationTextBounds(mark);
    Check(EqualRect(&clipped, &mark.clip) && EqualRect(&tiny, &mark.clip), "极小选区的定位提示越界或消失");
    mark.first.x = mark.clip.right;
    const RECT outside = AnnotationTextBounds(mark);
    Check(IsRectEmpty(&outside), "右侧半开边界外不应再有文字定位提示");
}

void TestTextNearBottom() {
    DesktopFrame frame;
    frame.bounds = {-200, -110, 0, 10};
    Check(frame.image.Resize(200, 120) == S_OK, "创建负坐标文字测试底图失败");
    const RECT selection{-195, -105, -15, -15};  // 180 × 90，落点下方只剩 15 像素。
    const POINT anchor{-75, -30};
    const auto render = [&](LONG bottom, Image& output) {
        Annotation text;
        text.tool = EditTool::Text;
        text.clip = selection;
        text.clip.bottom = bottom;
        text.first = text.last = anchor;
        text.textSize = 24;
        text.color = RGB(255, 255, 255);
        text.text = L"A&中";
        AnnotationHistory history;
        Check(history.Commit(frame, std::move(text)) == S_OK && history.Render(frame, frame.bounds, output) == S_OK,
              "贴近底边的文字无法提交或渲染");
    };
    // 对照组只向下扩展裁剪范围，让第一行完整显示。两组在原选区内应逐像素一致。
    Image reference, clipped;
    render(frame.bounds.bottom, reference);
    render(selection.bottom, clipped);
    bool visible = false, truncated = false;
    for (LONG y = frame.bounds.top; y < frame.bounds.bottom; ++y) {
        for (LONG x = frame.bounds.left; x < frame.bounds.right; ++x) {
            const auto index = static_cast<std::size_t>(y - frame.bounds.top) * frame.image.width() +
                               static_cast<std::size_t>(x - frame.bounds.left);
            const auto source = frame.image.pixels()[index];
            const bool inside = x >= anchor.x && x < selection.right && y >= anchor.y && y < selection.bottom;
            const auto expected = inside ? reference.pixels()[index] : source;
            Check(clipped.pixels()[index] == expected, "文字落点偏移、整行消失或越过裁剪边界");
            visible |= inside && expected != source;
            truncated |= y >= selection.bottom && reference.pixels()[index] != source;
        }
    }
    Check(visible && truncated, "样例未覆盖字形横跨选区底边的情况");
}

void TestShapeAnnotations() {
    DesktopFrame frame;
    frame.bounds = {-16, -14, 16, 16};
    Check(SUCCEEDED(frame.image.Resize(32, 30)), "创建形状测试帧失败");
    constexpr auto base = 0xff303030u;
    std::ranges::fill(frame.image.pixels(), base);
    AnnotationHistory history;
    const auto make = [&](EditTool tool, POINT first, POINT last, COLORREF color, bool filled = false) {
        Annotation mark;
        mark.tool = tool;
        mark.clip = frame.bounds;
        mark.first = first;
        mark.last = last;
        mark.color = color;
        mark.width = 3;
        mark.filled = filled;
        return mark;
    };
    const auto pixel = [&](const Image& image, LONG x, LONG y) {
        const auto row = static_cast<std::size_t>(y - frame.bounds.top);
        return image.pixels()[row * image.width() + (x - frame.bounds.left)];
    };
    auto outline = make(EditTool::Rectangle, {-12, -10}, {2, 4}, RGB(255, 0, 0));
    Check(history.Commit(frame, std::move(outline)) == S_OK, "无法绘制描边矩形");
    Image outlined;
    Check(history.Render(frame, frame.bounds, outlined) == S_OK &&
          pixel(outlined, -5, -10) == 0xffff0000 && pixel(outlined, -5, -3) == base,
          "描边矩形边缘颜色或内部像素错误");

    auto solid = make(EditTool::Rectangle, {-12, -10}, {2, 4}, RGB(0, 255, 0), true);
    solid.clip.right = -3;
    Check(history.Commit(frame, std::move(solid)) == S_OK, "无法绘制实心矩形");
    Check(history.Commit(frame, make(EditTool::Ellipse, {5, -10}, {14, 4}, RGB(0, 0, 255), true)) == S_OK,
          "无法绘制实心椭圆");
    Check(history.Commit(frame, make(EditTool::Line, {10, 10}, {-10, 10}, RGB(255, 255, 255))) == S_OK,
          "无法绘制反向直线");
    Image all;
    Check(history.Render(frame, frame.bounds, all) == S_OK &&
          pixel(all, -5, -3) == 0xff00ff00 && pixel(all, -3, -3) == base &&
          pixel(all, 9, -3) == 0xff0000ff && pixel(all, 5, -10) == base &&
          pixel(all, 0, 10) == 0xffffffff && pixel(all, 0, 7) == base,
          "实心形状、选区裁剪或直线的导出像素错误");

    // 失败的提交和重做不能损坏已撤销的分支。成功的新标注则应替换分支。
    Check(history.Undo(frame) == S_OK && history.can_redo(), "撤销后未保留可重做的直线");
    DesktopFrame broken;
    broken.bounds = frame.bounds;
    Check(FAILED(history.Redo(broken)) && history.can_redo(), "重做失败后丢失历史");
    Check(FAILED(history.Commit(broken, make(EditTool::Line, {-4, 5}, {4, 5}, RGB(255, 0, 0)))) &&
          history.can_redo(), "提交失败后丢失重做分支");
    Image replayed;
    Check(history.Redo(frame) == S_OK && history.Render(frame, frame.bounds, replayed) == S_OK &&
          std::ranges::equal(all.pixels(), replayed.pixels()), "重做后的标注像素不一致");
    Check(history.Undo(frame) == S_OK &&
          history.Commit(frame, make(EditTool::Line, {-4, 5}, {4, 5}, RGB(255, 0, 0))) == S_OK &&
          !history.can_redo() && history.Redo(frame) == S_FALSE, "新标注没有清除重做分支");
    Check(history.Undo(frame) == S_OK && history.can_redo(), "清空历史前未生成重做分支");
    history.Clear();
    Check(history.empty() && !history.can_redo(), "重选后仍然保留了标注历史");
}

void TestShortcuts() {
    const auto defaults = DefaultShortcuts();
    Check(defaults[0] == Hotkey{0, VK_F1}, "全新设置的全局截图键不是 F1");
    constexpr DWORD old = MAKELONG(MAKEWORD('G', MOD_CONTROL | MOD_SHIFT), MAKEWORD('F', MOD_CONTROL | MOD_ALT));
    auto migrated = DecodeBindings({}, old);
    Check(migrated[0] == Hotkey{MOD_CONTROL | MOD_SHIFT, 'G'} &&
          migrated[ShortcutIndex(Shortcut::Fullscreen)] == defaults[ShortcutIndex(Shortcut::Fullscreen)],
          "旧选区键未迁移，或错误迁移了旧全屏键");

    const Hotkey custom{MOD_WIN | MOD_SHIFT, VK_OEM_PLUS};
    migrated[0] = custom;
    migrated[ShortcutIndex(Shortcut::Copy)] = custom;
    migrated[ShortcutIndex(Shortcut::Undo)] = {};
    const auto saved = EncodeBindings(migrated);
    Check(DecodeBindings(saved, old) == migrated && ValidateBindings(migrated).error == ShortcutError::None,
          "未能还原清除项或拒绝了跨作用域复用的按键");
    Check(MatchLocalShortcut(migrated, custom) == Shortcut::Copy &&
          !MatchLocalShortcut(migrated, {MOD_WIN, VK_OEM_PLUS}), "局部快捷键未按作用域和完整修饰键匹配");

    migrated[ShortcutIndex(Shortcut::Save)] = custom;
    const auto duplicate = ValidateBindings(migrated);
    Check(duplicate.error == ShortcutError::Duplicate && duplicate.slot == Shortcut::Save, "未发现同组快捷键冲突");
    Check(DecodeBindings(EncodeBindings(migrated), {}) == defaults, "损坏的设置没有回退到默认值");
    migrated[0] = {0, VK_F12};
    Check(ValidateBindings(migrated).error == ShortcutError::Reserved, "全局快捷键接受了系统保留的 F12");

    // 用旧版的实际字段顺序验证升级，包含显式清除和跨作用域复用。
    std::array<WORD, 8> v1{{1, MAKEWORD('Y', MOD_CONTROL), MAKEWORD('A', MOD_CONTROL), 0,
                           MAKEWORD('S', MOD_CONTROL), MAKEWORD('T', MOD_CONTROL),
                           MAKEWORD('Z', MOD_CONTROL), VK_ESCAPE}};
    const Hotkey redo{MOD_CONTROL, 'Y'};
    auto upgraded = DecodeBindings(v1, old);
    Check(upgraded[0] == redo && upgraded[ShortcutIndex(Shortcut::Copy)] == Hotkey{} &&
          MatchLocalShortcut(upgraded, redo) == Shortcut::Redo, "旧版绑定迁移或默认重做键错误");
    v1[ShortcutIndex(Shortcut::Copy) + 1] = MAKEWORD('Y', MOD_CONTROL);
    upgraded = DecodeBindings(v1, old);
    Check(upgraded[ShortcutIndex(Shortcut::Redo)] == Hotkey{} && MatchLocalShortcut(upgraded, redo) == Shortcut::Copy &&
          DecodeBindings(EncodeBindings(upgraded), old) == upgraded, "重做默认键覆盖旧配置或恢复了已清除的绑定");
    upgraded[ShortcutIndex(Shortcut::Redo)] = redo;
    const auto redoConflict = ValidateBindings(upgraded);
    Check(redoConflict.error == ShortcutError::Duplicate && redoConflict.slot == Shortcut::Redo,
          "没有报告自定义重做快捷键冲突");
}

// 通过系统解码器读取实际写出的文件，检测像素通道、透明度、行方向和尺寸的错误。
std::array<std::uint32_t, 4> ReadPng(const std::filesystem::path& path) {
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    Check(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                     IID_PPV_ARGS(factory.put()))), "无法创建 WIC 解码组件");
    Check(SUCCEEDED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                       WICDecodeMetadataCacheOnLoad, decoder.put())),
          "无法解码已保存的 PNG");
    GUID container{};
    Check(SUCCEEDED(decoder->GetContainerFormat(&container)) && IsEqualGUID(container, GUID_ContainerFormatPng),
          "写出的文件不是 PNG");
    Check(SUCCEEDED(decoder->GetFrame(0, frame.put())), "无法读取 PNG 图像帧");
    UINT width{}, height{};
    Check(SUCCEEDED(frame->GetSize(&width, &height)) && width == 2 && height == 2, "PNG 尺寸错误");
    ComPtr<IWICFormatConverter> converter;
    Check(SUCCEEDED(factory->CreateFormatConverter(converter.put())) &&
              SUCCEEDED(converter->Initialize(frame.get(), GUID_WICPixelFormat32bppBGRA,
                                               WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)),
          "无法将 PNG 转回 BGRA");
    std::array<std::uint32_t, 4> pixels{};
    Check(SUCCEEDED(converter->CopyPixels(nullptr, 8, 16, reinterpret_cast<BYTE*>(pixels.data()))),
          "无法读取 PNG 像素");
    return pixels;
}

struct TempDirectory {
    std::filesystem::path path;
    ~TempDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

void TestPng() {
    GUID unique{};
    wchar_t token[39]{};
    Check(SUCCEEDED(CoCreateGuid(&unique)) && StringFromGUID2(unique, token, static_cast<int>(std::size(token))) > 0,
          "无法生成测试目录名");
    const auto directory = std::filesystem::current_path() / (std::wstring(L"Picolet 测试 ") + token);
    Check(std::filesystem::create_directory(directory), "无法创建中文测试目录");
    const TempDirectory cleanup{directory};
    const auto file = directory / L"四角色块.png";

    Image image;
    Check(SUCCEEDED(image.Resize(2, 2)), "无法分配 PNG 测试图像");
    const std::array<std::uint32_t, 4> first{0xffff0000, 0xff00ff00, 0xff0000ff, 0xffefab34};
    std::ranges::copy(first, image.pixels().begin());
    Check(SUCCEEDED(SavePngFile(file.c_str(), image, false)), "无法保存到中文路径");
    Check(ReadPng(file) == first, "PNG 往返后的像素不一致");

    image.pixels()[0] = 0xff675423;
    Check(FAILED(SavePngFile(file.c_str(), image, false)), "未确认时覆盖了同名文件");
    Check(ReadPng(file) == first, "拒绝覆盖时改变了已有文件");
    Check(SUCCEEDED(SavePngFile(file.c_str(), image, true)), "确认后无法覆盖文件");
    Check(std::ranges::equal(ReadPng(file), image.pixels()), "覆盖后没有写入新像素");
    Check(std::distance(std::filesystem::directory_iterator(directory), std::filesystem::directory_iterator{}) == 1,
          "保存后遗留了临时文件");
}

void TestSplit() {
    // 在两种底色上模拟文字笔画，目标线都穿过笔画，最近的相邻空白行分别在下方和上方。
    Image image;
    constexpr int width = 31, height = 103;
    std::vector<int> cuts{7};
    Check(SuggestCuts(image, 40, true, cuts) == E_INVALIDARG && cuts == std::vector<int>{7} &&
          image.Resize(width, height) == S_OK, "空图分段改变了原有分界或创建分段测试图失败");
    for (int y = 0; y < height; ++y) {
        const bool text = (y >= 37 && y <= 41) || (y >= 78 && y <= 83);
        for (int x = 0; x < width; ++x) {
            const bool dark = (y < 50) != (text && x % 5 < 2);
            image.pixels()[y * width + x] = dark ? 0xff141820u : 0xfffefefeu;
        }
    }
    Check(SuggestCuts(image, 0, true, cuts) == E_INVALIDARG && SuggestCuts(image, -1, false, cuts) == E_INVALIDARG &&
          cuts == std::vector<int>{7} && SuggestCuts(image, INT_MAX, true, cuts) == S_OK && cuts.empty() &&
          SuggestCuts(image, height, false, cuts) == S_OK && cuts.empty(), "异常段高未拒绝或整图多出末尾空段");
    Check(SuggestCuts(image, 40, false, cuts) == S_OK && cuts == std::vector<int>{40, 80} &&
          SuggestCuts(image, 40, true, cuts) == S_OK && cuts == std::vector<int>{43, 77},
          "固定分界偏移或未避开深浅底上的文字笔画");

    // 换成逐像素唯一的成图，按相同分界切出并去除重叠行，整张图必须逐像素还原。
    for (std::size_t i = 0; i < image.pixels().size(); ++i)
        image.pixels()[i] = 0xff000000u + static_cast<std::uint32_t>(i);
    constexpr SIZE size{width, height};
    for (const int overlap : {0, 1, 11, INT_MAX}) {
        std::vector<std::uint32_t> joined;
        for (std::size_t i = 0; i <= cuts.size(); ++i) {
            const int first = i ? cuts[i - 1] : 0;
            RECT source{};
            Image part;
            Check(SplitRange(size, cuts, i, overlap, source) == S_OK && source.left == 0 && source.right == width &&
                  source.top == std::max(0, first - overlap) && source.bottom == (i < cuts.size() ? cuts[i] : height) &&
                  CopyImageRect(image, source, part) == S_OK &&
                  std::ranges::equal(part.pixels(), image.pixels().subspan(source.top * width, part.pixels().size())),
                  "分段矩形、重叠范围或其中的像素不正确");
            const auto rows = part.pixels().subspan((first - source.top) * width);
            joined.insert(joined.end(), rows.begin(), rows.end());
        }
        Check(std::ranges::equal(joined, image.pixels()), "去除重叠行后没有还原完整成图或遗漏底行");
    }
    const RECT intact{0, 0, width, height};
    RECT source{};
    Check(SplitRange(size, {}, 0, 9, source) == S_OK && EqualRect(&source, &intact) &&
          SplitRange({0, height}, cuts, 0, 0, source) == E_INVALIDARG &&
          SplitRange({width, -1}, cuts, 0, 0, source) == E_INVALIDARG &&
          SplitRange(size, cuts, 3, 0, source) == E_INVALIDARG && SplitRange(size, cuts, 0, -1, source) == E_INVALIDARG &&
          EqualRect(&source, &intact), "单段导出或非法尺寸、下标和重叠校验错误");
    for (const auto invalid : {std::array{0, 2}, std::array{-1, 1}, std::array{2, 2}, std::array{3, 2},
                               std::array{5, height}, std::array{1, height + 1}})
        Check(SplitRange(size, invalid, 0, 0, source) == E_INVALIDARG && EqualRect(&source, &intact),
              "分界越界、重复或逆序仍然导出了首段");
    Check(image.Resize(1, 3) == S_OK && SuggestCuts(image, 1, true, cuts) == S_OK && cuts == std::vector<int>{1, 2},
          "单列图片按一像素分段时出现重复边界或空段");
}

// 在独立的内存位图中检查预览，不读取桌面。超长图、上下留白的宽图都按实际图框核对分界。
void TestSplitPreview() {
    const RECT client{0, 0, 180, 225};
    Image surface, image;
    Check(surface.Resize(client.right, client.bottom) == S_OK && image.Resize(8, 100000) == S_OK,
          "无法分配长图预览测试画布");
    const auto info = surface.BitmapInfo();
    void* bits = nullptr;
    const BitmapHandle bitmap(CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0));
    const MemoryDc memory(CreateCompatibleDC(nullptr));
    const auto dc = memory.get();
    Check(bitmap && dc && SelectObject(dc, bitmap.get()), "无法创建分段预览测试位图");
    constexpr auto green = RGB(0, 116, 81);
    const auto pixel = [dc](int x, int y) { return GetPixel(dc, x, y); };
    const std::array cuts{25000, 75000};
    DrawSplitPreview(dc, client, image, cuts, 0, 10000, true);
    const auto thumb = FitImage(image, client);
    Check(pixel(thumb.left, 20) == RGB(0, 0, 0) && pixel(90, 40) != pixel(90, 20) &&
          pixel(90, MulDiv(25000, 225, 100000)) == green && pixel(90, MulDiv(75000, 225, 100000)) != green &&
          pixel(0, 0) == green, "超长预览取样失败或重叠带、焦点、选中线位置错误");
    Check(image.Resize(175, 120) == S_OK, "无法分配宽图预览素材");
    DrawSplitPreview(dc, client, image, std::array{30}, 0, 0, false);
    const auto wide = FitImage(image, client);
    Check(pixel(90, wide.top + 30) == green && pixel(90, 30) != green, "宽图分界错算了留白位置");
    SetStretchBltMode(dc, COLORONCOLOR);
    DrawSplitDetail(dc, {0, 0, 175, 64}, image, 30);
    Check(pixel(1, 32) == green && pixel(7, 32) == RGB(0, 0, 0) && GetStretchBltMode(dc) == COLORONCOLOR,
          "局部预览未留出文字间隙，或修改了调用方绘制状态");
}

void TestSplitPaths() {
    namespace fs = std::filesystem;
    GUID unique{};
    wchar_t token[39]{};
    Check(SUCCEEDED(CoCreateGuid(&unique)) && StringFromGUID2(unique, token, static_cast<int>(std::size(token))) > 0,
          "无法生成分段测试目录名");
    const auto directory = fs::current_path() / (std::wstring(L"分段 导出 ") + token);
    Check(fs::create_directory(directory), "无法创建分段测试目录");
    const TempDirectory cleanup{directory};
    const std::wstring folder = directory.wstring() + L"\\";
    const std::array cuts{2, 4};
    std::vector<std::wstring> paths, occupied;
    Image original;
    Check(original.Resize(2, 6) == S_OK, "分段输出成图分配失败");
    for (std::size_t i = 0; i < original.pixels().size(); ++i)
        original.pixels()[i] = 0xff654300u + static_cast<std::uint32_t>(i);

    // 在组内只占用第二个名字。若正好跨秒，则按新时间再试，确保实际走到同一时间戳的换组分支。
    bool collision = false;
    for (int attempt = 0; !collision && attempt < 4; ++attempt) {
        Check(MakeSplitPaths(folder.c_str(), cuts, occupied) == S_OK && occupied.size() == 3 &&
              occupied[0].starts_with(folder + L"Picolet_") && occupied[0].ends_with(L"_01_001.png") &&
              occupied[1].ends_with(L"_01_002.png") && occupied[2].ends_with(L"_01_003.png"),
              "分段文件没有使用统一组号或连续段号");
        Image prior;
        Check(prior.Resize(2, 2) == S_OK && SavePngFile(occupied[1].c_str(), prior, false) == S_OK &&
              MakeSplitPaths(directory.c_str(), cuts, paths) == S_OK && paths.size() == 3,
              "遇到已存在的中间段时无法规划新名称");
        collision = paths.front().starts_with(occupied.front().substr(0, occupied.front().size() - 11));
    }
    Check(collision && paths[0].ends_with(L"_02_001.png") && paths[1].ends_with(L"_02_002.png") &&
          paths[2].ends_with(L"_02_003.png") && std::ranges::is_sorted(paths), "重名时没有整组换号或顺序错误");
    for (std::size_t i = 0; i < paths.size(); ++i) {
        RECT source{};
        Image part;
        Check(SplitRange({2, 6}, cuts, i, 0, source) == S_OK && CopyImageRect(original, source, part) == S_OK &&
              SavePngFile(paths[i].c_str(), part, false) == S_OK &&
              std::ranges::equal(ReadPng(paths[i]), original.pixels().subspan(i * 4, 4)),
              "按分段路径保存后 PNG 顺序或像素错误");
    }
    const auto saved = paths;
    Check(!fs::exists(occupied[0]) && !fs::exists(occupied[2]) &&
          std::ranges::all_of(ReadPng(occupied[1]), [](auto p) { return p == 0xff000000u; }) &&
          MakeSplitPaths(nullptr, cuts, paths) == E_INVALIDARG &&
          MakeSplitPaths(occupied[1].c_str(), cuts, paths) == HRESULT_FROM_WIN32(ERROR_DIRECTORY) &&
          MakeSplitPaths(directory.c_str(), std::array{2, 1}, paths) == E_INVALIDARG && paths == saved,
          "生成文件名占用了空闲文件、改写了同名图或失败时破坏原计划");
}

void TestSaveAndCopy() {
    Image image;
    Check(image.Resize(8, 4) == S_OK, "创建保存并复制测试图失败");
    image.pixels().front() = 0xff123456u;

    // 所有占用和释放均在测试内模拟，既不触碰用户剪贴板，也不打开保存或重试对话框。
    struct Trace {
        int saves = 0, copies = 0, opens = 0, prompts = 0;
        DWORD waited = 0;
        bool sameImage = true;
        HRESULT status = E_UNEXPECTED;
    };
    const auto run = [&](HRESULT saved, int busyAttempts, int retries) {
        Trace trace;
        const auto save = [&](const Image& source) noexcept {
            ++trace.saves;
            trace.sameImage &= &source == &image;
            return saved;
        };
        const auto copy = [&](const Image& source) noexcept {
            ++trace.copies;
            trace.sameImage &= &source == &image && source.pixels().front() == 0xff123456u;
            const bool opened = picolet::detail::OpenClipboardWithRetry(
                [&]() noexcept { return ++trace.opens > busyAttempts; },
                [&](DWORD delay) noexcept { trace.waited += delay; });
            return opened ? S_OK : HRESULT_FROM_WIN32(ERROR_BUSY);
        };
        const auto retry = [&]() noexcept { return ++trace.prompts <= retries; };
        trace.status = picolet::detail::RunSaveAndCopy(image, save, [&](const Image& source) noexcept {
            return picolet::detail::RunCopyAfterSave(source, copy, retry);
        });
        Check(trace.saves == 1 && trace.sameImage, "保存被重复调用或复制使用了不同的图像");
        return trace;
    };
    for (const HRESULT saved : {S_FALSE, E_ACCESSDENIED}) {
        const auto trace = run(saved, 0, 0);
        Check(trace.status == saved && !trace.copies && !trace.opens && !trace.prompts,
              "取消或保存失败后仍然尝试修改剪贴板");
    }
    const auto immediate = run(S_OK, 0, 0);
    Check(immediate.status == S_OK && immediate.copies == 1 && immediate.opens == 1 &&
          !immediate.waited && !immediate.prompts, "正常复制不应等待或询问");
    const auto temporary = run(S_OK, 2, 0);
    Check(temporary.status == S_OK && temporary.copies == 1 && temporary.opens == 3 &&
          temporary.waited == 45 && !temporary.prompts, "剪贴板短暂独占应自动重试打开");
    const auto retried = run(S_OK, 8, 2);
    Check(retried.status == S_OK && retried.copies == 3 && retried.opens == 9 && retried.prompts == 2,
          "反复重试复制未按预期完成");
    const auto kept = run(S_OK, 100, 0);
    Check(kept.status == S_OK && kept.copies == 1 && kept.opens == 4 && kept.waited == 90 && kept.prompts == 1,
          "长期占用时选择仅保留文件仍然重试或误报保存失败");
}

bool HasGifShort(IWICMetadataQueryReader& reader, const wchar_t* path, USHORT expected) {
    PROPVARIANT value{};
    const HRESULT status = reader.GetMetadataByName(path, &value);
    const bool match = SUCCEEDED(status) && value.vt == VT_UI2 && value.uiVal == expected;
    PropVariantClear(&value);
    return match;
}

// 用系统解码器逐帧对照预期像素，覆盖首帧、普通帧和结束时提交的最后一帧。
// image 提供预期宽高和可复用的 BGRA 解码缓冲。
void CheckGifFrames(std::vector<std::uint8_t>& bytes, Image& image, const auto& colors, std::span<const USHORT> delays) {
    const auto width = static_cast<USHORT>(image.width());
    const auto height = static_cast<USHORT>(image.height());
    Check(colors.size() == delays.size(), "GIF 测试样本缺少对应的帧时长");

    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    Check(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                     IID_PPV_ARGS(factory.put()))), "无法创建 GIF 解码组件");
    Check(SUCCEEDED(factory->CreateStream(stream.put())) &&
          SUCCEEDED(stream->InitializeFromMemory(bytes.data(), static_cast<DWORD>(bytes.size()))) &&
          SUCCEEDED(factory->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnLoad, decoder.put())),
          "无法解码 GIF 输出流");
    GUID container{};
    UINT count = 0;
    Check(SUCCEEDED(decoder->GetContainerFormat(&container)) && IsEqualGUID(container, GUID_ContainerFormatGif) &&
          SUCCEEDED(decoder->GetFrameCount(&count)) && count == colors.size(), "GIF 容器格式或帧数错误");
    ComPtr<IWICMetadataQueryReader> metadata;
    Check(SUCCEEDED(decoder->GetMetadataQueryReader(metadata.put())), "无法读取 GIF 全局元数据");
    Check(HasGifShort(*metadata.get(), L"/logscrdesc/Width", width) &&
          HasGifShort(*metadata.get(), L"/logscrdesc/Height", height), "GIF 画布尺寸错误");

    constexpr std::array<BYTE, 11> netscape{'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0'};
    PROPVARIANT value{};
    auto status = metadata->GetMetadataByName(L"/appext/Application", &value);
    const bool hasLoop = SUCCEEDED(status) && value.vt == (VT_VECTOR | VT_UI1) && value.caub.pElems &&
                         std::ranges::equal(std::span(value.caub.pElems, value.caub.cElems), netscape);
    PropVariantClear(&value);
    Check(hasLoop, "GIF 缺少循环应用扩展");
    status = metadata->GetMetadataByName(L"/appext/Data", &value);
    constexpr std::array<BYTE, 4> loopForever{3, 1, 0, 0};
    const bool infinite = SUCCEEDED(status) && value.vt == (VT_VECTOR | VT_UI1) && value.caub.pElems &&
                          value.caub.cElems >= loopForever.size() &&
                          std::ranges::equal(std::span(value.caub.pElems, loopForever.size()), loopForever);
    PropVariantClear(&value);
    Check(infinite, "GIF 循环次数不是无限");

    for (UINT index = 0; index < count; ++index) {
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICFormatConverter> converter;
        UINT w = 0, h = 0;
        Check(SUCCEEDED(decoder->GetFrame(index, frame.put())) && SUCCEEDED(frame->GetSize(&w, &h)) &&
              w == width && h == height, "GIF 帧尺寸错误");
        Check(SUCCEEDED(frame->GetMetadataQueryReader(metadata.put())) &&
              HasGifShort(*metadata.get(), L"/grctlext/Delay", delays[index]), "GIF 帧时长错误");
        Check(SUCCEEDED(factory->CreateFormatConverter(converter.put())) &&
              SUCCEEDED(converter->Initialize(frame.get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                                               nullptr, 0, WICBitmapPaletteTypeCustom)), "无法转换 GIF 帧像素");
        Check(SUCCEEDED(converter->CopyPixels(nullptr, image.stride(), image.byte_size(),
                                              reinterpret_cast<BYTE*>(image.pixels().data()))) &&
              std::ranges::equal(image.pixels(), colors[index]), "GIF 帧的本地色表或像素顺序错误");
    }
}

void TestGif() {
    constexpr int width = 3, height = 2;
    constexpr std::array colors{
        std::array{0xffff0000u, 0xff00ff00u, 0xff0000ffu, 0xff00ff00u, 0xff0000ffu, 0xffff0000u},
        std::array{0xff0000ffu, 0xffffff00u, 0xff0000ffu, 0xffffff00u, 0xff0000ffu, 0xffffff00u},
        std::array{0xff00ff00u, 0xff00ff00u, 0xff00ff00u, 0xff00ff00u, 0xff00ff00u, 0xff00ff00u}
    };
    constexpr std::array<USHORT, colors.size()> delays{10, 27, 1};
    GifEncoder encoder;
    Image image;
    std::vector<std::uint8_t> bytes{0x55};
    Check(encoder.Open(65536, height) == E_INVALIDARG, "GIF 接受了超出 16 位范围的画布");
    Check(SUCCEEDED(encoder.Open(width, height)), "无法创建 GIF 编码器");
    Check(FAILED(encoder.Finish(bytes)) && bytes.size() == 1 && bytes.front() == 0x55,
          "无帧 GIF 覆盖了已有输出");
    Check(encoder.AppendFrame(image, 10) == E_INVALIDARG, "GIF 接受了空帧");
    Check(SUCCEEDED(image.Resize(width, height)), "无法分配 GIF 测试帧");
    Check(encoder.AppendFrame(image, 0) == E_INVALIDARG, "GIF 接受了无效帧时长");
    for (std::size_t index = 0; index < colors.size(); ++index) {
        std::ranges::copy(colors[index], image.pixels().begin());
        const auto before = encoder.encoded_size();
        Check(SUCCEEDED(encoder.AppendFrame(image, delays[index])) && encoder.encoded_size() > before,
              "提交 GIF 帧后未增长输出流");
    }
    Check(SUCCEEDED(encoder.Finish(bytes)) && bytes.back() == 0x3b, "GIF 未写入结束标记");
    CheckGifFrames(bytes, image, colors, delays);
}

// 首、中、尾三帧分别使用不同底色和保护区内容。预期矩形均在测试中直接列出，
// 避免和实现共用换算公式而漏掉奇数尺寸、右下角单像素、向外取整等错误。
void TestGifScaleAndSave() {
    constexpr SIZE original{13, 9};
    constexpr std::array masks{RECT{2, 1, 6, 5}, RECT{12, 8, 13, 9}};
    constexpr std::array colors{0xffff0000u, 0xff00ff00u, 0xff0000ffu};
    constexpr std::array<USHORT, 3> delays{6, 11, 21};
    Check(!GifFrameSize(original, 80).cx && !GifFrameSize({0, 10}, 75).cy && !GifFrameSize({65536, 2}, 100).cx &&
          GifFrameSize({1, 1}, 50).cx == 1 && GifFrameSize({1, 1}, 50).cy == 1, "GIF 缩放尺寸校验错误");
    Image raw, output;
    Check(raw.Resize(original.cx, original.cy) == S_OK && output.Resize(1, 1) == S_OK, "创建缩放帧失败");
    std::ranges::fill(raw.pixels(), 0xffff00ffu);
    output.pixels().front() = 0xff223344u;
    const std::array invalid{masks[0], RECT{12, 8, 14, 9}};
    Check(PrepareGifFrame(raw, invalid, 50, output) == E_INVALIDARG &&
          PrepareGifFrame(raw, masks, 20, output) == E_INVALIDARG &&
          std::ranges::all_of(raw.pixels(), [](auto p) { return p == 0xffff00ffu; }) &&
          output.width() == 1 && output.pixels().front() == 0xff223344u,
          "非法遮挡或缩放档位破坏了原始帧或旧输出");
    Image tiny;
    Check(tiny.Resize(2, 2) == S_OK, "创建微型录制帧失败");
    tiny.pixels().front() = 0xffffffffu;
    Check(PrepareGifFrame(tiny, {}, 50) == S_OK && tiny.width() == 1 && tiny.height() == 1 &&
          tiny.pixels()[0] == 0xff404040u, "缩放丢失单像素线条或通道顺序错误");

    GUID unique{};
    wchar_t token[39]{};
    Check(SUCCEEDED(CoCreateGuid(&unique)) && StringFromGUID2(unique, token, static_cast<int>(std::size(token))) > 0,
          "生成 GIF 测试目录名失败");
    const auto directory = std::filesystem::current_path() / (std::wstring(L"录制测试 ") + token);
    Check(std::filesystem::create_directory(directory), "创建 GIF 中文目录失败");
    const TempDirectory cleanup{directory};
    const auto file = directory / L"录制结果.gif";
    const auto read = [&] { return sample::Read(file); };
    std::vector<std::uint8_t> previous;
    struct ScaleCase { int percent; SIZE size; RECT mask; };
    for (const auto& item : {ScaleCase{100, original, masks[0]}, ScaleCase{75, {10, 7}, {1, 0, 5, 4}},
                             ScaleCase{50, {7, 5}, {1, 0, 4, 3}}}) {
        const auto size = GifFrameSize(original, item.percent);
        Check(size.cx == item.size.cx && size.cy == item.size.cy, "GIF 奇数宽高缩放结果错误");
        GifEncoder encoder;
        Check(encoder.Open(size.cx, size.cy) == S_OK, "打开缩放 GIF 编码器失败");
        std::array<std::vector<std::uint32_t>, 3> expected;
        const std::uint32_t* buffer = nullptr;
        for (std::size_t i = 0; i < colors.size(); ++i) {
            const auto fill = [&](Image& image, std::uint32_t secret) {
                std::ranges::fill(image.pixels(), colors[i]);
                for (const auto& area : masks)
                    for (LONG y = area.top; y < area.bottom; ++y) for (LONG x = area.left; x < area.right; ++x)
                        image.pixels()[static_cast<std::size_t>(y) * original.cx + x] = secret;
            };
            fill(raw, 0xff123400u + static_cast<std::uint32_t>(i));
            Check(PrepareGifFrame(raw, masks, item.percent, output) == S_OK && raw.pixels().back() == 0xff000000u &&
                  output.width() == size.cx && output.height() == size.cy && (!buffer || output.pixels().data() == buffer),
                  "缩放未先保护原始像素、输出尺寸错误或没有复用已有缓冲");
            buffer = output.pixels().data();
            for (LONG y = 0; y < size.cy; ++y) for (LONG x = 0; x < size.cx; ++x) {
                const bool hidden = PtInRect(&item.mask, {x, y}) || (x == size.cx - 1 && y == size.cy - 1);
                expected[i].push_back(hidden ? 0xff000000u : colors[i]);
            }
            Image alternate;
            Check(alternate.Resize(original.cx, original.cy) == S_OK, "分配替换素材失败");
            fill(alternate, 0xffabcdefu);
            Check(PrepareGifFrame(alternate, masks, item.percent) == S_OK &&
                  std::ranges::equal(alternate.pixels(), expected[i]) && std::ranges::equal(output.pixels(), expected[i]) &&
                  encoder.AppendFrame(output, delays[i]) == S_OK, "不同保护内容经缩放泄露到边缘或无法编码");
        }
        std::vector<std::uint8_t> bytes;
        Check(encoder.Finish(bytes) == S_OK, "完成缩放 GIF 失败");
        if (!previous.empty()) {
            Check(FAILED(SaveGifFile(file.c_str(), bytes, false)) && read() == previous,
                  "未经确认覆盖了已有 GIF");
            const HANDLE lock = CreateFileW(file.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            Check(lock != INVALID_HANDLE_VALUE, "独占测试 GIF 失败");
            const auto status = SaveGifFile(file.c_str(), bytes, true);
            CloseHandle(lock);
            Check(FAILED(status) && read() == previous, "目标被占用时错误报告成功或破坏了原文件");
        }
        Check(SaveGifFile(file.c_str(), bytes, !previous.empty()) == S_OK, "保存或替换内存 GIF 失败");
        previous = read();
        Check(previous == bytes && SaveGifFile(file.c_str(), {}, true) == E_INVALIDARG &&
              SaveGifFile(file.c_str(), std::span(bytes).first(bytes.size() - 1), true) == E_INVALIDARG &&
              SaveGifFile(nullptr, bytes, false) == E_INVALIDARG && read() == bytes, "保存改变了字节或用残缺 GIF 覆盖了成品");
        CheckGifFrames(previous, output, expected, delays);
        Check(std::distance(std::filesystem::directory_iterator(directory), std::filesystem::directory_iterator{}) == 1,
              "GIF 保存或重试后遗留临时文件");
    }
}

// 使用独立目录与内存里的 DROPFILES。测试过程中不读取、不清空、不替换系统剪贴板，
// 也不重定向进程临时目录，避免测试失败时退回用户的真实缓存。
void TestGifStorage() {
    namespace fs = std::filesystem;
    GUID unique{};
    wchar_t token[39]{};
    Check(SUCCEEDED(CoCreateGuid(&unique)) && StringFromGUID2(unique, token, static_cast<int>(std::size(token))) > 0,
          "生成 GIF 清理测试目录名失败");
    const auto root = fs::current_path() / (std::wstring(L"清理隔离 ") + token);
    Check(fs::create_directory(root), "无法创建 GIF 清理隔离目录");
    const TempDirectory cleanup{root};
    const auto directory = root / L"Picolet-GifClipboard";
    struct Clipboard {
        HANDLE files = nullptr;
        HRESULT status = S_OK;
        int opens = 0, closes = 0;
        const wchar_t* replacement = nullptr;
        const wchar_t* target = nullptr;
    } mock;
    const detail::GifStorageClipboard clipboard{
        &mock,
        [](void* context, HANDLE& files) noexcept -> HRESULT {
            auto& state = *static_cast<Clipboard*>(context);
            ++state.opens;
            if (FAILED(state.status)) return state.status;
            // 模拟扫描和删除之间有应用把同名文件替换为另一张图片。
            if (state.replacement && !MoveFileExW(state.replacement, state.target, MOVEFILE_REPLACE_EXISTING))
                return LastErrorResult();
            files = state.files;
            return S_OK;
        },
        [](void* context) noexcept { ++static_cast<Clipboard*>(context)->closes; }
    };
    GifStorage info{1, 1};
    const auto inspect = [&] { return detail::ScanGifStorage(root.c_str(), info, nullptr, false); };
    const auto clear = [&](bool expired = false) { return detail::ScanGifStorage(root.c_str(), info, &clipboard, expired); };
    Check(inspect() == S_OK && !info.bytes && !info.count && clear() == S_OK &&
          !fs::exists(directory) && !mock.opens, "空目录统计或清理产生了副作用");
    Check(fs::create_directory(directory), "创建 GIF 专用测试目录失败");
    constexpr unsigned char bytes[]{
        'G','I','F','8','9','a', 1,0,1,0,128,0,0, 0,0,0,255,255,255,
        44,0,0,0,0,1,0,1,0,0, 2,2,68,1,0,59
    };
    const auto create = [&](const fs::path& path) {
        sample::Create(path, bytes);
        return path;
    };
    const auto name = [&](wchar_t digit) {
        return std::wstring(L"Picolet_2026-12-12_10-00-0") + digit + L"_" + token + L".gif";
    };
    const auto current = create(directory / name(L'0'));
    const auto old = create(directory / name(L'1'));
    const auto fresh = create(directory / name(L'2'));
    const auto locked = create(directory / name(L'3'));
    const auto foreign = create(directory / L"无关.gif");
    const auto malformed = create(directory / (std::wstring(L"Picolet_2026-02-30_10-00-00_") + token + L".gif"));
    const auto invalid = directory / name(L'4');
    constexpr std::uint8_t invalidBytes[]{1, 2, 3, 4};
    sample::Create(invalid, invalidBytes);
    const auto outside = create(root / name(L'5'));
    const auto hardLink = directory / name(L'5');
    Check(CreateHardLinkW(hardLink.c_str(), outside.c_str(), nullptr) != FALSE, "创建 GIF 硬链接测试样本失败");
    const auto symbolic = directory / name(L'6');
    // 普通账户可能无符号链接权限。支持创建时同时核对链接本身及其目标均未被处理。
    const bool linked = CreateSymbolicLinkW(symbolic.c_str(), outside.c_str(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE) != FALSE;
    const auto nested = directory / name(L'7');
    Check(fs::create_directory(nested), "创建伪装成 GIF 的子目录失败");
    const auto child = create(nested / name(L'8'));
    const auto expired = fs::file_time_type::clock::now() - std::chrono::hours(25);
    for (const auto& path : {current, old, foreign, malformed, invalid, outside, child}) fs::last_write_time(path, expired);
    const auto accurate = [&](std::size_t count) { return info.count == count && info.bytes == count * sizeof(bytes); };
    Check(inspect() == S_OK && accurate(4) && !mock.opens, "GIF 占用错误计入无关文件、链接或目录");
    mock.status = HRESULT_FROM_WIN32(ERROR_BUSY);
    info = {111, 222};
    Check(clear() == mock.status && info.bytes == 111 && info.count == 222 && fs::exists(old) &&
          fs::exists(fresh) && !mock.closes, "模拟剪贴板占用时清理了文件或误报成功");
    mock.status = S_OK;
    const auto alias = directory / L"." / current.filename();
    const auto size = sizeof(DROPFILES) + (alias.native().size() + 2) * sizeof(wchar_t);
    const GlobalMemory storage(GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, size));
    auto* drop = storage ? static_cast<DROPFILES*>(GlobalLock(storage.get())) : nullptr;
    Check(drop != nullptr, "无法准备模拟文件列表");
    drop->pFiles = sizeof(DROPFILES);
    drop->fWide = TRUE;
    GlobalUnlock(storage.get());
    mock.files = storage.get();
    Check(FAILED(clear()) && fs::exists(old) && info.count == 222 && mock.closes == 1,
          "无法读取模拟文件列表时仍删除了临时文件或没有释放锁");
    drop = static_cast<DROPFILES*>(GlobalLock(storage.get()));
    Check(drop != nullptr, "锁定模拟文件列表失败");
    std::memcpy(drop + 1, alias.c_str(), (alias.native().size() + 1) * sizeof(wchar_t));
    GlobalUnlock(storage.get());
    Check(clear(true) == S_OK && accurate(3) && fs::exists(current) && !fs::exists(old) &&
          fs::exists(fresh) && fs::exists(locked), "24 小时自动清理误删新文件、剪贴板别名或漏删过期文件");
    {
        const auto raw = CreateFileW(locked.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        Check(raw != INVALID_HANDLE_VALUE, "独占 GIF 测试文件失败");
        const KernelHandle hold(raw);
        Check(clear() == S_OK && accurate(2) && fs::exists(current) && !fs::exists(fresh) && fs::exists(locked),
              "主动清理误删被引用或占用的文件，或未报告保留量");
    }
    mock.files = nullptr;
    const auto swap = create(root / L"外部替换.gif");
    mock.replacement = swap.c_str();
    mock.target = current.c_str();
    Check(clear() == S_OK && accurate(1) && fs::exists(current) && !fs::exists(locked) && !fs::exists(swap),
          "清理误删同名替换文件或未处理已解除占用的 GIF");
    mock.replacement = nullptr;
    Check(clear() == S_OK && accurate(0) && !fs::exists(current) && mock.opens == mock.closes + 1,
          "清空模拟剪贴板引用后未正确释放空间或锁定次数不匹配");
    Check(fs::exists(foreign) && fs::exists(malformed) && fs::exists(invalid) && fs::exists(child),
          "主动清理移除了无关文件或子目录中的文件");
    Check(fs::equivalent(hardLink, outside), "主动清理移除了硬链接");
    // 直接读取目录项的重解析标签，避免部分静态链接的 MinGW 文件系统实现跟随链接后报告目标类型。
    const auto symbolicLink = [](const fs::path& path) {
        WIN32_FIND_DATAW entry{};
        const auto search = FindFirstFileW(path.c_str(), &entry);
        if (search == INVALID_HANDLE_VALUE) return false;
        FindClose(search);
        return (entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && entry.dwReserved0 == IO_REPARSE_TAG_SYMLINK;
    };
    Check(!linked || symbolicLink(symbolic), "主动清理移除了符号链接");
    // 把专用目录替换为目录符号链接，链接内的合法同名 GIF 也绝不应被读取或清理。
    const auto otherRoot = root / L"另一临时目录";
    Check(fs::create_directory(otherRoot), "创建目录链接测试环境失败");
    const auto redirect = otherRoot / L"Picolet-GifClipboard";
    if (CreateSymbolicLinkW(redirect.c_str(), directory.c_str(),
                            SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE | SYMBOLIC_LINK_FLAG_DIRECTORY)) {
        create(fresh);
        Check(FAILED(detail::ScanGifStorage(otherRoot.c_str(), info, &clipboard, false)) &&
              fs::exists(fresh) && symbolicLink(redirect), "清理跟随了重解析目录");
        Check(RemoveDirectoryW(redirect.c_str()) != FALSE, "释放测试目录链接失败");
    }
}

void TestGifMasks() {
    DesktopFrame frame;
    frame.bounds = {-12, -8, 8, 8};
    Check(frame.image.Resize(20, 16) == S_OK, "创建遮挡测试底图失败");
    std::ranges::fill(frame.image.pixels(), 0xffffffffu);
    AnnotationHistory history;
    const auto add = [&](EditTool tool, bool filled, POINT first, POINT last, RECT clip) {
        Annotation mark;
        mark.tool = tool;
        mark.filled = filled;
        mark.first = first;
        mark.last = last;
        mark.clip = clip;
        Check(history.Commit(frame, std::move(mark)) == S_OK, "添加录制遮挡测试标注失败");
    };
    const RECT selection{-6, -4, 2, 2};
    std::vector<RECT> masks{{0, 0, 1, 1}};
    add(EditTool::Ellipse, true, {-6, -4}, {1, 1}, frame.bounds);
    add(EditTool::Rectangle, false, {-6, -4}, {1, 1}, frame.bounds);
    add(EditTool::Mosaic, false, {2, 2}, {6, 6}, frame.bounds);
    Check(history.GifMasks(selection, masks) == S_OK && masks.empty(), "错误地引入了椭圆、描边或选区外的遮挡");
    add(EditTool::Mosaic, false, {-2, -2}, {-10, -7}, {-12, -8, -3, 8});
    add(EditTool::Rectangle, true, {-2, -1}, {4, 5}, frame.bounds);
    const RECT first{0, 0, 3, 3}, second{4, 3, 8, 6};
    Check(history.Undo(frame) == S_OK && history.GifMasks(selection, masks) == S_OK &&
          masks.size() == 1 && EqualRect(&masks[0], &first), "撤销或反向拖动的遮挡范围错误");
    Check(history.Redo(frame) == S_OK && history.GifMasks(selection, masks) == S_OK &&
          masks.size() == 2 && EqualRect(&masks[0], &first) && EqualRect(&masks[1], &second),
          "重做后的遮挡未正确裁剪或转换负坐标");
    Check(history.GifMasks({}, masks) == E_INVALIDARG && masks.size() == 2, "空选区破坏了遮挡列表");

    constexpr int width = 8, height = 6;
    Image image;
    Check(ApplyGifMasks(image, masks) == E_INVALIDARG && image.Resize(width, height) == S_OK,
          "空帧检查或遮挡帧分配失败");
    std::ranges::fill(image.pixels(), 0xffffffffu);
    Check(ApplyGifMasks(image, {}) == S_OK, "无标注帧的遮挡处理失败");
    for (const RECT bad : {RECT{}, RECT{-1, 0, 1, 1}, RECT{0, 0, 9, 6}, RECT{0, 0, 8, 7}}) {
        const std::array invalid{first, bad};
        Check(ApplyGifMasks(image, invalid) == E_INVALIDARG &&
              std::ranges::all_of(image.pixels(), [](auto p) { return p == 0xffffffffu; }),
              "非法遮挡未被拒绝或留下了部分写入");
    }

    // 独立实心遮挡覆盖原来两个矩形之间的一列，必须在每一帧都转成不透明黑色。
    add(EditTool::Redact, false, {-3, -4}, {-3, 1}, frame.bounds);
    Check(history.GifMasks(selection, masks) == S_OK && masks.size() == 3, "未加入新的实心遮挡");
    // 两套素材仅保护区域的图案不同，两次编码都应逐帧解码为同一组预期像素。
    constexpr std::array backgrounds{0xffff0000u, 0xff00ff00u, 0xff0000ffu};
    constexpr std::array<USHORT, 3> delays{10, 13, 1};
    std::array<std::array<std::uint32_t, width * height>, 3> expected{};
    for (const auto secret : {0xff123456u, 0xffabcdefu}) {
        GifEncoder encoder;
        Check(encoder.Open(width, height) == S_OK, "创建遮挡测试 GIF 失败");
        for (std::size_t i = 0; i < backgrounds.size(); ++i) {
            for (std::size_t p = 0; p < image.pixels().size(); ++p) {
                const bool hidden = p % width == 3 || (p % width < 3 && p / width < 3) || (p % width >= 4 && p / width >= 3);
                expected[i][p] = hidden ? 0xff000000u : backgrounds[i];
                image.pixels()[p] = hidden ? secret + static_cast<std::uint32_t>(i + p) : backgrounds[i];
            }
            Check(ApplyGifMasks(image, masks) == S_OK && std::ranges::equal(image.pixels(), expected[i]),
                  "帧遮挡未完全覆盖或误改范围外的像素");
            Check(encoder.AppendFrame(image, delays[i]) == S_OK, "提交遮挡测试帧失败");
        }
        std::vector<std::uint8_t> bytes;
        Check(encoder.Finish(bytes) == S_OK, "完成遮挡测试 GIF 失败");
        CheckGifFrames(bytes, image, expected, delays);
    }
}

}  // namespace

int main() {
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initialized)) {
        std::cerr << "无法初始化 COM 测试环境\n";
        return 1;
    }
    int status = 0;
    try {
        TestCrop();
        TestHdrColor();
        TestCaptureDisplay();
        TestSelectionAdjustments();
        TestPrecisionSelection();
        TestPixelColor();
        TestColorClipboard();
        TestMagnifierPosition();
        TestPinShadow();
        TestPinReader();
        TestAnnotations();
        TestAnnotationObjects();
        TestAnnotationInk();
        TestObjectMigration();
        TestReselectHistory();
        TestMosaicDraft();
        TestSparsePatches();
        TestTiledMosaic();
        TestNumberAnnotations();
        TestHighlighter();
        TestRedact();
        TestAnnotationTextBounds();
        TestTextNearBottom();
        TestShapeAnnotations();
        TestShortcuts();
        TestPng();
        TestSplit();
        TestSplitPreview();
        TestSplitPaths();
        TestSaveAndCopy();
        TestGif();
        TestGifMasks();
        TestGifScaleAndSave();
        TestGifStorage();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        status = 1;
    }
    CoUninitialize();
    return status;
}
