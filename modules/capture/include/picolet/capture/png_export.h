#pragma once

#include <picolet/capture/image.h>

namespace picolet {

// 进度回调在编码线程内同步执行。context 由调用方保有，rows 是 WIC 已接收的完整行数，
// 从 0 单调递增至图像高度。提交帧和关闭流可能仍需时间，写完最后一行不等于文件已经保存。
// committing 为 true 的最后一次回调发生在关闭流之后、同目录移动之前。返回 false 可取消保存，
// 一旦此次回调返回 true，即进入不可中断的文件提交阶段。留空表示无需接收进度或取消。
struct PngProgress {
    void* context = nullptr;
    bool (*report)(void* context, UINT rows, bool committing) noexcept = nullptr;

    // 编码器在各批次之间检查是否继续，不向回调借出文件句柄或像素。
    bool Continue(UINT rows, bool committing = false) const noexcept {
        return !report || report(context, rows, committing);
    }
};

// 将完整图像编码为 PNG 并写入 path。调用线程须已初始化 COM，path 和 image 在返回前保持有效。
// 编码在目标目录的临时文件中完成，关闭编码流后再提交到目标路径，避免中途失败截断已有文件。
// replaceExisting 只在调用方已授权覆盖时设为 true。成功返回 S_OK，取消返回 S_FALSE，
// 失败返回对应的 HRESULT。取消或失败均清理临时文件，目标文件保持原状。
HRESULT SavePngFile(const wchar_t* path, const Image& image, bool replaceExisting, PngProgress progress = {}) noexcept;

}  // namespace picolet
