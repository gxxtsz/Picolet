#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace picolet {

// 专用临时目录内符合 Picolet 命名和文件条件的 GIF 总量。bytes 是文件内容的字节数，
// 不含其它目录、链接、用户另存的图片和文件系统分配开销。count 包括当前剪贴板引用的文件。
struct GifStorage {
    std::uint64_t bytes = 0;
    std::size_t count = 0;
};

// 只读统计临时 GIF，不创建目录、不读取剪贴板。目录尚未创建时返回 S_OK 和零占用。
// 若目录不安全或无法确认占用则返回失败，info 保留原值，不把读取失败当成零占用。
HRESULT InspectGifStorage(GifStorage& info) noexcept;

// 仅在用户明确要求时调用。清理不受 24 小时限制，保留当前剪贴板引用、只读和被占用的文件。
// 返回 S_OK 时 remaining 是清理后的保留量，count 不一定为零。无法读取剪贴板时不删除任何文件；
// 其它失败可能已完成部分清理，remaining 保持原值，调用方应提示失败并重新查询占用。
HRESULT ClearGifStorage(GifStorage& remaining) noexcept;

namespace detail {

// 剪贴板读取约定。open 成功时返回 S_OK，files 是借用的 CF_HDROP，空句柄表示没有文件列表。
// 直到 close 返回前一直保持锁定；失败时 open 自行释放资源。隔离测试使用进程内模拟列表。
struct GifStorageClipboard {
    void* context;
    HRESULT (*open)(void* context, HANDLE& files) noexcept;
    void (*close)(void* context) noexcept;
};

// 生产和测试共用的扫描入口。root 必须是绝对临时目录，只处理它下面的 Picolet-GifClipboard。
// clipboard 为空时仅统计；传入时按 expiredOnly 选择自动过期清理或主动清理，回调只在本次调用有效。
HRESULT ScanGifStorage(const wchar_t* root, GifStorage& result, const GifStorageClipboard* clipboard,
                       bool expiredOnly) noexcept;

}  // namespace detail

// 管理一次 GIF 复制的临时文件。Prepare 与 Copy 可分别在工作线程和 UI 线程执行，调用方须串行移交。
// 析构删除未发布的文件。发布后文件随剪贴板引用保留，后续由 CleanupGifClipboardFiles 清理。
class GifClipboardFile {
public:
    GifClipboardFile() = default;
    ~GifClipboardFile();
    GifClipboardFile(const GifClipboardFile&) = delete;
    GifClipboardFile& operator=(const GifClipboardFile&) = delete;

    // 将完整 GIF 写入专用临时目录。失败会移除本次部分写入的文件，可用原始字节重试。
    HRESULT Prepare(std::span<const std::uint8_t> gif) noexcept;
    // owner 必须是调用线程的有效窗口，gif 须与 Prepare 的内容一致。
    // CF_HDROP 发布成功时返回 S_OK，同时尽量提供 image/gif。剪贴板打不开时返回 ERROR_BUSY 对应的 HRESULT。
    HRESULT Copy(HWND owner, std::span<const std::uint8_t> gif) noexcept;

private:
    std::wstring path_;
    HANDLE pending_ = nullptr; // 发布前保留创建句柄，析构按句柄移除未发布文件，避免误删同名替换文件。
};

// 清理专用临时目录中超过 24 小时且未被当前 CF_HDROP 引用的 Picolet GIF。
// 剪贴板被占用或无法读取文件列表时跳过本次清理。可在应用启动和成功复制后调用。
void CleanupGifClipboardFiles() noexcept;

}  // namespace picolet
