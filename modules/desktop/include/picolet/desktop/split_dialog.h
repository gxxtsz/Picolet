#pragma once
#include <picolet/capture/split.h>

namespace picolet {

// 对已裁剪且包含标注的图片展示分割线。image 在模态调用期间由上层持有，坐标为原图行数。
// 仅在确认后以严格递增的内部行边界和向上重叠行数替换输出参数，S_FALSE 表示用户取消。
HRESULT PlanSplit(HINSTANCE instance, HWND owner, const Image& image, std::vector<int>& cuts, int& overlap) noexcept;

// 供分段导出及保存偏好选择已有的文件系统文件夹。只选择目录，不创建文件或改动进程工作目录。
// S_OK 时替换 directory，S_FALSE 为取消。调用者应在已初始化 COM 的界面线程上运行。
HRESULT ChooseOutputDirectory(HWND owner, const wchar_t* title, std::wstring& directory) noexcept;

// 锁屏或退出时关闭当前线程的分割线窗口和目录选择器。已经确认的单段由 PNG 保存流程处理。
void CancelSplitDialogs() noexcept;

}  // namespace picolet
