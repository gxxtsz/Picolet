#include <picolet/capture/split.h>

#include <algorithm>
#include <cstdint>
#include <cwchar>
#include <iterator>
#include <utility>

namespace picolet {
namespace {

bool ValidCuts(std::span<const int> cuts) noexcept {
    int previous = 0;
    for (const int y : cuts) {
        if (y <= previous) return false;
        previous = y;
    }
    return true;
}

// 比较三个颜色通道，忽略透明度和轻微的底色噪声。浅色、深色或彩色背景都可作为空白。
bool Edge(std::uint32_t a, std::uint32_t b) noexcept {
    for (int shift : {0, 8, 16}) {
        const int delta = static_cast<int>((a >> shift) & 255) - static_cast<int>((b >> shift) & 255);
        if (delta < -12 || delta > 12) return true;
    }
    return false;
}

// 一条候选线位于 y-1、y 两行之间。行内的颜色跳变常对应文字笔画，
// 上下两行之间的跳变则可识别水平笔画和图片边缘。只读两行，不生成整图灰度副本。
std::size_t Texture(const Image& image, int y) noexcept {
    const auto width = static_cast<std::size_t>(image.width());
    const auto above = image.pixels().subspan((y - 1) * width, width);
    const auto below = image.pixels().subspan(y * width, width);
    std::size_t score = 0;
    for (std::size_t x = 0; x < width; ++x) {
        score += Edge(above[x], below[x]);
        if (x) {
            score += Edge(above[x - 1], above[x]);
            score += Edge(below[x - 1], below[x]);
        }
    }
    return score;
}

int QuietCut(const Image& image, int target, int radius) noexcept {
    int best = target;
    auto score = Texture(image, target);
    // 从近到远，同分保留更接近目标的位置。若目标本身落在空白中就无需继续扫描。
    for (int distance = 1; distance <= radius && score; ++distance) {
        for (const int y : {target - distance, target + distance}) {
            if (y <= 0 || y >= image.height()) continue;
            const auto candidate = Texture(image, y);
            if (candidate < score) {
                best = y;
                score = candidate;
                if (!score) break;
            }
        }
    }
    return best;
}

}  // namespace

HRESULT SuggestCuts(const Image& image, int height, bool avoidText, std::vector<int>& cuts) noexcept {
    if (image.empty() || height <= 0) return E_INVALIDARG;
    try {
        std::vector<int> result;
        result.reserve((image.height() - 1) / height);
        // 每条线独立围绕原目标搜索，不让上一次偏移累积到末尾。相邻搜索区间严格分离。
        const int radius = (std::min)({96, (height - 1) / 2, (std::max)(2, height / 8)});
        for (std::int64_t next = height; next < image.height(); next += height) {
            const auto y = static_cast<int>(next);
            result.push_back(avoidText && radius ? QuietCut(image, y, radius) : y);
        }
        cuts.swap(result);
        return S_OK;
    } catch (...) { return E_OUTOFMEMORY; }
}

HRESULT SplitRange(SIZE image, std::span<const int> cuts, std::size_t index, int overlap, RECT& source) noexcept {
    if (image.cx <= 0 || image.cy <= 0 || index > cuts.size() || overlap < 0 ||
        !ValidCuts(cuts) || (!cuts.empty() && cuts.back() >= image.cy)) return E_INVALIDARG;
    const LONG top = index ? (std::max)(0, cuts[index - 1] - overlap) : 0;
    source = {0, top, image.cx, index == cuts.size() ? image.cy : cuts[index]};
    return S_OK;
}

HRESULT MakeSplitPaths(const wchar_t* directory, std::span<const int> cuts, std::vector<std::wstring>& paths) noexcept {
    if (!directory || !*directory || !ValidCuts(cuts)) return E_INVALIDARG;
    const DWORD attributes = GetFileAttributesW(directory);
    if (attributes == INVALID_FILE_ATTRIBUTES) return HRESULT_FROM_WIN32(GetLastError());
    if (!(attributes & FILE_ATTRIBUTE_DIRECTORY)) return HRESULT_FROM_WIN32(ERROR_DIRECTORY);
    try {
        SYSTEMTIME now{};
        GetLocalTime(&now);
        wchar_t stamp[48]{};
        if (std::swprintf(stamp, std::size(stamp), L"Picolet_%04d%02d%02d_%02d%02d%02d",
                          now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond) < 0) return E_FAIL;
        std::wstring prefix(directory);
        if (prefix.back() != L'\\' && prefix.back() != L'/') prefix += L'\\';
        prefix += stamp;
        const auto count = cuts.size() + 1;
        const int digits = (std::max)(3, static_cast<int>(std::to_wstring(count).size()));
        std::vector<std::wstring> result;
        result.reserve(count);
        // 即使只有中间某一段已存在，也不能把两次导出混入同一组。
        for (unsigned group = 1; group != 0; ++group) {
            result.clear();
            for (std::size_t part = 1; part <= count; ++part) {
                wchar_t suffix[48]{};
                if (std::swprintf(suffix, std::size(suffix), L"_%02u_%0*zu.png", group, digits, part) < 0) return E_FAIL;
                auto name = prefix + suffix;
                if (GetFileAttributesW(name.c_str()) != INVALID_FILE_ATTRIBUTES) break;
                const auto error = GetLastError();
                if (error != ERROR_FILE_NOT_FOUND) return HRESULT_FROM_WIN32(error);
                result.push_back(std::move(name));
            }
            if (result.size() == count) {
                paths.swap(result);
                return S_OK;
            }
        }
        return HRESULT_FROM_WIN32(ERROR_FILE_EXISTS);
    } catch (...) { return E_OUTOFMEMORY; }
}

}  // namespace picolet
