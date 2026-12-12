#pragma once

#include <picolet/desktop/gif_options.h>
#include <windows.h>

#include <cstdint>
#include <memory>
#include <span>

namespace picolet {

struct DisplayCaptureProfile;

// Pending 表示仍由会话持有窗口或输出，其他值表示调用方可关闭会话并处理结果。
// DisplayChanged 表示冻结画面与当前显示配置不再一致，须重新框选。预览关闭时如曾复制则返回
// Copied，仅保存到文件则返回 Saved，从未交付则返回 Cancelled。自动复制成功时不要求额外关闭。
enum class GifRecordingResult { Pending, Copied, Cancelled, Failed, DisplayChanged, Saved };

// 只供独立预览替换保存或复制的接收方，正式录制始终使用系统输出。回调在 UI 线程的 Tick
// 中运行，参数依次为调用者上下文、预览窗口、本次 GIF 完整只读字节。不得保留字节指针。
// S_OK 表示交付成功，S_FALSE 表示放弃本次操作，失败时保留预览供用户重试。留空使用系统接口。
struct GifPreviewActions {
    void* context = nullptr;
    HRESULT (*save)(void*, HWND, std::span<const std::uint8_t>) noexcept = nullptr;
    HRESULT (*copy)(void*, HWND, std::span<const std::uint8_t>) noexcept = nullptr;
};

// 一次单屏 GIF 录制及复制会话。公开方法和析构均在所属窗口的 UI 线程执行。
// 采集和编码资源由会话的工作线程创建和释放。调用方须保持 owner 有效，直至 Close 返回。
class GifRecordingSession {
public:
    GifRecordingSession() noexcept;
    ~GifRecordingSession();
    GifRecordingSession(const GifRecordingSession&) = delete;
    GifRecordingSession& operator=(const GifRecordingSession&) = delete;

    // 在程序初始化时注册非激活录制浮窗，失败时返回 false。
    static bool Register(HINSTANCE instance, HICON icon) noexcept;
    // 调用前须隐藏截图遮罩并刷新桌面。area 是同一显示器内的半开物理坐标矩形。
    // seed 是冻结截图的显示器配置，由会话复制后交给后台核对 HDR 模式与参考白。
    // masks 是以选区左上角为原点的物理像素半开矩形，会话独立复制，每帧在编码前实心覆盖。
    // requirePreview 或存在遮挡时，手动和自动停止均进入预览，确认复制前不创建临时文件或写剪贴板。
    // options 是本次会话的设置快照。倒计时结束前不启动取帧线程；F8 注册失败仍可用浮窗控制。
    // S_FALSE 表示显示器已经变化，E_INVALIDARG 表示选区或选项无效。S_OK 表示开始倒计时或异步取帧。
    HRESULT Open(HINSTANCE instance, HWND owner, RECT area, const DisplayCaptureProfile& seed,
                 bool requirePreview = false, std::span<const RECT> masks = {}, GifOptions options = {}) noexcept;
    // 单独展示倒计时面板。hotkeyAvailable 只决定提示及模拟消息的响应，不注册系统热键。
    // 此入口不会采集桌面或创建文件，倒计时结束视为取消，便于验证不同设置下的交互。
    HRESULT OpenCountdown(HINSTANCE instance, HWND owner, GifOptions options, bool hotkeyAvailable) noexcept;
    // 直接预览本程序编码的完整 GIF。会话复制输入字节，不启动桌面采集，界面与录制完成后相同。
    // 调用线程应已初始化 COM。成功后继续调用 Tick，放弃时直接释放内存，无需访问剪贴板。
    HRESULT OpenPreview(HINSTANCE instance, HWND owner, std::span<const std::uint8_t> bytes,
                        GifPreviewActions actions = {}) noexcept;
    // 返回实际停止原因、已编码时长与成品大小。字符串仅在当前会话存续期间有效，Close 前按需复制。
    const wchar_t* Summary() const noexcept;
    // 返回借用的录制或预览窗口句柄，供窗口定位和界面验证使用。关闭后返回空句柄。
    HWND window() const noexcept;
    // 每 100 毫秒在 UI 线程调用，更新录制进度与复制结果。等待用户检查时持续返回 Pending。
    // 收到终态后应调用 Close，此时可根据返回值决定恢复截图还是结束会话。
    GifRecordingResult Tick() noexcept;
    // 中断等待并加入工作线程，再关闭浮窗和释放本次输出。可重复调用，关闭过程不发布剪贴板。
    void Close() noexcept;

private:
    struct State;
    std::shared_ptr<State> state_;  // 另存窗口可分派关闭消息，当前 Tick 返回前保留正在使用的只读字节。
};

}  // namespace picolet
