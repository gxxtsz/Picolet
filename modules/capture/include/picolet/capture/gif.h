#pragma once

#include <picolet/capture/image.h>

#include <memory>
#include <span>

namespace picolet {

// 在录制帧中原位写入完全不透明的黑色遮挡。masks 为相对图像左上角的半开像素矩形，
// 固定在画面坐标上，不跟随窗口内容移动。每次采集成功后、比较帧或生成调色板前调用。
// 空列表不改变有效图像。空图、空矩形或越界返回 E_INVALIDARG，整帧保持原样，此帧不得编码。
HRESULT ApplyGifMasks(Image& image, std::span<const RECT> masks) noexcept;

// 将录制区域的物理像素尺寸换算为编码尺寸。仅支持 100、75 和 50 三档百分比，
// 每一维四舍五入且至少保留一个像素。输入非正、档位无效或输出超出 GIF 16 位上限时返回空尺寸。
SIZE GifFrameSize(SIZE source, int scalePercent) noexcept;

// 在采集线程中对每次成功取到的画面执行，之后再比较帧或交给编码器。系统指针是否已经合成
// 由 RegionCaptureSource::Open 的 includeCursor 参数决定，遮挡始终在指针合成之后执行。
// masks 仍使用原始帧的局部物理像素坐标。先遮挡原始像素，再缩放，最后向外取整覆盖缩放后的边缘。
// raw 在成功时已原位遮挡。output 可与 raw 相同，也可传独立缓冲以复用原始帧和缩放帧的内存。
// 失败时两者均保持原状，调用方必须中止本次编码，不得将未经保护的原始帧作为后备图像。
HRESULT PrepareGifFrame(Image& raw, std::span<const RECT> masks, int scalePercent, Image& output) noexcept;
// 单帧原位处理的便捷入口，成功后直接用编码尺寸的图像替换原始画面。
inline HRESULT PrepareGifFrame(Image& frame, std::span<const RECT> masks, int scalePercent) noexcept {
    return PrepareGifFrame(frame, masks, scalePercent, frame);
}

// 将 GifEncoder::Finish 生成的完整字节直接写入指定路径，不重新编码，不接触剪贴板。
// 先独占写入并刷新同目录的临时文件，再一次性提交。只有用户确认覆盖时才传 replaceExisting=true。
// 成功返回 S_OK，失败保留已有目标文件和内存中的 GIF，允许调用者选择其他路径后重试。
HRESULT SaveGifFile(const wchar_t* path, std::span<const std::uint8_t> gif, bool replaceExisting) noexcept;

// 逐帧生成无限循环的 GIF。Open、AppendFrame、Finish 与析构必须在同一个已初始化 COM 的线程执行。
// 编码器拥有自己的输出流，仅在一次 AppendFrame 调用期间读取传入图像，不接管帧缓冲区。
class GifEncoder {
public:
    GifEncoder() noexcept;
    ~GifEncoder();
    GifEncoder(const GifEncoder&) = delete;
    GifEncoder& operator=(const GifEncoder&) = delete;

    // 开始新文件并丢弃此前的编码状态。宽高为原图像素，必须在 GIF 的 16 位尺寸范围内。
    HRESULT Open(int width, int height) noexcept;
    // 追加同尺寸的不透明 BGRA 帧。delayCentiseconds 为百分之一秒，范围为 1 到 65535。
    // 参数错误允许重新提交该帧，WIC 写入失败后须重新 Open。
    HRESULT AppendFrame(const Image& image, UINT delayCentiseconds) noexcept;
    // 返回已提交帧在流中占用的字节数，供调用方在完整帧边界检查大小上限。
    std::uint64_t encoded_size() const noexcept;
    // 提交至少一帧后才能完成。成功时移交完整 GIF 字节并释放编码状态，失败时保留 output。
    HRESULT Finish(std::vector<std::uint8_t>& output) noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};

}  // namespace picolet
