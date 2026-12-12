// 在独立桌面创建真实窗口，只给当前测试进程提供模拟画面和临时配置。
// 测试不切换输入桌面、不发送系统按键、不取桌面像素，也不执行剪贴板发布命令。
#include <picolet/capture/capture_edit.h>
#include <picolet/capture/gif.h>
#include <picolet/capture/png_export.h>
#include <picolet/desktop/gif_recording.h>
#include <picolet/win32.h>

#include <commctrl.h>
#include <objbase.h>
#include <gdiplus.h>

#include <algorithm>
#include <exception>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace picolet;
namespace fs = std::filesystem;
using Window = UniqueHandle<HWND, DestroyWindow>;

void Check(bool passed, const char* message) {
    if (!passed) throw std::runtime_error(message);
}

// 独立进程内覆盖 HKCU，启动项和快捷键的读写均落在新建子键。拒绝重用已有键，
// 保证退出时只清理本次测试创建的内容。真实根键由单独的句柄持有，不受重定向影响。
class IsolatedSettings {
public:
    explicit IsolatedSettings(const std::wstring& name) : path_(L"Software\\" + name) {
        HKEY raw = nullptr;
        Check(RegOpenCurrentUser(KEY_ALL_ACCESS, &raw) == ERROR_SUCCESS, "无法打开注册表根键");
        original_.reset(raw);
        DWORD disposition = 0;
        Check(RegCreateKeyExW(original_.get(), path_.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr,
                              &raw, &disposition) == ERROR_SUCCESS, "无法创建隔离设置");
        sandbox_.reset(raw);
        Check(disposition == REG_CREATED_NEW_KEY, "隔离设置名称重复");
        if (RegOverridePredefKey(HKEY_CURRENT_USER, raw) != ERROR_SUCCESS) {
            sandbox_.reset();
            RegDeleteTreeW(original_.get(), path_.c_str());
            throw std::runtime_error("无法隔离设置");
        }
    }
    ~IsolatedSettings() {
        RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
        sandbox_.reset();
        RegDeleteTreeW(original_.get(), path_.c_str());
    }
private:
    std::wstring path_;
    UniqueHandle<HKEY, RegCloseKey> original_, sandbox_;
};

// 每个用例可在模拟桌面上自由放置标注。坐标使用半开矩形，颜色使用不透明 BGRA。
DesktopFrame MakeFrame(RECT bounds, std::uint32_t color) {
    DesktopFrame frame;
    frame.bounds = bounds;
    Check(SUCCEEDED(frame.image.Resize(bounds.right - bounds.left, bounds.bottom - bounds.top)),
          "无法创建模拟截图");
    std::ranges::fill(frame.image.pixels(), color);
    return frame;
}

// 只打印目标窗口的客户区和子控件。让窗口过程自己处理 WM_PRINTCLIENT，
// 因此测试结果包含实际按钮、字体和预览绘制，且不依赖窗口是否被其他窗口遮挡。
Image PrintClient(HWND window) {
    RECT rect{};
    Image image;
    Check(GetClientRect(window, &rect) && SUCCEEDED(image.Resize(rect.right, rect.bottom)),
          "无法取得窗口客户区");
    const MemoryDc dc(CreateCompatibleDC(nullptr));
    void* pixels = nullptr;
    const auto info = image.BitmapInfo();
    const BitmapHandle bitmap(CreateDIBSection(dc.get(), &info, DIB_RGB_COLORS, &pixels, nullptr, 0));
    Check(dc && bitmap && pixels, "无法创建离屏绘制表面");
    const auto previous = SelectObject(dc.get(), bitmap.get());
    Check(previous && previous != HGDI_ERROR, "无法选择离屏位图");
    SendMessageW(window, WM_PRINT, reinterpret_cast<WPARAM>(dc.get()), PRF_CLIENT | PRF_ERASEBKGND | PRF_CHILDREN);
    const BOOL flushed = GdiFlush();
    SelectObject(dc.get(), previous);
    Check(flushed != FALSE, "无法同步绘制结果");
    std::transform(static_cast<const std::uint32_t*>(pixels),
                   static_cast<const std::uint32_t*>(pixels) + image.pixels().size(), image.pixels().begin(),
                   [](std::uint32_t value) { return value | 0xff000000u; });
    return image;
}

// 默认只做断言。调用者指定证据目录时，按用例名称保存本次模拟画面，便于逐项肉眼复核。
void SaveEvidence(const wchar_t* name, const Image& image) {
    const DWORD length = GetEnvironmentVariableW(L"PICOLET_QA_DIR", nullptr, 0);
    if (!length) return;
    std::wstring directory(length, L'\0');
    const DWORD read = GetEnvironmentVariableW(L"PICOLET_QA_DIR", directory.data(), length);
    Check(read && read < length, "无法读取验收图片目录");
    directory.resize(read);
    fs::create_directories(directory);
    const auto path = fs::path(directory) / name;
    Check(SavePngFile(path.c_str(), image, true) == S_OK, "保存验收图片失败");
}

std::wstring WindowText(HWND window) {
    Check(window && IsWindowVisible(window), "预期的控件不可见");
    std::wstring text(static_cast<std::size_t>(GetWindowTextLengthW(window)) + 1, L'\0');
    text.resize(GetWindowTextW(window, text.data(), static_cast<int>(text.size())));
    return text;
}

// 通过生产标注历史取得遮挡区，使用两种不同颜色模拟桌面内容改变。
// 编码后的字节直接交给预览窗口，跳过实时桌面采集，不启动录制工作线程。
void TestGifPreview(HINSTANCE instance, HWND owner, const fs::path& temporary) {
    auto frame = MakeFrame({0, 0, 400, 200}, 0xffffffffu);
    AnnotationHistory history;
    Annotation mask;
    mask.tool = EditTool::Mosaic;
    mask.clip = frame.bounds;
    mask.first = {32, 48};
    mask.last = {143, 79};
    Check(history.Commit(frame, std::move(mask)) == S_OK, "无法添加测试马赛克");
    std::vector<RECT> masks;
    Check(history.GifMasks(frame.bounds, masks) == S_OK && masks.size() == 1, "未生成录制遮挡区");
    GifEncoder encoder;
    Check(encoder.Open(frame.image.width(), frame.image.height()) == S_OK, "无法创建预览编码器");
    constexpr std::uint32_t first = 0xff18816bu, second = 0xff3064b2u;
    for (const auto color : {first, second}) {
        std::ranges::fill(frame.image.pixels(), color);
        Check(ApplyGifMasks(frame.image, masks) == S_OK && encoder.AppendFrame(frame.image, 50) == S_OK,
              "无法编码带遮挡的帧");
    }
    std::vector<std::uint8_t> bytes;
    Check(encoder.Finish(bytes) == S_OK, "无法提交预览样片");
    GifRecordingSession session;
    Check(session.OpenPreview(instance, owner, bytes) == S_OK, "无法打开 GIF 预览");
    const HWND panel = session.window();
    const HWND copy = GetDlgItem(panel, 6101), discard = GetDlgItem(panel, 6102);
    Check(WindowText(copy) == L"确认复制" && WindowText(discard) == L"放弃", "GIF 预览操作不明确");
    Check(IsWindowEnabled(copy) && IsWindowEnabled(discard), "GIF 预览按钮无法使用");
    const auto checkFrame = [&](std::uint32_t color, const wchar_t* file) {
        const Image preview = PrintClient(panel);
        if (file) SaveEvidence(file, preview);
        // 两色样片的首尾像素均为底色，可用它们定位实际显示矩形。只在遮挡中心取样，
        // 避免窗口边框、文字黑色像素或按 DPI 缩放产生的边缘混色造成误判。
        const auto pixels = preview.pixels();
        const auto begin = std::find(pixels.begin(), pixels.end(), color);
        const auto end = std::find(pixels.rbegin(), pixels.rend(), color);
        Check(begin != pixels.end() && end != pixels.rend(), "GIF 预览未绘制预期帧");
        const auto firstPixel = begin - pixels.begin(), lastPixel = end.base() - pixels.begin() - 1;
        const auto left = firstPixel % preview.width(), top = firstPixel / preview.width();
        const auto width = lastPixel % preview.width() - left + 1;
        const auto height = lastPixel / preview.width() - top + 1;
        Check(width > 80 && height > 40, "预览内容太小或未正确显示");
        const auto x = left + 88 * width / frame.image.width();
        const auto y = top + 64 * height / frame.image.height();
        Check(pixels[static_cast<std::size_t>(y * preview.width() + x)] == 0xff000000u,
              "GIF 预览中原标注位置没有实心遮挡");
    };
    checkFrame(first, L"01-GIF-首帧.png");
    // 同步触发正式播放定时器，避免按墙上时钟睡眠导致慢机器上的用例不稳定。
    SendMessageW(panel, WM_TIMER, 6103, 0);
    checkFrame(second, L"01-GIF-下一帧.png");
    const HWND play = GetDlgItem(panel, 6104), step = GetDlgItem(panel, 6105);
    Check(WindowText(play) == L"暂停" && WindowText(step) == L"下一帧", "缺少逐帧检查操作");
    SendMessageW(play, BM_CLICK, 0, 0);
    Check(WindowText(play) == L"播放", "预览暂停后没有恢复播放入口");
    SendMessageW(panel, WM_TIMER, 6103, 0);
    checkFrame(second, nullptr);
    SendMessageW(step, BM_CLICK, 0, 0);
    checkFrame(first, nullptr);
    Check(session.Tick() == GifRecordingResult::Pending, "预览未等待用户确认");
    Check(!fs::exists(temporary / L"Picolet-GifClipboard"), "确认前已创建 GIF 剪贴板目录");
    SendMessageW(discard, BM_CLICK, 0, 0);
    Check(session.Tick() == GifRecordingResult::Cancelled, "放弃预览后未返回取消状态");
    session.Close();
    Check(!IsWindow(panel) && !fs::exists(temporary / L"Picolet-GifClipboard"), "放弃后遗留预览或文件");
}

void RunWindowTests(const fs::path& temporary) {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    const INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES | ICC_BAR_CLASSES};
    Check(InitCommonControlsEx(&controls) && GifRecordingSession::Register(instance, nullptr),
          "注册原生窗口失败");
    const Window owner(CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"界面验证", WS_POPUP,
                                      0, 0, 1, 1, nullptr, nullptr, instance, nullptr));
    Check(bool(owner), "创建测试所有者窗口失败");
    TestGifPreview(instance, owner.get(), temporary);
}

// 在新线程创建任何窗口或 COM 对象之前绑定桌面。所有窗口和 COM 资源均在本线程内销毁，
// 主线程只在测试线程退出后关闭桌面句柄。隔离失败时终止测试，不退回用户当前桌面。
void RunOnDesktop(HDESK desktop, const fs::path& temporary) {
    Check(SetThreadDesktop(desktop) != FALSE, "无法绑定独立测试桌面");
    Check(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "无法初始化界面线程 COM");
    const Gdiplus::GdiplusStartupInput startup;
    ULONG_PTR token = 0;
    try {
        Check(Gdiplus::GdiplusStartup(&token, &startup, nullptr) == Gdiplus::Ok, "无法初始化 GDI+");
        RunWindowTests(temporary);
    } catch (...) {
        if (token) Gdiplus::GdiplusShutdown(token);
        CoUninitialize();
        throw;
    }
    Gdiplus::GdiplusShutdown(token);
    CoUninitialize();
}
}  // namespace

int main() {
    try {
        const auto name = L"Picolet_UX_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64());
        const IsolatedSettings settings(name);
        const UniqueHandle<HDESK, CloseDesktop> desktop(CreateDesktopW(name.c_str(), nullptr, nullptr, 0,
            DESKTOP_CREATEWINDOW | DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS, nullptr));
        Check(bool(desktop), "无法创建独立测试桌面");
        // TEMP/TMP 仅改变本测试进程。退出前只删除专属的空目录，发现额外输出时留下证据。
        const auto temporary = fs::temp_directory_path() / name;
        Check(fs::create_directory(temporary), "无法创建隔离临时目录");
        Check(SetEnvironmentVariableW(L"TEMP", temporary.c_str()) && SetEnvironmentVariableW(L"TMP", temporary.c_str()),
              "无法隔离 GIF 临时文件");
        std::exception_ptr failure;
        std::thread worker([&] {
            try { RunOnDesktop(desktop.get(), temporary); }
            catch (...) { failure = std::current_exception(); }
        });
        worker.join();
        RemoveDirectoryW(temporary.c_str());
        if (failure) std::rethrow_exception(failure);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
