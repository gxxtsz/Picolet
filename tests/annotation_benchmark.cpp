// 在纯内存长图上比较相距很远的标注。按命令单独计时，图像创建、准备前三笔、
// 生成对照图以及逐像素比对均在计时之外。程序不访问桌面、剪贴板或用户设置。
#include <picolet/capture/capture_edit.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <utility>

namespace {
using namespace picolet;
constexpr LONG kWidth = 1920, kHeight = 30000, kBand = 192;
constexpr std::uint32_t kPaper = 0xffedededu;
constexpr std::array<POINT, 4> kStarts{{{10, 10}, {122, 110}, {kWidth - 105, kHeight - 50},
                                       {kWidth - 118, kHeight - 110}}};
using Samples = std::array<double, 7>;

void Check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

DesktopFrame Background(LONG height) {
    DesktopFrame frame;
    frame.bounds = {0, 0, kWidth, height};
    Check(frame.image.Resize(kWidth, height) == S_OK, "无法分配标注基准底图");
    std::ranges::fill(frame.image.pixels(), kPaper);
    return frame;
}

// 被测长图的裁剪区始终是整图。小图对照组使用相同笔宽、颜色和相对位置，
// 仅将原图纵坐标转换到所在条带的局部坐标，避免依赖长图内部的缓存或分块方式。
Annotation RectangleAt(POINT start, RECT clip) {
    Annotation mark;
    mark.tool = EditTool::Rectangle;
    mark.clip = clip;
    mark.first = start;
    mark.last = {start.x + 85, start.y + 31};
    mark.width = 4;
    mark.color = RGB(222, 5, 10);
    mark.filled = false;
    return mark;
}

// 顶部始终有两笔。底部的第三笔始终存在，第四笔在撤销时消失。
// 额外检查每笔的边线和空心部分，避免两侧同时没有绘制却误判一致。
Image Reference(LONG top, std::size_t count) {
    const auto frame = Background(kBand);
    AnnotationHistory history;
    for (std::size_t i = 0; i < count; ++i) {
        auto point = kStarts[i];
        point.y -= top;
        if (!PtInRect(&frame.bounds, point)) continue;
        Check(history.Commit(frame, RectangleAt(point, frame.bounds)) == S_OK, "创建对照标注失败");
    }
    Image image;
    Check(history.Render(frame, frame.bounds, image) == S_OK, "渲染对照图失败");
    for (std::size_t i = 0; i < count; ++i) {
        auto point = kStarts[i];
        point.y -= top;
        if (!PtInRect(&frame.bounds, point)) continue;
        const auto edge = static_cast<std::size_t>(point.y) * kWidth + point.x + 40;
        Check(image.pixels()[edge] == 0xffde050au && image.pixels()[edge + 15 * kWidth] == kPaper,
              "对照图缺少边线或矩形内部被填充");
    }
    return image;
}

// 直接核验公开输出的全部 57,600,000 个像素。上下与独立小图比较，中间逐一检查底色，
// 既能发现远端标注丢失，也能发现撤销残影以及意外写入中间未标注区域的情况。
void Verify(const DesktopFrame& frame, const AnnotationHistory& history, const Image& top, const Image& bottom) {
    Image output;
    Check(history.Render(frame, frame.bounds, output) == S_OK && output.width() == kWidth &&
          output.height() == kHeight, "长图标注输出尺寸错误");
    const auto pixels = output.pixels();
    const auto band = top.pixels().size();
    Check(std::ranges::equal(pixels.first(band), top.pixels()), "顶部标注与独立对照不符");
    Check(std::ranges::all_of(pixels.subspan(band, pixels.size() - 2 * band),
                              [](std::uint32_t pixel) { return pixel == kPaper; }), "中段出现额外像素");
    Check(std::ranges::equal(pixels.last(band), bottom.pixels()), "底部标注与独立对照不符");
}

// 计时范围只包含单次历史操作，结果单位为毫秒。任何命令失败立即终止，避免将失败耗时计入中位数。
template<class Operation>
double Measure(Operation operation) {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    const auto status = operation();
    const auto end = Clock::now();
    Check(status == S_OK, "标注、撤销或重做失败");
    return std::chrono::duration<double, std::milli>(end - start).count();
}

double Median(Samples values) {
    std::ranges::sort(values);
    return values[values.size() / 2];
}
}  // namespace

int main() {
    try {
        const auto frame = Background(kHeight);
        const auto top = Reference(0, 2);
        const auto three = Reference(kHeight - kBand, 3);
        const auto four = Reference(kHeight - kBand, 4);
        Samples commit{}, undo{}, redo{};
        for (std::size_t round = 0; round <= commit.size(); ++round) {
            AnnotationHistory history;
            for (std::size_t i = 0; i < 3; ++i)
                Check(history.Commit(frame, RectangleAt(kStarts[i], frame.bounds)) == S_OK, "准备前三笔失败");
            auto last = RectangleAt(kStarts.back(), frame.bounds);
            const auto added = Measure([&] { return history.Commit(frame, std::move(last)); });
            Verify(frame, history, top, four);
            const auto removed = Measure([&] { return history.Undo(frame); });
            Verify(frame, history, top, three);
            const auto restored = Measure([&] { return history.Redo(frame); });
            Verify(frame, history, top, four);
            if (round == 0) continue;  // 首轮预热，同样检查输出，耗时不参与统计。
            commit[round - 1] = added;
            undo[round - 1] = removed;
            redo[round - 1] = restored;
        }
        std::cout << "1920 × 30000，预热 1 轮，计时 " << commit.size() << " 轮，所有输出逐像素核验通过。\n"
                  << std::fixed << std::setprecision(4)
                  << "第四笔标注中位数 " << Median(commit) << " ms\n"
                  << "撤销中位数 " << Median(undo) << " ms\n"
                  << "重做中位数 " << Median(redo) << " ms\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
