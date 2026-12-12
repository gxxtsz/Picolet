#pragma once

#include <picolet/capture/image.h>

#include <cstddef>
#include <span>
#include <string>
#include <vector>

namespace picolet {

// 在已裁剪并合成标注的最终图片上按目标高度 height（物理像素）建议分段。
// cuts 严格递增，仅包含内部边界。边界 y 表示上一段止于 y 之前，下一段从 y 开始。
// avoidText 开启时在目标附近优先选择纹理较少的行，无法保证识别所有文字。
// 高度不小于图高时成功返回空列表。空图或非正高度返回 E_INVALIDARG，失败保留原列表。
HRESULT SuggestCuts(const Image& image, int height, bool avoidText, std::vector<int>& cuts) noexcept;

// 根据最终图片尺寸和整组分界计算第 index 段的半开像素矩形，下标从 0 至 cuts.size()。
// 首段从第 0 行开始，后续各段向上额外保留 overlap 行，不越过图片顶部；末段包含最后一行。
// 非正尺寸、无序或越界的分界、下标越界和负重叠均返回 E_INVALIDARG，失败不修改 source。
HRESULT SplitRange(SIZE image, std::span<const int> cuts, std::size_t index, int overlap, RECT& source) noexcept;

// 在已有目录中规划 cuts.size() + 1 个 PNG 文件名，按本地日期时间、组号和段号排列。
// 任一目标已存在时整组换号。此函数只查询名称，不创建或预占文件，失败不改变 paths。
// 实际写入仍须禁止覆盖，以防规划与提交之间其他程序创建了同名文件。
HRESULT MakeSplitPaths(const wchar_t* directory, std::span<const int> cuts, std::vector<std::wstring>& paths) noexcept;

}  // namespace picolet
