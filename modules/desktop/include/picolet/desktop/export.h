#pragma once

#include <picolet/capture/png_export.h>
#include <picolet/capture/split.h>

namespace picolet {

// 将原始尺寸的图片以 DIB 格式写入系统剪贴板。owner 必须是有效窗口，并在调用期间保持有效。
// 剪贴板短时繁忙时仅重试打开动作，复用已准备好的 DIB。成功返回 S_OK，
// 系统接管 DIB 内存，关闭窗口或退出程序后仍可粘贴。
HRESULT CopyImageToClipboard(HWND owner, const Image& image) noexcept;

// 打开系统保存对话框，由用户选路径并确认覆盖。大图在独立线程编码，原生进度窗口
// 继续分派界面消息。调用线程须已初始化 COM，image 在返回前只读，后台线程结束后才返回。
// 保存成功返回 S_OK，选择路径或编码时取消返回 S_FALSE。失败时调用方可以恢复原编辑会话。
HRESULT SavePngWithDialog(HWND owner, const Image& image) noexcept;

// 在 UI 线程收到锁屏、注销或退出通知时调用。同时关闭当前文件选择器，使本线程的保存失效，停止尚未提交的
// 编码，避免会话失效后继续复制。已进入文件移动阶段的保存不会回滚，函数本身不等待工作线程。
void CancelPngExport() noexcept;

// 在窗口所属的 UI 线程调用。调用方已成功保存文件，image 必须是该文件所用的同一份合成结果。
// 复制失败时允许反复只重试复制，绝不再次打开保存对话框或写文件。复制成功或用户选择
// “仅保留文件”都返回 S_OK，表示整个输出流程已结束，不能据此断言剪贴板已更新。
HRESULT CopyAfterSave(HWND owner, const Image& image) noexcept;

// 用同一份原尺寸合成图依次保存 PNG 和复制图片。owner 和 image 在整个模态流程中须保持有效，
// 调用线程须已初始化 COM。取消保存返回 S_FALSE，保存失败原样返回错误，两者都不访问剪贴板。
// 文件落盘后按 CopyAfterSave 的规则完成后续处理，避免因复制失败再次覆盖文件。
HRESULT SaveAndCopy(HWND owner, const Image& image) noexcept;

// 对最终可见图按内部边界分段，每段向上额外保留 overlap 行，后台依次编码，复用一个进度窗。
// directory 必须已存在，每个文件均拒绝覆盖。completed 在所有返回路径上都表示实际已写入的张数。
// 中途取消返回 S_FALSE，已完成的文件保留。可选回调在工作线程接收每一段独立的进度。
HRESULT SavePartsWithProgress(HWND owner, const wchar_t* directory, const Image& image,
                              std::span<const int> cuts, int overlap, std::size_t& completed,
                              PngProgress observer = {}) noexcept;

namespace detail {

// 用于已选好目标、已确认是否允许覆盖的保存流程，也供隔离桌面跳过系统路径选择器验证。
// 在调用方 UI 线程显示可取消的进度窗口，编码线程只读 path 和 image，不持有窗口。
// 可选 observer 随编码线程同步收到每批进度，返回 false 可提前终止，不应在回调中操作窗口。
// 返回 S_OK 表示文件已提交，S_FALSE 表示已取消或会话失效，其他错误直接交给上层处理。
HRESULT SavePngWithProgress(HWND owner, const wchar_t* path, const Image& image, bool replaceExisting,
                            PngProgress observer = {}) noexcept;

// 仅在未取得剪贴板时短暂等待，最多再试三次。回调均不抛异常，失败时保留最后一次打开的错误码。
// 允许测试注入排他占用和等待过程，避免占用真实桌面剪贴板。
template<class Open, class Wait>
bool OpenClipboardWithRetry(Open open, Wait wait) noexcept {
    for (DWORD delay = 15; delay <= 45; delay += 15) {
        if (open()) return true;
        wait(delay);
    }
    return open();
}

// 已落盘后的重试循环。copy 返回 S_OK 才表示复制成功，retry 返回 true 时仅重试复制。
// 同步回调不得抛异常，所有重试始终读取同一份只读像素。
template<class Copy, class Retry>
HRESULT RunCopyAfterSave(const Image& image, Copy copy, Retry retry) noexcept {
    while (copy(image) != S_OK && retry()) {}
    return S_OK;
}

// 用可注入的保存、保存后处理操作验证执行顺序。保存只能执行一次，S_FALSE 也不得进入复制步骤。
template<class Save, class AfterSave>
HRESULT RunSaveAndCopy(const Image& image, Save save, AfterSave afterSave) noexcept {
    const auto status = save(image);
    return status == S_OK ? afterSave(image) : status;
}

}  // namespace detail

}  // namespace picolet
