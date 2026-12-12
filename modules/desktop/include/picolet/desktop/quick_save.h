#pragma once

#include <picolet/capture/png_export.h>

#include <string>

namespace picolet {

// 快速保存只记录固定目录和文件名模板，不记录图片、上次导出文件名或截图内容。
// directory 为绝对文件夹路径。pattern 只用于文件名，无需填写 .png 扩展名。
struct QuickSaveOptions {
    std::wstring directory;
    std::wstring pattern = L"Picolet_{yyyy}{MM}{dd}_{HH}{mm}{ss}";
};

// 读取当前用户的快速保存配置。已配置返回 S_OK；尚未配置返回 S_FALSE，同时提供系统
// “图片”目录及默认模板。读取不创建文件夹或注册表值。损坏、权限不足等失败保留原参数。
HRESULT ReadQuickSave(QuickSaveOptions& options) noexcept;

// 确认目录已存在、模板有效后，将两项作为同一条版本化配置提交，避免只写入其中一项。
// 失败时不更改原设置。此操作不创建文件，不验证以后每次导出时的实际写权限。
HRESULT WriteQuickSave(const QuickSaveOptions& options) noexcept;

// 用本地时间和最终图片的像素尺寸展开文件名，不读取目录或文件系统。大小写敏感的占位符
// 为 {yyyy}、{MM}、{dd}、{HH}、{mm}、{ss}、{w}、{h} 和 {n}。序号从 1 起，至少三位。
// 未用 {n} 时第一张没有后缀，重名后从 _002 起自动编号。成功仅返回带 .png 的文件名。
// 路径、设备名、未知占位符或非法参数返回 E_INVALIDARG，超长和其他失败均保留 name。
HRESULT QuickSaveName(const QuickSaveOptions& options, SIZE size, const SYSTEMTIME& time,
                      unsigned sequence, std::wstring& name) noexcept;

// 在界面线程直接保存最终图片，复用后台 PNG 编码和可取消进度窗。不访问剪贴板，不允许覆盖。
// 编码期间若其他程序抢先创建了目标，也会更换序号重试。只有 S_OK 时才写回绝对路径 savedPath。
// 取消或会话失效返回 S_FALSE，其他错误保留原 HRESULT。窗口和图片须在调用期间保持有效。
HRESULT QuickSavePng(HWND owner, const Image& image, const QuickSaveOptions& options, std::wstring& savedPath) noexcept;

namespace detail {

// 正式入口使用带进度窗口的写入器；隔离测试可以注入同步编码器及提交前的并发写入。
// 写入器必须在返回前结束编码，遵守 replaceExisting=false，不保留路径或图像的引用。
using QuickSaveWriter = HRESULT (*)(HWND owner, const wchar_t* path, const Image& image,
                                    bool replaceExisting, PngProgress observer) noexcept;
HRESULT RunQuickSave(HWND owner, const Image& image, const QuickSaveOptions& options, std::wstring& savedPath,
                     QuickSaveWriter writer, PngProgress observer = {}) noexcept;

}  // namespace detail
}  // namespace picolet
