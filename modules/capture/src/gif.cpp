#include <picolet/capture/gif.h>
#include <picolet/win32.h>

#include <shlwapi.h>
#include <wincodec.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <limits>
#include <new>

namespace picolet {
namespace {

// 与 SDK 的 GUID_MetadataFormatAPE 相同。MinGW 的导入库没有导出此 GUID。
constexpr GUID kGifApplicationExtension{0x2e043dc2, 0xc967, 0x4e05, {0x87, 0x5e, 0x61, 0x8b, 0xf6, 0x7e, 0x85, 0xc3}};

HRESULT SetInfiniteLoop(IWICImagingFactory& factory, IWICBitmapEncoder& encoder) noexcept {
    ComPtr<IWICMetadataQueryWriter> metadata, extension;
    HRESULT status = encoder.GetMetadataQueryWriter(metadata.put());
    if (FAILED(status)) return status;
    status = factory.CreateQueryWriter(kGifApplicationExtension, nullptr, extension.put());
    if (FAILED(status)) return status;

    BYTE application[]{'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0'};
    // 子块长度、循环标记、循环次数的低/高字节和结束标记。次数为零表示无限循环。
    BYTE loop[]{3, 1, 0, 0, 0};
    PROPVARIANT value{};
    value.vt = VT_VECTOR | VT_UI1;
    value.caub = {static_cast<ULONG>(sizeof(application)), application};
    status = extension->SetMetadataByName(L"/Application", &value);
    if (FAILED(status)) return status;
    value.caub = {static_cast<ULONG>(sizeof(loop)), loop};
    status = extension->SetMetadataByName(L"/Data", &value);
    if (FAILED(status)) return status;

    value.vt = VT_UNKNOWN;
    value.punkVal = extension.get();
    return metadata->SetMetadataByName(L"/appext", &value);
}

HRESULT StreamSize(IStream& stream, std::uint64_t& size) noexcept {
    STATSTG info{};
    const auto status = stream.Stat(&info, STATFLAG_NONAME);
    if (SUCCEEDED(status)) size = info.cbSize.QuadPart;
    return status;
}

bool ValidMasks(const Image& image, std::span<const RECT> masks) noexcept {
    if (image.empty()) return false;
    // 完整验证后再写入，避免某一处坐标错误时留下仅部分遮挡的帧。
    for (const auto& rect : masks) {
        if (IsRectEmpty(&rect) || rect.left < 0 || rect.top < 0 ||
            rect.right > image.width() || rect.bottom > image.height()) return false;
    }
    return true;
}

void Mask(Image& image, RECT rect) noexcept {
    for (LONG y = rect.top; y < rect.bottom; ++y) {
        auto* row = image.pixels().data() + static_cast<std::size_t>(y) * image.width();
        std::fill(row + rect.left, row + rect.right, 0xff000000u);
    }
}

// 以输出像素中心反算原图上的两个相邻像素，采用 8 位定点权重。缩小整整一半时，
// 横纵两个方向各取一半，避免细线和指针只因落在奇数行或奇数列就完全消失。
struct Sample {
    int first, last;
    std::uint32_t weight;
};

Sample SampleAt(int index, int source, int target) noexcept {
    const auto position = (2LL * index + 1) * source - target;
    const int first = static_cast<int>(position / (2 * target));
    const auto weight = static_cast<std::uint32_t>(((position % (2 * target)) * 256 + target) / (2 * target));
    return {first, std::min(first + 1, source - 1), weight};
}

std::uint32_t Blend(std::uint32_t a, std::uint32_t b, std::uint32_t weight) noexcept {
    // 红蓝通道之间保留八位进位空间，并行完成定点插值；绿色通道单独计算，输出始终不透明。
    constexpr auto rb = 0x00ff00ffu, green = 0x0000ff00u;
    const auto redBlue = (a & rb) * (256 - weight) + (b & rb) * weight + 0x00800080u;
    const auto g = (a & green) * (256 - weight) + (b & green) * weight + 0x00008000u;
    return 0xff000000u | ((redBlue >> 8) & rb) | ((g >> 8) & green);
}

}  // namespace

HRESULT ApplyGifMasks(Image& image, std::span<const RECT> masks) noexcept {
    if (!ValidMasks(image, masks)) return E_INVALIDARG;
    for (const auto& rect : masks) Mask(image, rect);
    return S_OK;
}

SIZE GifFrameSize(SIZE source, int scalePercent) noexcept {
    if (source.cx <= 0 || source.cy <= 0 || (scalePercent != 100 && scalePercent != 75 && scalePercent != 50)) return {};
    const auto scaled = [scalePercent](LONG size) {
        return static_cast<LONG>((static_cast<std::int64_t>(size) * scalePercent + 50) / 100);
    };
    const SIZE result{scaled(source.cx), scaled(source.cy)};
    constexpr auto maxDimension = std::numeric_limits<WORD>::max();
    return result.cx > maxDimension || result.cy > maxDimension ? SIZE{} : result;
}

HRESULT PrepareGifFrame(Image& raw, std::span<const RECT> masks, int scalePercent, Image& output) noexcept {
    const auto size = GifFrameSize({raw.width(), raw.height()}, scalePercent);
    if (!size.cx) return E_INVALIDARG;
    if (scalePercent == 100 && &raw == &output) return ApplyGifMasks(raw, masks);
    if (!ValidMasks(raw, masks)) return E_INVALIDARG;
    // 先备齐所有可能分配失败的缓冲，再改动任何像素。录制线程可跨帧重复使用两个尺寸的位图。
    Image resized;
    auto& destination = (&raw == &output) ? resized : output;
    std::vector<Sample> columns;
    try {
        if (scalePercent != 100) {
            columns.reserve(size.cx);
            for (int x = 0; x < size.cx; ++x) columns.push_back(SampleAt(x, raw.width(), size.cx));
        }
    } catch (...) { return E_OUTOFMEMORY; }
    if (destination.width() != size.cx || destination.height() != size.cy) {
        const auto hr = destination.Resize(size.cx, size.cy);
        if (FAILED(hr)) return hr;
    }
    for (const auto& rect : masks) Mask(raw, rect);
    if (scalePercent == 100) {
        std::ranges::copy(raw.pixels(), destination.pixels().begin());
        return S_OK;
    }
    for (int y = 0; y < size.cy; ++y) {
        const auto row = SampleAt(y, raw.height(), size.cy);
        const auto* top = raw.pixels().data() + static_cast<std::size_t>(row.first) * raw.width();
        const auto* bottom = raw.pixels().data() + static_cast<std::size_t>(row.last) * raw.width();
        auto* dst = destination.pixels().data() + static_cast<std::size_t>(y) * size.cx;
        for (int x = 0; x < size.cx; ++x) {
            const auto& column = columns[x];
            dst[x] = Blend(Blend(top[column.first], top[column.last], column.weight),
                           Blend(bottom[column.first], bottom[column.last], column.weight), row.weight);
        }
    }
    // 使用实际输出宽高折算半开矩形，不能直接乘百分比。奇数尺寸取整后仍要覆盖最右、最下的单像素。
    const auto edge = [](LONG position, int source, LONG target, bool upper) {
        return static_cast<LONG>((static_cast<std::int64_t>(position) * target + (upper ? source - 1 : 0)) / source);
    };
    for (const auto& rect : masks) {
        Mask(destination, {edge(rect.left, raw.width(), size.cx, false), edge(rect.top, raw.height(), size.cy, false),
                           edge(rect.right, raw.width(), size.cx, true), edge(rect.bottom, raw.height(), size.cy, true)});
    }
    if (&raw == &output) output = std::move(resized);
    return S_OK;
}

HRESULT SaveGifFile(const wchar_t* path, std::span<const std::uint8_t> gif, bool replaceExisting) noexcept {
    if (!path || !*path || gif.size() < 14 || gif.size() > MAXDWORD || gif.back() != 0x3b ||
        (std::memcmp(gif.data(), "GIF89a", 6) && std::memcmp(gif.data(), "GIF87a", 6))) return E_INVALIDARG;
    try {
        GUID id{};
        const HRESULT created = CoCreateGuid(&id);
        if (FAILED(created)) return created;
        wchar_t token[39]{};
        if (!StringFromGUID2(id, token, static_cast<int>(std::size(token)))) return E_FAIL;
        const auto target = std::filesystem::absolute(path);
        const auto temporary = target.parent_path() / (std::wstring(L".picolet-") + token + L".tmp");
        // 同目录保证移动不需要跨卷复制。绝不先打开并截断旧文件，写入、刷新或提交失败都可重试。
        const HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                        FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return LastErrorResult();
        const auto size = static_cast<DWORD>(gif.size());
        DWORD written = 0;
        HRESULT status = S_OK;
        if (!WriteFile(file, gif.data(), size, &written, nullptr)) status = LastErrorResult();
        else if (written != size) status = HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
        else if (!FlushFileBuffers(file)) status = LastErrorResult();
        if (!CloseHandle(file) && SUCCEEDED(status)) status = LastErrorResult();
        const DWORD flags = MOVEFILE_WRITE_THROUGH | (replaceExisting ? MOVEFILE_REPLACE_EXISTING : 0u);
        if (SUCCEEDED(status) && !MoveFileExW(temporary.c_str(), target.c_str(), flags)) status = LastErrorResult();
        if (FAILED(status)) DeleteFileW(temporary.c_str());
        return status;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }
}

struct GifEncoder::State {
    HRESULT WriteFrame(const Image& image, WORD delay) noexcept;

    ComPtr<IWICImagingFactory> factory;
    ComPtr<IStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    UINT width = 0, height = 0;
    std::uint64_t bytes = 0;
    HRESULT status = S_OK;
};

HRESULT GifEncoder::State::WriteFrame(const Image& image, WORD delay) noexcept {
    ComPtr<IWICBitmap> bitmap;
    ComPtr<IWICPalette> palette;
    ComPtr<IWICFormatConverter> indexed;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IWICMetadataQueryWriter> metadata;

    // GIF 每帧最多 256 色。按当前画面计算本地色表，使不同帧都可使用完整的颜色预算。
    const auto* pixels = reinterpret_cast<const BYTE*>(image.pixels().data());
    HRESULT hr = factory->CreateBitmapFromMemory(width, height, GUID_WICPixelFormat32bppBGRA,
                                                image.stride(), image.byte_size(), const_cast<BYTE*>(pixels), bitmap.put());
    if (FAILED(hr)) return hr;
    hr = factory->CreatePalette(palette.put());
    if (FAILED(hr)) return hr;
    hr = palette->InitializeFromBitmap(bitmap.get(), 256, FALSE);
    if (FAILED(hr)) return hr;
    hr = factory->CreateFormatConverter(indexed.put());
    if (FAILED(hr)) return hr;
    hr = indexed->Initialize(bitmap.get(), GUID_WICPixelFormat8bppIndexed, WICBitmapDitherTypeNone,
                             palette.get(), 0.0, WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) return hr;

    hr = encoder->CreateNewFrame(frame.put(), nullptr);
    if (FAILED(hr)) return hr;
    hr = frame->Initialize(nullptr);
    if (FAILED(hr)) return hr;
    hr = frame->SetSize(width, height);
    if (FAILED(hr)) return hr;
    WICPixelFormatGUID format = GUID_WICPixelFormat8bppIndexed;
    hr = frame->SetPixelFormat(&format);
    if (FAILED(hr)) return hr;
    if (!IsEqualGUID(format, GUID_WICPixelFormat8bppIndexed)) return WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT;
    hr = frame->SetPalette(palette.get());
    if (FAILED(hr)) return hr;
    hr = frame->GetMetadataQueryWriter(metadata.put());
    if (FAILED(hr)) return hr;
    PROPVARIANT value{};
    value.vt = VT_UI2;
    value.uiVal = delay;
    hr = metadata->SetMetadataByName(L"/grctlext/Delay", &value);
    if (FAILED(hr)) return hr;
    hr = frame->WriteSource(indexed.get(), nullptr);
    if (FAILED(hr)) return hr;
    return frame->Commit();
}

GifEncoder::GifEncoder() noexcept = default;
GifEncoder::~GifEncoder() = default;

HRESULT GifEncoder::Open(int width, int height) noexcept {
    state_.reset();
    constexpr auto maxDimension = std::numeric_limits<WORD>::max();
    if (width <= 0 || height <= 0 || width > maxDimension || height > maxDimension) return E_INVALIDARG;
    std::unique_ptr<State> state(new (std::nothrow) State);
    if (!state) return E_OUTOFMEMORY;
    state->width = static_cast<UINT>(width);
    state->height = static_cast<UINT>(height);
    HRESULT status = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(state->factory.put()));
    if (FAILED(status)) return status;
    // GIF 编码器会连续写入短数据块。使用 Shell 内存流扩充缓冲，避免逐块重分配 HGLOBAL。
    *state->stream.put() = SHCreateMemStream(nullptr, 0);
    if (!state->stream.get()) return E_OUTOFMEMORY;
    status = state->factory->CreateEncoder(GUID_ContainerFormatGif, nullptr, state->encoder.put());
    if (FAILED(status)) return status;
    status = state->encoder->Initialize(state->stream.get(), WICBitmapEncoderNoCache);
    if (FAILED(status)) return status;
    status = SetInfiniteLoop(*state->factory.get(), *state->encoder.get());
    if (SUCCEEDED(status)) state_ = std::move(state);
    return status;
}

HRESULT GifEncoder::AppendFrame(const Image& image, UINT delayCentiseconds) noexcept {
    if (!state_) return E_UNEXPECTED;
    if (FAILED(state_->status)) return state_->status;
    if (image.empty() || static_cast<UINT>(image.width()) != state_->width ||
        static_cast<UINT>(image.height()) != state_->height || delayCentiseconds == 0 ||
        delayCentiseconds > std::numeric_limits<WORD>::max()) return E_INVALIDARG;

    state_->status = state_->WriteFrame(image, static_cast<WORD>(delayCentiseconds));
    if (SUCCEEDED(state_->status)) state_->status = StreamSize(*state_->stream.get(), state_->bytes);
    return state_->status;
}

std::uint64_t GifEncoder::encoded_size() const noexcept {
    return state_ ? state_->bytes : 0;
}

HRESULT GifEncoder::Finish(std::vector<std::uint8_t>& output) noexcept {
    if (!state_) return E_UNEXPECTED;
    if (FAILED(state_->status)) return state_->status;
    if (!state_->bytes) return E_UNEXPECTED;
    auto state = std::move(state_);
    HRESULT status = state->encoder->Commit();
    if (FAILED(status)) return status;
    std::uint64_t size = 0;
    status = StreamSize(*state->stream.get(), size);
    if (FAILED(status)) return status;
    if (!size || size > std::numeric_limits<ULONG>::max()) return STG_E_READFAULT;
    status = state->stream->Seek(LARGE_INTEGER{}, STREAM_SEEK_SET, nullptr);
    if (FAILED(status)) return status;

    try {
        std::vector<std::uint8_t> result(static_cast<std::size_t>(size));
        ULONG read = 0;
        status = state->stream->Read(result.data(), static_cast<ULONG>(size), &read);
        if (FAILED(status)) return status;
        if (read != size) return STG_E_READFAULT;
        output.swap(result);
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }
}

}  // namespace picolet
