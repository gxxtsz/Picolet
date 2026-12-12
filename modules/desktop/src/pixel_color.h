#pragma once

#include <picolet/desktop/export.h>
#include <picolet/win32.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <cwchar>

namespace picolet {

// color 是图像中的 BGRA 像素，按整数读取为 0xAARRGGBB，与 Win32 的 COLORREF 通道顺序不同。
// 忽略透明度。rgb 为 false 时返回六位大写十六进制颜色（含 # 和前导零），为 true 时返回
// 可直接粘贴到样式表的 rgb(r, g, b)。数组自带终止符，可在放大镜刷新时直接使用，无堆分配。
inline std::array<wchar_t, 32> PixelColorText(std::uint32_t color, bool rgb) noexcept {
    std::array<wchar_t, 32> text{};
    const auto value = static_cast<unsigned>(color & 0x00ffffffu);
    if (rgb) std::swprintf(text.data(), text.size(), L"rgb(%u, %u, %u)", value >> 16, (value >> 8) & 255u, value & 255u);
    else std::swprintf(text.data(), text.size(), L"#%06X", value);
    return text;
}

namespace detail {

// 先准备包含终止符的可移动内存，再尝试打开剪贴板。回调同步执行且不得抛异常，
// publish 仅在返回 S_OK 时接管内存；其余路径由本函数释放。允许单测注入占用和接收行为。
template<class Open, class Wait, class Publish, class Close>
HRESULT PublishColorText(const wchar_t* text, Open open, Wait wait, Publish publish, Close close) noexcept {
    if (!text || !*text) return E_INVALIDARG;
    const auto bytes = (std::wcslen(text) + 1) * sizeof(wchar_t);
    GlobalMemory memory(GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes));
    if (!memory) return E_OUTOFMEMORY;
    auto* data = GlobalLock(memory.get());
    if (!data) return LastErrorResult();
    std::memcpy(data, text, bytes);
    GlobalUnlock(memory.get());

    if (!OpenClipboardWithRetry(open, wait)) return LastErrorResult();
    const HRESULT status = publish(CF_UNICODETEXT, memory.get());
    if (status == S_OK) memory.release();
    close();
    return status;
}

}  // namespace detail

// 用指定窗口作为剪贴板所有者，复制以零结尾的 Unicode 颜色文本。owner 和 text 在返回前须保持有效。
// 与图片复制共用短暂重试机制，只重试打开，不重复清空或写入。打开失败时原剪贴板内容保持不变。
// 成功返回 S_OK，失败返回具体 HRESULT，调用者可保留取色位置并提示用户重试。
inline HRESULT CopyColorText(HWND owner, const wchar_t* text) noexcept {
    if (!owner) return E_INVALIDARG;
    return detail::PublishColorText(text,
        [owner]() noexcept { return OpenClipboard(owner) != FALSE; },
        [](DWORD delay) noexcept { Sleep(delay); },
        [](UINT format, HGLOBAL memory) noexcept {
            if (!EmptyClipboard() || !SetClipboardData(format, memory)) return LastErrorResult();
            return S_OK;
        },
        []() noexcept { CloseClipboard(); });
}

}  // namespace picolet
