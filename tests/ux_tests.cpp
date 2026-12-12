// 在独立桌面创建真实窗口，只给当前测试进程提供模拟画面和临时配置。
// 测试不切换输入桌面、不发送系统按键、不取桌面像素，也不执行剪贴板发布命令。
#include <picolet/capture/capture_edit.h>
#include <picolet/capture/gif.h>
#include <picolet/capture/png_export.h>
#include <picolet/desktop/capture_options.h>
#include <picolet/desktop/export.h>
#include <picolet/desktop/gif_recording.h>
#include <picolet/desktop/long_capture.h>
#include <picolet/desktop/pins.h>
#include <picolet/desktop/quick_save.h>
#include <picolet/desktop/settings.h>
#include <picolet/desktop/shortcut_dialog.h>
#include <picolet/desktop/split_dialog.h>
#include <picolet/resources/resources.h>
#include <picolet/win32.h>
#include "sample_file.h"
#include "../app/privacy.h"

#include <commctrl.h>
#include <objbase.h>
#include <gdiplus.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace picolet {
// UpdateLayeredWindow 的整体透明度不能用 GetLayeredWindowAttributes 可靠读回。
// 只读生产窗口实际保存的混合参数，不替换合成器，也不把此查询暴露给应用调用方。
struct PinTestAccess {
    static BYTE Alpha(const PinWindows& pins, HWND window) noexcept { return pins.Opacity(window); }
};
}  // namespace picolet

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

// 系统的 PRF_CHILDREN 会忽略子窗口裁剪区域，使本应隐藏的快捷键行印在底栏上。
// 按模板顺序先画分组框，再画组内控件，逐一应用生产窗口实际设置的区域。
// footer 只作为断言的边界，不参与裁剪。若布局本身发生重叠，必须报告失败。
void PrintSettingsControls(HWND dialog, HDC dc, LONG footer) {
    SendMessageW(dialog, WM_ERASEBKGND, reinterpret_cast<WPARAM>(dc), 0);
    const UniqueHandle<HRGN, DeleteObject> region(CreateRectRgn(0, 0, 0, 0));
    Check(bool(region), "无法创建设置控件裁剪区域");
    for (HWND child = GetWindow(dialog, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
        if (!IsWindowVisible(child)) continue;
        RECT box{};
        Check(GetWindowRect(child, &box) != FALSE, "无法定位设置控件");
        MapWindowPoints(nullptr, dialog, reinterpret_cast<POINT*>(&box), 2);
        const int shape = GetWindowRgn(child, region.get());
        if (shape == NULLREGION) continue;
        // 未使用 SetWindowRgn 的完整控件返回 ERROR，此时整个窗口矩形均会参与绘制。
        if (shape == ERROR)
            Check(SetRectRgn(region.get(), 0, 0, box.right - box.left, box.bottom - box.top) != FALSE,
                  "无法取得设置控件完整区域");
        Check(OffsetRgn(region.get(), box.left, box.top) != ERROR, "无法换算设置控件可见区域");
        RECT visible{};
        Check(GetRgnBox(region.get(), &visible) != ERROR, "无法读取设置控件可见边界");
        const int id = GetDlgCtrlID(child);
        const bool fixed = id == IDC_SHORTCUT_STATUS || id == IDC_SHORTCUT_RESTORE ||
                           id == IDOK || id == IDCANCEL || id == IDC_APP_VERSION;
        Check(fixed ? visible.top >= footer : visible.bottom <= footer, "滚动设置内容与固定底栏重叠");
        const int state = SaveDC(dc);
        Check(state && SelectClipRgn(dc, region.get()) != ERROR &&
              SetViewportOrgEx(dc, box.left, box.top, nullptr), "无法设置子控件绘制位置");
        SendMessageW(child, WM_PRINT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT | PRF_ERASEBKGND | PRF_NONCLIENT);
        Check(RestoreDC(dc, state) != FALSE, "无法还原设置绘制表面");
    }
}

// 只打印目标窗口的客户区和子控件。让窗口过程自己处理 WM_PRINTCLIENT，
// 因此测试结果包含实际按钮、字体和预览绘制，且不依赖窗口是否被其他窗口遮挡。
Image PrintClient(HWND window, bool systemDialog = false, LONG settingsFooter = 0) {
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
    // 系统任务对话框用 DirectUI 绘制，子元素不一定各有 HWND，由系统统一输出客户区。
    const bool printed = !systemDialog || PrintWindow(window, dc.get(), PW_CLIENTONLY);
    if (settingsFooter) {
        try { PrintSettingsControls(window, dc.get(), settingsFooter); }
        catch (...) {
            SelectObject(dc.get(), previous);
            throw;
        }
    } else if (!systemDialog)
        SendMessageW(window, WM_PRINT, reinterpret_cast<WPARAM>(dc.get()), PRF_CLIENT | PRF_ERASEBKGND | PRF_CHILDREN);
    const BOOL flushed = GdiFlush();
    SelectObject(dc.get(), previous);
    Check(printed, "无法打印系统对话框");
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

// 独立倒计时入口复用正式浮窗，不注册系统热键，不启动取帧线程。即使测试暂停到倒数
// 结束，此入口也只能取消。F8 消息仅发送到本次测试窗口，不向系统注入键盘输入。
void TestGifCountdown(HINSTANCE instance, HWND owner, const fs::path& temporary) {
    GifRecordingSession session;
    for (const bool available : {true, false}) {
        const GifOptions options = available ? GifOptions{3, 75, false, false} : GifOptions{5, 50, true, false};
        Check(session.OpenCountdown(instance, owner, options, available) == S_OK, "无法显示 GIF 倒计时");
        const HWND panel = session.window();
        const HWND finish = GetDlgItem(panel, 6101), cancel = GetDlgItem(panel, 6102), preview = GetDlgItem(panel, 6106);
        const auto status = WindowText(GetDlgItem(panel, 6107));
        const auto hint = WindowText(GetDlgItem(panel, 6108));
        Check(status.find(available ? L"3 秒后开始录制" : L"5 秒后开始录制") != std::wstring::npos &&
              status.find(available ? L"75%" : L"50%") != std::wstring::npos &&
              status.find(available ? L"隐藏指针" : L"显示指针") != std::wstring::npos,
              "GIF 倒计时没有显示当前秒数、编码比例和指针设置");
        Check(hint.find(available ? L"F8 可取消" : L"F8 不可用") != std::wstring::npos &&
              WindowText(cancel) == L"取消" && IsWindowEnabled(cancel) && finish && !IsWindowEnabled(finish) &&
              WindowText(preview) == L"停止并预览" && !IsWindowEnabled(preview), "倒计时按键说明或可用操作不正确");
        SaveEvidence(available ? L"15-GIF-倒计时.png" : L"15-GIF-F8不可用.png", PrintClient(panel));
        SendMessageW(panel, WM_HOTKEY, 6109, MAKELPARAM(MOD_NOREPEAT, VK_F8));
        if (!available) {
            Check(session.Tick() == GifRecordingResult::Pending && IsWindowVisible(panel), "F8 不可用时仍取消了倒计时");
            SendMessageW(cancel, BM_CLICK, 0, 0);
        }
        Check(session.Tick() == GifRecordingResult::Cancelled, "倒计时未按用户要求取消");
        session.Close();
        Check(!IsWindow(panel) && !fs::exists(temporary / L"Picolet-GifClipboard"), "取消后遗留录制窗口或文件");
    }
}

// 两个输出动作都接到内存探针。计数和逐字节比较只在同步回调内进行，不保存会话借出的指针。
// expected 借用测试调用方持有的原始编码结果，寿命长于整个预览窗口。
struct GifOutputProbe {
    std::span<const std::uint8_t> expected;
    HWND panel = nullptr;
    unsigned saves = 0, copies = 0;
    bool intact = true;
    HRESULT result = E_FAIL;
    GifRecordingSession* interrupt = nullptr;

    template<bool copy>
    static HRESULT Receive(void* context, HWND sender, std::span<const std::uint8_t> bytes) noexcept {
        auto& self = *static_cast<GifOutputProbe*>(context);
        if constexpr (copy) ++self.copies;
        else ++self.saves;
        if (self.interrupt && self.saves == 1) {
            // 模拟另存系统窗口内部再次分派定时器，紧接着会话被关闭。不能重复打开另存窗口，
            // 原回调在返回之前仍应能读取同一份字节。只在第一次触发，重入保护失效时也能报告错误。
            if (self.interrupt->Tick() != GifRecordingResult::Pending) self.intact = false;
            self.interrupt->Close();
        }
        if (sender != self.panel || !std::ranges::equal(bytes, self.expected)) self.intact = false;
        return self.result;
    }
};

// 通过实际按钮请求输出，核对取消保存、失败重试、成功后再次输出与关闭返回值。
// 不调用系统保存对话框、临时文件准备逻辑或剪贴板，输出的字节应与用户检查过的成品一致。
void TestGifPreviewActions(HINSTANCE instance, HWND owner, std::span<const std::uint8_t> bytes) {
    for (const bool alsoCopy : {false, true}) {
        GifOutputProbe probe{bytes};
        const GifPreviewActions actions{&probe, GifOutputProbe::Receive<false>, GifOutputProbe::Receive<true>};
        GifRecordingSession session;
        Check(session.OpenPreview(instance, owner, bytes, actions) == S_OK, "无法打开 GIF 输出预览");
        const HWND panel = probe.panel = session.window();
        const HWND save = GetDlgItem(panel, 6106), copy = GetDlgItem(panel, 6101), close = GetDlgItem(panel, 6102);
        const HWND label = GetDlgItem(panel, 6107);
        const auto failed = [label] {
            const auto text = WindowText(label);
            return text.find(L"失败") != std::wstring::npos || text.find(L"无法") != std::wstring::npos;
        };
        const auto summary = WindowText(GetDlgItem(panel, 6108));
        Check(summary.find(L"400 × 200") != std::wstring::npos && summary.find(L"2 帧") != std::wstring::npos &&
              (summary.find(L"KiB") != std::wstring::npos || summary.find(L"MiB") != std::wstring::npos),
              "预览未显示编码尺寸、帧数或文件大小");
        Check(WindowText(save) == L"另存为 GIF…" && IsWindowEnabled(save) && WindowText(copy) == L"确认复制" &&
              WindowText(close) == L"放弃" && !probe.saves && !probe.copies, "预览提前输出或缺少另存入口");
        const auto request = [&](HWND target, HRESULT result) {
            const auto saves = probe.saves, copies = probe.copies;
            probe.result = result;
            SendMessageW(target, BM_CLICK, 0, 0);
            Check(session.Tick() == GifRecordingResult::Pending && IsWindowVisible(panel) && probe.intact &&
                  probe.saves == saves + (target == save) && probe.copies == copies + (target == copy),
                  "预览操作调用次数、接收窗口或 GIF 字节不正确");
            Check(IsWindowEnabled(save) && IsWindowEnabled(copy) && IsWindowEnabled(close),
                  "预览输出后未恢复重试及关闭入口");
        };
        request(save, S_FALSE);
        Check(WindowText(close) == L"放弃", "取消另存被误报为成功");
        request(save, E_FAIL);
        Check(failed() && WindowText(close) == L"放弃", "另存失败没有保留原预览及错误提示");
        if (!alsoCopy) SaveEvidence(L"15-GIF-另存失败可重试.png", PrintClient(panel));
        request(save, S_OK);
        Check(WindowText(close) == L"关闭" && probe.copies == 0, "另存成功后未更新关闭操作或意外复制");
        if (alsoCopy) {
            request(copy, E_FAIL);
            Check(failed(), "复制失败没有保留重试提示");
            request(copy, S_OK);
            Check(WindowText(copy) == L"重新复制", "确认复制后没有再次复制入口");
            request(copy, S_OK);
            SaveEvidence(L"15-GIF-另存后重新复制.png", PrintClient(panel));
        } else SaveEvidence(L"15-GIF-仅另存成功.png", PrintClient(panel));
        SendMessageW(close, BM_CLICK, 0, 0);
        Check(session.Tick() == (alsoCopy ? GifRecordingResult::Copied : GifRecordingResult::Saved),
              "关闭预览时未区分只另存和已复制的结果");
    }
    GifOutputProbe interrupted{bytes};
    GifRecordingSession session;
    interrupted.interrupt = &session;
    Check(session.OpenPreview(instance, owner, bytes, {&interrupted, GifOutputProbe::Receive<false>,
                                                      GifOutputProbe::Receive<true>}) == S_OK, "无法打开中断测试预览");
    interrupted.panel = session.window();
    SendDlgItemMessageW(interrupted.panel, 6106, BM_CLICK, 0, 0);
    Check(session.Tick() == GifRecordingResult::Pending && !session.window() && !IsWindow(interrupted.panel) &&
          interrupted.saves == 1 && !interrupted.copies && interrupted.intact, "另存期间关闭会话导致重入或预览字节失效");
}

// 通过生产标注历史取得遮挡区，使用两种不同颜色模拟桌面内容改变。
// 编码后的字节直接交给预览窗口，跳过实时桌面采集，不启动录制工作线程。
// 返回同一份模拟样片，供隐私窗口测试构造隔离的 GIF 存储快照。
std::vector<std::uint8_t> TestGifPreview(HINSTANCE instance, HWND owner, const fs::path& temporary) {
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
    TestGifPreviewActions(instance, owner, bytes);
    Check(!fs::exists(temporary / L"Picolet-GifClipboard"), "模拟预览输出不应创建剪贴板临时文件");
    return bytes;
}

// 只执行隐私窗口本身的交互。外层应用才有权执行复制、另存、贴图、删除或写入偏好，
// 因而这里可以逐项点击真实按钮，并核对返回的意图及下标，不触及用户数据。
struct PrivacyProbe {
    static constexpr UINT_PTR timer = 0x5056;
    static constexpr std::uint32_t recent = 0xff176756u, earlier = 0xff28578du;
    bool enabled = false, hasImages = false, gifAvailable = false, canClearGif = false, visited = false;
    int command = 0;
    std::size_t index = 0;
    const wchar_t* evidence = nullptr;
    std::exception_ptr failure;

    void Inspect(HWND dialog) const {
        const auto item = [&](int id) {
            const HWND child = GetDlgItem(dialog, id);
            Check(child && IsWindowVisible(child), "隐私窗口缺少预期控件");
            return child;
        };
        const auto usage = WindowText(item(IDC_GIF_USAGE));
        const auto status = WindowText(item(IDC_HISTORY_STATUS));
        Check(IsWindowEnabled(item(IDC_HISTORY_TOGGLE)) &&
              IsDlgButtonChecked(dialog, IDC_HISTORY_TOGGLE) == static_cast<UINT>(enabled ? BST_CHECKED : BST_UNCHECKED) &&
              status.find(!enabled ? L"默认关闭" : hasImages ? L"2 张" : L"0 张") != std::wstring::npos,
              "历史开关与存储状态不一致");
        Check((IsWindowEnabled(item(IDC_GIF_CLEAR)) != FALSE) == canClearGif &&
              usage.find(!gifAvailable ? L"无法读取" : canClearGif ? L"1 个文件" : L"0 个文件") != std::wstring::npos,
              "GIF 文件计数、清理状态或读取失败提示错误");
        for (const int button : {IDC_HISTORY_COPY, IDC_HISTORY_SAVE, IDC_HISTORY_PIN, IDC_HISTORY_CLEAR, IDC_HISTORY_LIST})
            Check((IsWindowEnabled(item(button)) != FALSE) == hasImages, "历史操作与列表是否为空不一致");
        if (hasImages) {
            const HWND list = item(IDC_HISTORY_LIST);
            Check(SendMessageW(list, LB_GETCOUNT, 0, 0) == 2 && SendMessageW(list, LB_GETCURSEL, 0, 0) == 0,
                  "历史打开时没有默认选择最新截图");
            if (index) {
                Check(SendMessageW(list, LB_SETCURSEL, index, 0) == static_cast<LRESULT>(index),
                      "无法选中较早的截图");
                // LB_SETCURSEL 本身不通知父窗口，补发与用户单击列表时相同的选择变化通知。
                SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(IDC_HISTORY_LIST, LBN_SELCHANGE),
                             reinterpret_cast<LPARAM>(list));
            }
        }
        if (!evidence) return;
        const Image picture = PrintClient(dialog, true);
        if (hasImages) {
            // 只在 SS_OWNERDRAW 的实际显示范围内取样。两张测试图片分别为竖图、横图，
            // 不同底色既能验证最新在前，也能发现换行选择后仍旧显示上一张预览的错误。
            RECT box{};
            Check(GetWindowRect(item(IDC_HISTORY_PREVIEW), &box) != FALSE, "未找到历史预览区域");
            MapWindowPoints(nullptr, dialog, reinterpret_cast<POINT*>(&box), 2);
            Check(box.left >= 0 && box.top >= 0 && box.right <= picture.width() && box.bottom <= picture.height(),
                  "历史缩略预览越出客户区");
            const auto expected = index ? earlier : recent;
            const auto other = index ? recent : earlier;
            std::size_t hits = 0;
            for (LONG y = box.top; y < box.bottom; ++y) {
                const auto* row = picture.pixels().data() + y * picture.width();
                hits += std::count(row + box.left, row + box.right, expected);
                Check(std::find(row + box.left, row + box.right, other) == row + box.right, "切换历史后预览残留旧图");
            }
            Check(hits > 100, "预览未绘制选中截图的原始颜色");
        }
        SaveEvidence(evidence, picture);
    }

    static LRESULT CALLBACK Proc(HWND owner, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) noexcept {
        if (msg != WM_TIMER || wp != timer) return DefSubclassProc(owner, msg, wp, lp);
        const HWND dialog = FindWindowW(L"#32770", L"隐私与截图历史");
        if (!dialog || !IsWindowVisible(dialog) || GetWindowThreadProcessId(dialog, nullptr) != GetCurrentThreadId())
            return 0;
        KillTimer(owner, timer);
        auto& self = *reinterpret_cast<PrivacyProbe*>(data);
        try {
            self.Inspect(dialog);
            self.visited = true;
            if (self.command) SendDlgItemMessageW(dialog, self.command, BM_CLICK, 0, 0);
            else ClosePrivacyDialog();  // 模拟锁屏通知要求立即退出隐私窗口，不锁定真实桌面。
        } catch (...) { self.failure = std::current_exception(); }
        if (IsWindowVisible(dialog)) PostMessageW(dialog, WM_CLOSE, 0, 0);
        return 0;
    }
};

void TestPrivacy(HINSTANCE instance, HWND owner, const fs::path& temporary, const std::vector<std::uint8_t>& bytes) {
    ScreenshotHistory history;
    GifStorage gif{};
    const auto choose = [&](int button, PrivacyAction action, std::size_t index, bool available, const wchar_t* file) {
        PrivacyProbe probe;
        probe.enabled = history.enabled();
        probe.hasImages = history.size() != 0;
        probe.gifAvailable = available;
        probe.canClearGif = available && gif.count != 0;
        probe.command = button;
        probe.index = index;
        probe.evidence = file;
        const auto count = history.size();
        const auto wasEnabled = history.enabled();
        const auto used = history.bytes();
        Check(SetWindowSubclass(owner, PrivacyProbe::Proc, 1, reinterpret_cast<DWORD_PTR>(&probe)) &&
              SetTimer(owner, PrivacyProbe::timer, 40, nullptr), "无法监测隐私窗口");
        const auto choice = ShowPrivacy(instance, owner, history, gif, available);
        KillTimer(owner, PrivacyProbe::timer);
        RemoveWindowSubclass(owner, PrivacyProbe::Proc, 1);
        if (probe.failure) std::rethrow_exception(probe.failure);
        const bool output = action == PrivacyAction::Copy || action == PrivacyAction::Save || action == PrivacyAction::Pin;
        Check(probe.visited && choice.action == action && (!output || choice.index == index),
              "隐私窗口返回了错误操作或历史下标");
        Check(count == history.size() && used == history.bytes() && wasEnabled == history.enabled() &&
              !ReadHistoryEnabled(), "仅查看隐私窗口或请求操作就改写了历史或设置");
    };
    Check(!history.enabled() && !ReadHistoryEnabled(), "历史记录没有默认关闭");
    choose(IDC_HISTORY_TOGGLE, PrivacyAction::Toggle, 0, true, L"21-历史默认关闭.png");
    history.Enable(true);
    choose(0, PrivacyAction::Close, 0, true, L"21-已开启但无记录.png");

    // 在已隔离的 TEMP 中写入先前编码生成的样片。只向界面传入存储量快照，不枚举系统剪贴板。
    const auto directory = temporary / L"Picolet-GifClipboard";
    const auto path = directory / L"Picolet_2026-12-12_12-13-14_{12345678-1234-1234-1234-123456789ABC}.gif";
    Check(fs::create_directory(directory), "隐私测试目录已存在或创建失败");
    {
        sample::Create(path, bytes);
        Check(sample::Read(path) == bytes, "无法准备隔离的 GIF 文件");
    }
    Check(picolet::detail::ScanGifStorage(temporary.c_str(), gif, nullptr, false) == S_OK &&
          gif.count == 1 && gif.bytes == bytes.size(), "未正确统计隔离目录的 GIF 样片");
    const auto remember = [&](RECT anchor, std::uint32_t color) {
        auto frame = MakeFrame(anchor, color);
        const int width = frame.image.width(), height = frame.image.height();
        for (int y = height / 5; y < height - 18; ++y) {
            auto* row = frame.image.pixels().data() + y * width;
            std::fill(row + 16, row + width - 16, 0xfff9fbfdu);
            if (y % 44 >= 14 && y % 44 < 22)
                std::fill(row + 34, row + width - 38 - (y / 44) % 3 * 24, 0xff99adc3u);
        }
        Check(history.Remember(std::move(frame.image), anchor) == S_OK, "模拟截图没有加入内存历史");
    };
    remember({-540, 60, -20, 360}, PrivacyProbe::earlier);
    remember({180, 130, 460, 590}, PrivacyProbe::recent);
    choose(IDC_HISTORY_COPY, PrivacyAction::Copy, 0, true, L"21-最新截图预览.png");
    choose(IDC_HISTORY_SAVE, PrivacyAction::Save, 1, true, L"21-选择第二张截图.png");
    choose(IDC_HISTORY_PIN, PrivacyAction::Pin, 1, true, nullptr);
    choose(0, PrivacyAction::Close, 1, true, nullptr);
    choose(IDC_HISTORY_CLEAR, PrivacyAction::Clear, 0, false, L"21-GIF查询失败.png");
    choose(IDC_GIF_CLEAR, PrivacyAction::ClearGif, 0, true, nullptr);
    choose(IDC_HISTORY_TOGGLE, PrivacyAction::Toggle, 0, true, nullptr);
    Check(fs::file_size(path) == bytes.size() && fs::remove(path) && fs::remove(directory),
          "隐私窗口提前清理了样片或产生了额外文件");
}

// 在当前线程内观察真实贴图菜单和重新编辑请求。复制与另存只检查菜单项，
// 不选择它们，避免访问系统剪贴板或显示保存对话框。所有回调均在测试对象存活期内执行。
struct PinProbe {
    PinWindows pins;
    HWND pin = nullptr;
    Image source;
    bool menuValid = false, escapeSent = false, reading = false, locked = false;
    PinCommand opacity = PinCommand::Opacity100;
    Image menuImage;
    std::exception_ptr failure;
    static constexpr UINT_PTR timer = 0x5049;

    static LRESULT CALLBACK OwnerProc(HWND window, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR data) noexcept {
        auto& self = *reinterpret_cast<PinProbe*>(data);
        if (msg == kEditPin) {
            const auto* image = reinterpret_cast<const Image*>(wp);
            const auto sender = reinterpret_cast<HWND>(lp);
            if (sender != self.pin || !self.pins.Owns(image, sender)) return FALSE;
            // 原图仅在本次同步消息中借用，与正式控制窗口一样在返回前复制。
            return CopyImageRect(*image, {0, 0, image->width(), image->height()}, self.source) == S_OK;
        }
        if (msg == WM_NCDESTROY) RemoveWindowSubclass(window, OwnerProc, id);
        return DefSubclassProc(window, msg, wp, lp);
    }

    static LRESULT CALLBACK PinProc(HWND window, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR data) noexcept {
        auto& self = *reinterpret_cast<PinProbe*>(data);
        if (msg == WM_INITMENUPOPUP) {
            const auto menu = reinterpret_cast<HMENU>(wp);
            const auto has = [&](PinCommand command, const wchar_t* caption, bool enabled = true, bool checked = false) {
                wchar_t text[64]{};
                const UINT item = static_cast<UINT>(command);
                const auto state = GetMenuState(menu, item, MF_BYCOMMAND);
                return GetMenuStringW(menu, item, text, 64, MF_BYCOMMAND) && !lstrcmpW(text, caption) &&
                       ((state & (MF_DISABLED | MF_GRAYED)) == 0) == enabled && bool(state & MF_CHECKED) == checked;
            };
            // 不透明度是子菜单。按原生命令 ID 核对互斥勾选，不能只验证主菜单上有入口。
            HMENU opacityMenu = nullptr;
            for (int n = 0; n < GetMenuItemCount(menu); ++n) {
                wchar_t text[64]{};
                if (GetMenuStringW(menu, n, text, 64, MF_BYPOSITION) &&
                    std::wstring_view(text).starts_with(L"不透明度")) opacityMenu = GetSubMenu(menu, n);
            }
            const auto choice = [&](PinCommand command, const wchar_t* caption) {
                if (!opacityMenu) return false;
                const auto idValue = static_cast<UINT>(command);
                const auto state = GetMenuState(opacityMenu, idValue, MF_BYCOMMAND);
                wchar_t text[32]{};
                return GetMenuStringW(opacityMenu, idValue, text, 32, MF_BYCOMMAND) && !lstrcmpW(text, caption) &&
                       !(state & (MF_DISABLED | MF_GRAYED)) && bool(state & MF_CHECKED) == (command == self.opacity);
            };
            self.menuValid = GetMenuItemID(menu, 0) == static_cast<UINT>(PinCommand::Copy) &&
                has(PinCommand::Copy, L"复制原图") && has(PinCommand::Save, L"另存为 PNG…") &&
                has(PinCommand::Edit, L"重新编辑") && has(PinCommand::ActualSize, L"恢复 100%", !self.locked) &&
                has(PinCommand::ToggleReading, self.reading ? L"切换为普通贴图" : L"切换为阅读模式", !self.locked) &&
                (!self.reading || has(PinCommand::FitWidth, L"适应宽度", !self.locked)) &&
                has(PinCommand::ToggleLock, L"锁定位置和缩放", true, self.locked) &&
                has(PinCommand::TogglePassThrough, L"鼠标穿透（从托盘恢复贴图）") &&
                choice(PinCommand::Opacity100, L"100%") && choice(PinCommand::Opacity75, L"75%") &&
                choice(PinCommand::Opacity50, L"50%") && choice(PinCommand::Opacity25, L"25%") &&
                has(PinCommand::Close, L"关闭");
        }
        if (msg == WM_ENTERIDLE && wp == MSGF_MENU && !self.escapeSent) {
            // 此时系统已完成菜单布局。只打印本测试线程自己的弹出菜单，然后在同一消息队列按 Esc。
            const HWND popup = reinterpret_cast<HWND>(lp);
            try {
                Check(GetWindowThreadProcessId(popup, nullptr) == GetCurrentThreadId(), "未找到当前线程的贴图菜单");
                self.menuImage = PrintClient(popup);
                self.escapeSent = PostMessageW(window, WM_KEYDOWN, VK_ESCAPE, 1) != FALSE;
                Check(self.escapeSent, "无法向贴图菜单发送 Esc");
            } catch (...) {
                self.failure = std::current_exception();
                EndMenu();
            }
            return 0;
        }
        if (msg == WM_TIMER && wp == timer) {
            // 失败路径也必须退出系统模态菜单，不能令自动测试一直等待输入。
            self.escapeSent = false;
            EndMenu();
            return 0;
        }
        if (msg == WM_NCDESTROY) RemoveWindowSubclass(window, PinProc, id);
        return DefSubclassProc(window, msg, wp, lp);
    }

    // 菜单检查只读取当前窗口的可用项，随后退出原生菜单循环，避免触发系统保存或剪贴板操作。
    void InspectMenu(HWND target, WPARAM modifiers, bool reader = false, bool lock = false,
                     PinCommand selectedOpacity = PinCommand::Opacity100) {
        reading = reader;
        locked = lock;
        opacity = selectedOpacity;
        menuValid = escapeSent = false;
        Check(SetWindowSubclass(target, PinProc, 1, reinterpret_cast<DWORD_PTR>(this)) &&
              SetTimer(target, timer, 1500, nullptr), "无法监测贴图菜单");
        SendMessageW(target, WM_RBUTTONUP, modifiers, MAKELPARAM(60, 60));
        KillTimer(target, timer);
        if (failure) std::rethrow_exception(failure);
        Check(menuValid, "贴图菜单未创建或缺少操作");
        Check(escapeSent && IsWindowVisible(target), "Esc 未正常退出菜单并保留贴图");
    }
};

void TestPinMenu(HINSTANCE instance) {
    PinProbe probe;
    const Window owner(CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"贴图测试", WS_POPUP,
                                      0, 0, 1, 1, nullptr, nullptr, instance, nullptr));
    Check(owner && SetWindowSubclass(owner.get(), PinProbe::OwnerProc, 1, reinterpret_cast<DWORD_PTR>(&probe)),
          "无法创建模拟贴图接收窗口");
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    Check(GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &monitor) != FALSE, "读取贴图工作区失败");
    // 宽度为工作区扣除阴影后的两倍。由正式适配逻辑缩到 50%，不需要挪动鼠标或改系统分辨率。
    const LONG width = 2 * (monitor.rcWork.right - monitor.rcWork.left - 24);
    const RECT anchor{120, 100, 920, 356};
    auto frame = MakeFrame({0, 0, width, 256}, 0xff145e59u);
    frame.image.pixels().front() = 0xff2d4f6au;
    frame.image.pixels().back() = 0xfffbac35u;
    Check(!ReadPinRightClickClose() && probe.pins.Open(instance, owner.get(), std::move(frame.image), anchor) == S_OK,
          "打开半尺寸贴图失败或默认右键行为错误");
    probe.pin = FindWindowW(L"Picolet.Pin", nullptr);
    RECT rect{};
    Check(probe.pin && GetWindow(probe.pin, GW_OWNER) == owner.get() && GetWindowRect(probe.pin, &rect) &&
          rect.right - rect.left == width / 2 + 24 && rect.bottom - rect.top == 128 + 24, "初始贴图未适配为半尺寸");
    probe.InspectMenu(probe.pin, 0);
    SaveEvidence(L"04-贴图右键菜单.png", probe.menuImage);
    SendMessageW(probe.pin, WM_COMMAND, static_cast<WPARAM>(PinCommand::Edit), 0);
    Check(probe.source.width() == width && probe.source.height() == 256 &&
          probe.source.pixels().front() == 0xff2d4f6au && probe.source.pixels().back() == 0xfffbac35u,
          "编辑没有取得原分辨率贴图及其首尾像素");
    SendMessageW(probe.pin, WM_COMMAND, static_cast<WPARAM>(PinCommand::ActualSize), 0);
    Check(GetWindowRect(probe.pin, &rect) && rect.right - rect.left == width + 24 &&
          rect.bottom - rect.top == 256 + 24, "恢复 100% 没有还原贴图物理尺寸");
    auto other = MakeFrame({0, 0, 180, 80}, 0xff244f73u);
    Check(probe.pins.Open(instance, owner.get(), std::move(other.image), anchor) == S_OK, "第二张贴图创建失败");
    SendMessageW(probe.pin, WM_COMMAND, static_cast<WPARAM>(PinCommand::Close), 0);
    const HWND remaining = FindWindowW(L"Picolet.Pin", nullptr);
    Check(!IsWindow(probe.pin) && remaining && GetWindow(remaining, GW_OWNER) == owner.get(), "关闭未仅作用于当前贴图");
    Check(SUCCEEDED(WritePinRightClickClose(true)), "无法设置右键直接关闭");
    probe.InspectMenu(remaining, MK_SHIFT);
    SendMessageW(remaining, WM_RBUTTONUP, 0, MAKELPARAM(30, 30));
    Check(!IsWindow(remaining) && SUCCEEDED(WritePinRightClickClose(false)), "兼容模式没有直接关闭贴图");
}

// 将几张真实分层窗口置于同一个独立桌面，逐步叠加锁定、穿透和不同来源的隐藏状态。
// 所谓单次排除仅调用取帧前后的同步窗口管理入口，测试不读取桌面画面，也不改系统设置。
void TestPinManagement(HINSTANCE instance) {
    using Command = PinCommand;
    PinProbe probe;
    auto& pins = probe.pins;
    const Window owner(CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"贴图管理测试", WS_POPUP,
                                      0, 0, 1, 1, nullptr, nullptr, instance, nullptr));
    Check(owner && SetWindowSubclass(owner.get(), PinProbe::OwnerProc, 1, reinterpret_cast<DWORD_PTR>(&probe)) &&
          !pins.HasVisible() && !pins.CanRestore() && pins.Count() == 0, "创建贴图管理测试窗口失败");
    const auto open = [&](LONG x, std::uint32_t color) {
        auto frame = MakeFrame({0, 0, 320, 160}, color);
        for (int y = 24; y < 138; ++y) {
            if (y % 32 < 7) std::fill_n(frame.image.pixels().data() + y * 320 + 25, 223, 0xfff9fbfdu);
        }
        Check(pins.Open(instance, owner.get(), std::move(frame.image), {x, 110, x + 320, 270}) == S_OK,
              "无法打开批量管理用贴图");
        const HWND window = FindWindowW(L"Picolet.Pin", nullptr);
        Check(window && IsWindowVisible(window) && GetWindow(window, GW_OWNER) == owner.get() &&
              PinTestAccess::Alpha(pins, window) == 255, "新贴图应以完整不透明度显示");
        return window;
    };
    const auto first = open(80, 0xff1e557au);
    probe.pin = first;
    const auto command = [&](Command id) { SendMessageW(first, WM_COMMAND, static_cast<WPARAM>(id), 0); };
    const auto style = [&] { return GetWindowLongPtrW(first, GWL_EXSTYLE); };
    const auto original = style();
    RECT before{}, after{};
    Check(GetWindowRect(first, &before) && (original & WS_EX_LAYERED) && (original & WS_EX_TOPMOST) &&
          !(original & WS_EX_TRANSPARENT), "初始贴图缺少分层置顶样式或已意外穿透");
    const auto opacity = [&](Command id, BYTE expected) {
        command(id);
        Check(PinTestAccess::Alpha(pins, first) == expected && GetWindowRect(first, &after) &&
              EqualRect(&after, &before), "切换不透明度改变了窗口几何或没有提交目标混合参数");
        probe.InspectMenu(first, 0, false, false, id);
    };
    opacity(Command::Opacity25, 64);
    opacity(Command::Opacity75, 191);
    opacity(Command::Opacity100, 255);
    opacity(Command::Opacity50, 128);
    SaveEvidence(L"19-贴图-显示与穿透菜单.png", probe.menuImage);
    command(Command::ToggleLock);
    Check(WritePinRightClickClose(true) == S_OK, "无法写入隔离的右键关闭偏好");
    probe.InspectMenu(first, 0, false, true, Command::Opacity50);
    SaveEvidence(L"19-贴图-锁定后菜单.png", probe.menuImage);
    Check(SUCCEEDED(WritePinRightClickClose(false)), "未能恢复隔离的右键偏好");
    SendMessageW(first, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(60, 60));
    Check(GetCapture() != first, "锁定的贴图仍然进入拖动");
    command(Command::ToggleReading);
    Check(GetWindowRect(first, &after) && EqualRect(&before, &after) &&
          WindowText(first).find(L"阅读模式") == std::wstring::npos, "锁定后仍能通过命令切换视窗");
    command(Command::Edit);
    Check(probe.source.width() == 320 && probe.source.height() == 160 &&
          probe.source.pixels().front() == 0xff1e557au, "重新编辑错误地包含了贴图透明度或阴影");

    const auto second = open(455, 0xff187066u);
    Check(first != second && pins.Count() == 2 && pins.HasVisible() && !pins.CanRestore(),
          "新贴图继承了其他窗口的穿透或隐藏状态");
    command(Command::TogglePassThrough);
    MSG notification{};
    Check(style() == (original | WS_EX_TRANSPARENT) && !(GetWindowLongPtrW(second, GWL_EXSTYLE) & WS_EX_TRANSPARENT) &&
          pins.CanRestore() && pins.HasVisible() &&
          PeekMessageW(&notification, owner.get(), kPinPassThrough, kPinPassThrough, PM_REMOVE),
          "穿透未作用于指定贴图、破坏原有样式或没有通知托盘恢复入口");
    Check(pins.Exclude(true) == S_OK && pins.Exclude(true) == S_OK && !pins.HasVisible() &&
          !IsWindowVisible(first) && !IsWindowVisible(second) && !pins.CanRestore(),
          "截图排除未同步隐藏全部可见窗口或仍能提前恢复");
    pins.RestoreAll();
    Check(!IsWindowVisible(first) && !IsWindowVisible(second), "截图期间托盘恢复提前露出贴图");
    Check(pins.Exclude(false) == S_OK && pins.Exclude(false) == S_OK && IsWindowVisible(first) &&
          IsWindowVisible(second) && style() == (original | WS_EX_TRANSPARENT) && pins.CanRestore(),
          "单次排除结束未恢复原来的可见和穿透状态");
    pins.HideAll();
    pins.HideAll();
    Check(pins.Count() == 2 && !pins.HasVisible() && pins.CanRestore() && !IsWindowVisible(first) &&
          !IsWindowVisible(second), "重复隐藏全部时丢失了贴图或恢复入口");

    // 先由用户手动隐藏前两张，随后只排除新贴图。截图结束不能把用户隐藏的贴图带回来。
    const auto third = open(250, 0xffb36235u);
    Check(third != first && third != second && pins.Count() == 3 && pins.CanRestore() && pins.HasVisible() &&
          pins.Exclude(true) == S_OK && !IsWindowVisible(third) && pins.Exclude(false) == S_OK &&
          IsWindowVisible(third) && !IsWindowVisible(first) && !IsWindowVisible(second),
          "单次排除没有区分用户主动隐藏和本次临时隐藏");
    // 模拟应用进入重编时单独隐藏原图。托盘只处理自己隐藏的窗口，并解除鼠标穿透。
    ShowWindow(third, SW_HIDE);
    pins.RestoreAll();
    Check(IsWindowVisible(first) && IsWindowVisible(second) && !IsWindowVisible(third) &&
          !pins.CanRestore() && style() == original && PinTestAccess::Alpha(pins, first) == 128 &&
          GetWindowRect(first, &after) && EqualRect(&before, &after), "批量恢复误显示重编原图或改变贴图状态");
    probe.InspectMenu(first, 0, false, true, Command::Opacity50);
    command(Command::ToggleLock);
    probe.InspectMenu(first, 0, false, false, Command::Opacity50);
    pins.CloseAll();
    Check(!pins.Count() && !pins.HasVisible() && !pins.CanRestore() && !IsWindow(first) && !IsWindow(second) &&
          !IsWindow(third), "关闭全部未清理隐藏贴图或仍留下无效恢复入口");
}

// 使用超过 32767 行的模拟长图。首尾色带、末行和正文等距分隔线都属于原图，
// 从实际客户区绘制结果反推阅读位置和缩放倍率，不读取窗口内部的滚动量。
void TestPinReader(HINSTANCE instance) {
    PinProbe probe;
    const Window owner(CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"长图贴图测试", WS_POPUP,
                                      0, 0, 1, 1, nullptr, nullptr, instance, nullptr));
    Check(owner && SetWindowSubclass(owner.get(), PinProbe::OwnerProc, 1, reinterpret_cast<DWORD_PTR>(&probe)),
          "无法创建长图重编接收窗口");
    constexpr int width = 1440, height = 33280, period = 64, shadow = 12;
    constexpr std::uint32_t head = 0xff194869u, rule = 0xffbbcddcu, tail = 0xff136f62u, last = 0xfff6a523u;
    auto frame = MakeFrame({0, 0, width, height}, 0xfff9fbfdu);
    for (int y = 0; y < height; ++y) {
        auto* row = frame.image.pixels().data() + static_cast<std::size_t>(y) * width;
        const int local = y % period;
        if (y < period) std::fill_n(row, width, head);
        else if (y >= height - period) std::fill_n(row, width, y == height - 1 ? last : tail);
        else if (local < 8) std::fill_n(row, width, rule);
        else {
            if (local >= 16 && local < 56) std::fill_n(row + 24, 56, y / period % 2 ? 0xff679aabu : 0xff96b99fu);
            if (local >= 20 && local < 30) std::fill_n(row + 98, 390 + y / period % 5 * 65, 0xff435974u);
            if (local >= 42 && local < 47) std::fill_n(row + 98, 940, 0xff8da1b3u);
        }
    }
    Check(probe.pins.Open(instance, owner.get(), std::move(frame.image), {60, 60, 740, 480}) == S_OK,
          "无法打开超长贴图");
    probe.pin = FindWindowW(L"Picolet.Pin", nullptr);
    RECT initial{};
    Check(probe.pin && GetWindow(probe.pin, GW_OWNER) == owner.get() && GetWindowRect(probe.pin, &initial) &&
          WindowText(probe.pin).find(L"阅读模式") != std::wstring::npos, "超长图未自动进入阅读模式");
    const auto capture = [&] {
        RECT current{};
        Check(GetWindowRect(probe.pin, &current) && EqualRect(&initial, &current), "缩放或滚动改变了阅读视窗大小或位置");
        return PrintClient(probe.pin);
    };
    const auto command = [&](PinCommand id) { SendMessageW(probe.pin, WM_COMMAND, static_cast<WPARAM>(id), 0); };
    // 滚轮消息包含模拟指针的屏幕坐标，绝不移动真实指针，也不向其他窗口转发输入。
    const auto wheel = [&](int steps, UINT modifiers = 0) {
        SendMessageW(probe.pin, WM_MOUSEWHEEL, MAKEWPARAM(modifiers, steps * WHEEL_DELTA),
                     MAKELPARAM((initial.left + initial.right) / 2, (initial.top + initial.bottom) / 2));
    };
    const auto spacing = [&](const Image& picture) {
        int first = -1;
        bool previous = false;
        for (int y = shadow; y < picture.height() - shadow; ++y) {
            const bool here = picture.pixels()[static_cast<std::size_t>(y) * picture.width() + picture.width() / 2] == rule;
            if (here && !previous) {
                if (first >= 0) return y - first;
                first = y;
            }
            previous = here;
        }
        throw std::runtime_error("阅读区没有绘制连续的原图行");
    };
    const auto top = capture();
    const int fit = MulDiv(period, top.width() - 2 * shadow, width);
    Check(std::abs(spacing(top) - fit) <= 2 && top.pixels()[top.width() * (shadow + 5) + top.width() / 2] == head,
          "阅读视窗未从首行适应宽度");
    SaveEvidence(L"14-贴图-顶部适宽.png", top);
    probe.InspectMenu(probe.pin, 0, true);
    SaveEvidence(L"14-贴图-阅读菜单.png", probe.menuImage);
    command(PinCommand::ActualSize);
    Check(spacing(capture()) == period, "阅读视窗 100% 未按原始行距显示");
    wheel(1, MK_CONTROL);
    const auto zoomed = capture();
    Check(spacing(zoomed) > period, "Ctrl 滚轮没有放大正文");
    SaveEvidence(L"14-贴图-放大正文.png", zoomed);
    wheel(-1, MK_SHIFT);
    const auto shifted = capture();
    Check(!std::ranges::equal(zoomed.pixels(), shifted.pixels()) && spacing(shifted) == spacing(zoomed),
          "Shift 滚轮未横向浏览或意外改变倍率");
    // 锁定仅禁止拖动和缩放。滚轮阅读必须继续可用，隐藏、排除和恢复也不能重置阅读位置。
    command(PinCommand::ToggleLock);
    probe.InspectMenu(probe.pin, 0, true, true);
    SaveEvidence(L"19-阅读-锁定菜单.png", probe.menuImage);
    const auto locked = capture();
    wheel(1, MK_CONTROL);
    command(PinCommand::FitWidth);
    command(PinCommand::ActualSize);
    Check(std::ranges::equal(locked.pixels(), capture().pixels()), "锁定后阅读倍率仍会被滚轮或命令改变");
    wheel(-3);
    const auto scrolled = capture();
    Check(spacing(scrolled) == spacing(locked) && !std::ranges::equal(locked.pixels(), scrolled.pixels()),
          "锁定后无法继续阅读或滚轮改变了倍率");
    SaveEvidence(L"19-阅读-锁定后滚动.png", scrolled);
    probe.pins.HideAll();
    Check(!IsWindowVisible(probe.pin), "批量隐藏漏掉阅读贴图");
    probe.pins.RestoreAll();
    Check(IsWindowVisible(probe.pin) && probe.pins.Exclude(true) == S_OK && !IsWindowVisible(probe.pin) &&
          probe.pins.Exclude(false) == S_OK && IsWindowVisible(probe.pin) &&
          std::ranges::equal(scrolled.pixels(), capture().pixels()), "恢复阅读时视窗位置、倍率或滚动行发生变化");
    command(PinCommand::ToggleLock);
    command(PinCommand::FitWidth);
    const auto fitted = capture();
    Check(spacing(fitted) == spacing(top) && fitted.pixels()[top.width() * (shadow + 5) + top.width() / 2] == head,
          "重新适宽后没有回到长图顶部");
    command(PinCommand::ActualSize);
    for (int i = 0; i < 5; ++i) wheel(-100);
    const auto bottom = capture();
    Check(spacing(bottom) == period && std::ranges::count(bottom.pixels(), last) >= bottom.width() - 2 * shadow &&
          std::ranges::find(bottom.pixels(), head) == bottom.pixels().end(), "纵向滚动未以原尺寸抵达长图最后一行");
    SaveEvidence(L"14-贴图-滚到末行.png", bottom);
    command(PinCommand::Edit);
    Check(probe.source.width() == width && probe.source.height() == height &&
          probe.source.pixels().front() == head && probe.source.pixels().back() == last,
          "重新编辑只取得可见视窗，未能保留完整原图");
    command(PinCommand::ToggleReading);
    Check(WindowText(probe.pin).find(L"阅读模式") == std::wstring::npos, "阅读视窗无法切回普通贴图");
    command(PinCommand::ActualSize);
    Check(WindowText(probe.pin).find(L"阅读模式") != std::wstring::npos && spacing(PrintClient(probe.pin)) == period,
          "超长图切回普通模式后恢复 100% 未使用安全的阅读视窗");
    command(PinCommand::Close);
    Check(!IsWindow(probe.pin), "阅读视窗无法关闭");
}

// 在系统对话框自己的模态循环内检查引导。只向本线程的引导窗口发送按钮消息，
// 不模拟全局输入，不注册热键，也不执行返回动作对应的实际截图或设置操作。
struct GuideProbe {
    static constexpr UINT_PTR timer = 0x4755;
    int button = 0;
    bool clicked = false;
    Image picture;
    std::exception_ptr failure;

    static LRESULT CALLBACK OwnerProc(HWND owner, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) noexcept {
        if (msg != WM_TIMER || wp != timer) return DefSubclassProc(owner, msg, wp, lp);
        auto& self = *reinterpret_cast<GuideProbe*>(data);
        const HWND dialog = FindWindowW(L"#32770", nullptr);
        if (!dialog || !IsWindowVisible(dialog) || GetWindowThreadProcessId(dialog, nullptr) != GetCurrentThreadId())
            return 0;
        try {
            // 已经点击过但对话框仍在，说明按钮编号失效。关闭窗口并在退出模态循环后报告。
            Check(!self.clicked, "截图指南按钮未响应");
            Check(WindowText(dialog) == L"Picolet · 截图指南", "截图指南标题错误");
            self.picture = PrintClient(dialog, true);
            self.clicked = PostMessageW(dialog, TDM_CLICK_BUTTON, self.button, 0) != FALSE;
            Check(self.clicked, "无法点击截图指南按钮");
        } catch (...) {
            self.failure = std::current_exception();
            PostMessageW(dialog, WM_CLOSE, 0, 0);
        }
        return 0;
    }
};

// 模拟各类注册结果，覆盖首次手动启动、随后启动和单独的冲突提示。已看标记
// 通过进程隔离的 HKCU 读取，不访问真实启动项。仅展示提示不能吞掉首次引导。
void TestCaptureGuide(HWND owner) {
    auto keys = DefaultShortcuts();
    const auto open = [&](ShortcutError error, bool first, int button, GuideAction expected, const wchar_t* file) {
        GuideProbe probe;
        probe.button = button;
        Check(SetWindowSubclass(owner, GuideProbe::OwnerProc, 1, reinterpret_cast<DWORD_PTR>(&probe)) != FALSE,
              "无法监测截图指南");
        const auto timer = SetTimer(owner, GuideProbe::timer, 100, nullptr);
        const auto action = timer ? ShowCaptureGuide(owner, keys, {error}, first) : GuideAction::Dismiss;
        KillTimer(owner, GuideProbe::timer);
        RemoveWindowSubclass(owner, GuideProbe::OwnerProc, 1);
        if (probe.failure) std::rethrow_exception(probe.failure);
        Check(probe.clicked && action == expected, "截图指南未显示或返回了错误的用户动作");
        SaveEvidence(file, probe.picture);
    };
    Check(!ShouldShowGuide(true) && ShouldShowGuide(false), "登录自启动弹出或消耗了首次手动引导");
    open(ShortcutError::Occupied, false, 1102, GuideAction::Settings, L"08-截图键占用-打开设置.png");
    Check(ShouldShowGuide(false), "单独的热键冲突提示误写了已看标记");
    open(ShortcutError::None, true, 1101, GuideAction::Capture, L"08-首次截图指南.png");
    Check(!ShouldShowGuide(false) && !ShouldShowGuide(true), "已看过的首次引导仍会重复出现");
    open(ShortcutError::Registration, false, IDCANCEL, GuideAction::Dismiss, L"08-截图键注册失败.png");
    keys[ShortcutIndex(Shortcut::Capture)] = {};
    keys[ShortcutIndex(Shortcut::Copy)] = {};
    open(ShortcutError::None, false, IDCANCEL, GuideAction::Dismiss, L"08-截图与复制键已清空.png");
    keys[ShortcutIndex(Shortcut::Capture)] = {0, 'A'};
    open(ShortcutError::None, false, 1102, GuideAction::Settings, L"08-输入单键风险提醒.png");
}

// 通过真实资源对话框验证 DPI 变化、滚动和焦点跟随。传入的建议矩形始终位于测试
// 桌面的工作区内，只缩小对话框可用区域，不修改系统缩放、显示器分辨率或任务栏。
struct SettingsProbe {
    static constexpr UINT_PTR timer = 0x5354;
    bool visited = false;
    std::exception_ptr failure;

    static void Inspect(HWND dialog, RECT work, UINT dpi, LONG height) {
        work.right = std::min(work.right, work.left + 1366);
        work.bottom = std::min(work.bottom, work.top + height);
        const auto item = [dialog](int id) { return GetDlgItem(dialog, id); };
        const auto bounds = [&](int id) {
            RECT rect{};
            Check(IsWindowVisible(item(id)) && GetWindowRect(item(id), &rect) && !IsRectEmpty(&rect),
                  "设置控件缺失或不可见");
            MapWindowPoints(nullptr, dialog, reinterpret_cast<POINT*>(&rect), 2);
            return rect;
        };
        SendMessageW(dialog, WM_NEXTDLGCTL, reinterpret_cast<WPARAM>(item(IDC_STARTUP_ENABLE)), TRUE);
        SendMessageW(dialog, WM_DPICHANGED, MAKELONG(dpi, dpi), reinterpret_cast<LPARAM>(&work));
        SendMessageW(dialog, WM_VSCROLL, SB_TOP, 0);
        RECT window{}, client{};
        Check(GetWindowRect(dialog, &window) && GetClientRect(dialog, &client) &&
              window.left >= work.left && window.top >= work.top &&
              window.right <= work.right && window.bottom <= work.bottom,
              "设置对话框超出模拟工作区");
        const RECT save = bounds(IDOK), cancel = bounds(IDCANCEL), status = bounds(IDC_SHORTCUT_STATUS);
        const auto fixed = [&] {
            const RECT currentSave = bounds(IDOK), currentCancel = bounds(IDCANCEL), currentStatus = bounds(IDC_SHORTCUT_STATUS);
            Check(EqualRect(&save, &currentSave) && EqualRect(&cancel, &currentCancel) &&
                  EqualRect(&status, &currentStatus) && status.top > 0 &&
                  save.left >= 0 && status.bottom <= save.top && save.right <= cancel.left &&
                  cancel.right <= client.right && cancel.bottom <= client.bottom && save.bottom <= client.bottom &&
                  IsWindowEnabled(item(IDOK)) && IsWindowEnabled(item(IDCANCEL)), "保存、取消或状态栏被滚走或遮住");
        };
        fixed();
        const RECT start = bounds(IDC_STARTUP_ENABLE);
        Check(start.top >= 0 && start.bottom <= status.top && GetScrollPos(dialog, SB_VERT) == 0,
              "设置页首项不可见");
        const auto name = L"09-设置-" + std::to_wstring(dpi) + L"DPI-";
        SaveEvidence((name + L"顶部.png").c_str(), PrintClient(dialog, false, status.top));
        UINT lines = 3;
        SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
        SendMessageW(dialog, WM_MOUSEWHEEL, MAKEWPARAM(0, -WHEEL_DELTA), MAKELPARAM(work.left + 20, work.top + 70));
        if (lines)
            Check(GetScrollPos(dialog, SB_VERT) > 0 && bounds(IDC_STARTUP_ENABLE).top < start.top, "设置滚轮未移动内容");
        else
            Check(GetScrollPos(dialog, SB_VERT) == 0, "系统已禁用滚轮，设置页仍在滚动");
        fixed();
        SendMessageW(dialog, WM_VSCROLL, SB_TOP, 0);
        Check(bounds(IDC_STARTUP_ENABLE).top == start.top, "滚动后不能回到开头");

        // 交给原生对话框管理器逐次选择下一项，与 Tab 同序。末行在滚动前位于视口外，
        // 获得焦点后应完整地落在状态栏之上，且清除按钮也必须能通过键盘继续访问。
        const int last = static_cast<int>(ShortcutIndex(Shortcut::LongCapture));
        const HWND target = item(IDC_SHORTCUT_FIRST + last);
        for (unsigned step = 0; GetFocus() != target && step < 32; ++step)
            SendMessageW(dialog, WM_NEXTDLGCTL, FALSE, FALSE);
        const RECT row = bounds(IDC_SHORTCUT_FIRST + last);
        const UniqueHandle<HRGN, DeleteObject> region(CreateRectRgn(0, 0, 0, 0));
        Check(GetFocus() == target && GetScrollPos(dialog, SB_VERT) > 0 && row.top >= 0 && row.bottom <= status.top,
              "Tab 导航未将末行快捷键滚入可见区");
        Check(region && GetWindowRgn(target, region.get()) != NULLREGION, "末行快捷键获得焦点后仍被完全裁掉");
        SendMessageW(dialog, WM_NEXTDLGCTL, FALSE, FALSE);
        const RECT clear = bounds(IDC_CLEAR_FIRST + last);
        Check(GetFocus() == item(IDC_CLEAR_FIRST + last) && clear.top >= 0 && clear.bottom <= status.top &&
              clear.right <= client.right && clear.left >= row.right, "末行清除按钮无法访问或显示不完整");
        fixed();
        SaveEvidence((name + L"Tab至末行.png").c_str(), PrintClient(dialog, false, status.top));
    }

    static LRESULT CALLBACK OwnerProc(HWND owner, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) noexcept {
        if (msg != WM_TIMER || wp != timer) return DefSubclassProc(owner, msg, wp, lp);
        const HWND dialog = FindWindowW(L"#32770", L"Picolet 设置");
        if (!dialog || !IsWindowVisible(dialog) || GetWindowThreadProcessId(dialog, nullptr) != GetCurrentThreadId())
            return 0;
        KillTimer(owner, timer);
        auto& self = *reinterpret_cast<SettingsProbe*>(data);
        try {
            MONITORINFO monitor{};
            monitor.cbSize = sizeof(monitor);
            Check(GetMonitorInfoW(MonitorFromWindow(dialog, MONITOR_DEFAULTTONEAREST), &monitor) != FALSE,
                  "无法读取设置窗口工作区");
            // Hotkeys 不调用 Start。只在对话框内恢复默认草稿，以便检查已启用的清除按钮。
            SendDlgItemMessageW(dialog, IDC_SHORTCUT_RESTORE, BM_CLICK, 0, 0);
            Inspect(dialog, monitor.rcWork, 96, 550);
            Inspect(dialog, monitor.rcWork, 120, 680);
            Inspect(dialog, monitor.rcWork, 144, 728);
            Inspect(dialog, monitor.rcWork, 192, 728);
            self.visited = true;
        } catch (...) {
            self.failure = std::current_exception();
        }
        PostMessageW(dialog, WM_COMMAND, IDCANCEL, reinterpret_cast<LPARAM>(GetDlgItem(dialog, IDCANCEL)));
        return 0;
    }
};

void TestSettingsLayout(HINSTANCE instance, HWND owner) {
    SettingsProbe probe;
    Hotkeys hotkeys;
    Check(SetWindowSubclass(owner, SettingsProbe::OwnerProc, 1, reinterpret_cast<DWORD_PTR>(&probe)) != FALSE,
          "无法监测设置对话框");
    const auto timer = SetTimer(owner, SettingsProbe::timer, 100, nullptr);
    const auto result = timer ? ShowSettingsDialog(instance, owner, hotkeys) : -1;
    KillTimer(owner, SettingsProbe::timer);
    RemoveWindowSubclass(owner, SettingsProbe::OwnerProc, 1);
    if (probe.failure) std::rethrow_exception(probe.failure);
    Check(probe.visited && result == IDCANCEL && !hotkeys.enabled() && hotkeys.bindings() == ShortcutBindings{},
          "未打开设置窗口或取消后仍应用了快捷键草稿");
}

// 使用原生设置窗口的“查看路径”按钮进入第二层模态对话框。两层分别用本线程的窗口计时器
// 驱动，不启动外部进程，不访问用户的启动项，也不发送真实按键或复制到系统剪贴板。
struct StartupPathProbe {
    static constexpr UINT_PTR settingsTimer = 0x5351, detailTimer = 0x5352;
    std::wstring current, previous;
    bool missing = false, inspected = false;
    std::exception_ptr failure;

    // 限制客户区所在的可用矩形来模拟小屏；实际物理位置始终在测试窗口所在显示器内。
    static void Resize(HWND dialog, UINT dpi, LONG width, LONG height) {
        MONITORINFO monitor{};
        monitor.cbSize = sizeof(monitor);
        Check(GetMonitorInfoW(MonitorFromWindow(dialog, MONITOR_DEFAULTTONEAREST), &monitor) != FALSE,
              "无法读取启动路径测试的工作区");
        auto work = monitor.rcWork;
        work.right = std::min(work.right, work.left + width);
        work.bottom = std::min(work.bottom, work.top + height);
        SendMessageW(dialog, WM_DPICHANGED, MAKELONG(dpi, dpi), reinterpret_cast<LPARAM>(&work));
        RECT bounds{};
        Check(GetWindowRect(dialog, &bounds) && bounds.left >= work.left && bounds.top >= work.top &&
              bounds.right <= work.right && bounds.bottom <= work.bottom, "启动路径窗口越出小屏可用区域");
    }

    static RECT Bounds(HWND dialog, int id) {
        const HWND child = GetDlgItem(dialog, id);
        RECT rect{}, client{}, clipped{};
        Check(IsWindowVisible(child) && GetWindowRect(child, &rect) && GetClientRect(dialog, &client),
              "启动路径界面缺少控件");
        MapWindowPoints(nullptr, dialog, reinterpret_cast<POINT*>(&rect), 2);
        Check(IntersectRect(&clipped, &client, &rect) && EqualRect(&clipped, &rect),
              "启动路径控件被窗口边缘裁掉");
        return rect;
    }

    void InspectSettings(HWND dialog) const {
        const HWND paths = GetDlgItem(dialog, IDC_STARTUP_PATHS);
        const auto status = WindowText(GetDlgItem(dialog, IDC_STARTUP_STATUS));
        const auto* reason = previous.empty() ? L"命令异常" : missing ? L"旧路径已失效" : L"路径已变化";
        Check(IsDlgButtonChecked(dialog, IDC_STARTUP_ENABLE) == BST_CHECKED &&
              IsWindowEnabled(paths) && WindowText(paths).find(L"查看路径") != std::wstring::npos &&
              status.find(reason) != std::wstring::npos && status.find(L"保持勾选") != std::wstring::npos &&
              status.find(L"保存") != std::wstring::npos, "未解释旧登记状态或如何改用当前程序");
        const auto inspect = [&](UINT dpi, LONG width, LONG height, const wchar_t* file) {
            Resize(dialog, dpi, width, height);
            SendMessageW(dialog, WM_NEXTDLGCTL, reinterpret_cast<WPARAM>(paths), TRUE);
            const auto hint = Bounds(dialog, IDC_STARTUP_STATUS), view = Bounds(dialog, IDC_STARTUP_PATHS);
            const auto footer = Bounds(dialog, IDC_SHORTCUT_STATUS);
            Check(GetFocus() == paths && hint.right <= view.left && std::max(hint.bottom, view.bottom) <= footer.top,
                  "路径提示遮住查看按钮、落入固定底栏或键盘无法访问");
            SaveEvidence(file, PrintClient(dialog, false, footer.top));
        };
        if (previous.empty()) inspect(144, 1366, 728, L"20-异常登记提示.png");
        else {
            inspect(96, 1024, 600, L"20-启动路径变化.png");
            inspect(192, 640, 600, L"20-小屏启动路径变化.png");
        }
    }

    void InspectDetails(HWND dialog) const {
        const HWND oldPath = GetDlgItem(dialog, IDC_STARTUP_PREVIOUS);
        const HWND now = GetDlgItem(dialog, IDC_STARTUP_CURRENT);
        const auto inspect = [&](UINT dpi, LONG width, LONG height, const wchar_t* file) {
            Resize(dialog, dpi, width, height);
            const auto oldRect = Bounds(dialog, IDC_STARTUP_PREVIOUS), newRect = Bounds(dialog, IDC_STARTUP_CURRENT);
            const auto close = Bounds(dialog, IDOK);
            Check(oldRect.bottom <= newRect.top && newRect.bottom <= close.top &&
                  WindowText(oldPath) == (previous.empty() ? L"无法识别原登记路径" : previous) &&
                  WindowText(now) == current && WindowText(GetDlgItem(dialog, IDOK)) == L"关闭",
                  "原登记和当前路径混淆、被截断、夹带启动参数或关闭按钮被遮住");
            // 带标题栏的原生对话框在 WM_PRINT 合成子窗口时还会计入非客户区偏移，造成底部
            // “关闭”按钮的验收图被裁掉。详情页没有滚动分组，直接请求系统只输出客户区。
            SaveEvidence(file, PrintClient(dialog, true));
        };
        if (previous.empty()) inspect(144, 1366, 728, L"20-异常登记详情.png");
        else {
            inspect(96, 1024, 600, L"20-核对原路径和当前路径.png");
            inspect(192, 640, 600, L"20-小屏核对路径.png");
        }
        // 用 Ctrl+A 验证可选中完整原文。只读样式不应妨碍选取，不实际触发 Ctrl+C。
        for (const HWND field : {oldPath, now}) {
            const auto style = GetWindowLongPtrW(field, GWL_STYLE);
            Check((style & ES_READONLY) && (style & ES_MULTILINE) && IsWindowEnabled(field),
                  "路径不是可选取、能换行的只读字段");
            SendMessageW(dialog, WM_NEXTDLGCTL, reinterpret_cast<WPARAM>(field), TRUE);
            SendMessageW(field, EM_SETSEL, 0, 0);
            BYTE state[256]{};
            state[VK_CONTROL] = 0x80;
            Check(SetKeyboardState(state) != FALSE, "无法模拟路径全选组合键");
            SendMessageW(field, WM_KEYDOWN, 'A', 1);
            state[VK_CONTROL] = 0;
            SetKeyboardState(state);
            DWORD from{}, to{};
            SendMessageW(field, EM_GETSEL, reinterpret_cast<WPARAM>(&from), reinterpret_cast<LPARAM>(&to));
            Check(GetFocus() == field && !from && to == static_cast<DWORD>(GetWindowTextLengthW(field)),
                  "Ctrl+A 未选中完整路径");
        }
    }

    static LRESULT CALLBACK Proc(HWND owner, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) noexcept {
        if (msg != WM_TIMER || (wp != settingsTimer && wp != detailTimer)) return DefSubclassProc(owner, msg, wp, lp);
        const bool detail = wp == detailTimer;
        const HWND dialog = FindWindowW(L"#32770", detail ? L"自启动路径" : L"Picolet 设置");
        if (!dialog || !IsWindowVisible(dialog) || GetWindowThreadProcessId(dialog, nullptr) != GetCurrentThreadId())
            return 0;
        KillTimer(owner, wp);
        auto& self = *reinterpret_cast<StartupPathProbe*>(data);
        try {
            if (detail) {
                self.InspectDetails(dialog);
                self.inspected = true;
            } else {
                self.InspectSettings(dialog);
                Check(SetTimer(owner, detailTimer, 40, nullptr) != 0, "无法监测自启动路径详情");
                SendDlgItemMessageW(dialog, IDC_STARTUP_PATHS, BM_CLICK, 0, 0);
                KillTimer(owner, detailTimer);
                if (self.failure) std::rethrow_exception(self.failure);
                Check(self.inspected && IsWindowEnabled(dialog), "关闭路径详情后没有回到原设置窗口");
            }
        } catch (...) { self.failure = std::current_exception(); }
        const int button = detail ? IDOK : IDCANCEL;
        PostMessageW(dialog, WM_COMMAND, button, reinterpret_cast<LPARAM>(GetDlgItem(dialog, button)));
        return 0;
    }
};

// HKCU 已在进程入口重定向到独占的临时键。这里再指定测试专用子键，连默认 Run 子键也不用。
// 旧地址位于本次测试临时目录的不存在的子目录中，中文和空格都必须保留，不创建伪程序。
void TestStartupPaths(HINSTANCE instance, HWND owner, const fs::path& temporary) {
    const StartupRegistration registration(HKEY_CURRENT_USER, L"Software\\路径核对测试\\Run");
    for (const bool malformed : {false, true}) {
        StartupPathProbe probe;
        Check(CurrentExecutablePath(probe.current) == S_OK, "无法读取当前启动路径");
        if (malformed) {
            Check(registration.Restore({true, REG_BINARY, {0x10, 0x00, 0x7f}}) == S_OK, "无法模拟异常登记");
        } else {
            probe.previous = (temporary / L"旧安装位置 2025" / L"Picolet.exe").wstring();
            Check(registration.SetEnabled(true, probe.previous) == S_OK, "无法模拟已移动的程序路径");
        }
        StartupValue before, after;
        StartupLocation location;
        Check(registration.Read(before) == S_OK && before.present &&
              InspectStartup(before, probe.current, location) == S_OK && location.changed &&
              location.previous == probe.previous, "无法读取隔离的旧登记");
        probe.missing = location.missing;
        Hotkeys hotkeys;
        Check(SetWindowSubclass(owner, StartupPathProbe::Proc, 1, reinterpret_cast<DWORD_PTR>(&probe)) != FALSE,
              "无法监测启动路径设置窗口");
        const auto timer = SetTimer(owner, StartupPathProbe::settingsTimer, 40, nullptr);
        const auto result = timer ? ShowSettingsDialog(instance, owner, hotkeys, registration) : -1;
        KillTimer(owner, StartupPathProbe::settingsTimer);
        RemoveWindowSubclass(owner, StartupPathProbe::Proc, 1);
        if (probe.failure) std::rethrow_exception(probe.failure);
        Check(result == IDCANCEL && probe.inspected && registration.Read(after) == S_OK && before == after &&
              !hotkeys.enabled(), "查看路径或取消设置改写了原登记或启用了全局快捷键");
    }
}

}  // namespace

namespace picolet {

// 只创建生产长截图面板，跳过 Open 中的系统输入钩子、定时器、原窗口取帧和滚动。
// 向面板注入确认过的固定缩略图，按钮仍走实际的 WM_COMMAND 分发和完成请求。
struct LongCaptureTestAccess {
    static CapturePipelineSnapshot Sample() {
        CapturePipelineSnapshot sample;
        sample.width = 960;
        sample.height = 1600;
        sample.viewport = {0, 960, 960, 1600};
        auto image = std::make_shared<Image>();
        Check(image->Resize(192, 320) == S_OK, "创建长截图模拟预览失败");
        // 用重复间隔的图片区和短行模拟列表，末段定位框压在同一份缩略图上便于前后比较。
        for (int y = 0; y < image->height(); ++y) {
            for (int x = 0; x < image->width(); ++x) {
                const int line = y % 40;
                auto color = 0xfff7f9fbu;
                if (line >= 6 && line < 34 && x >= 8 && x < 42)
                    color = (y / 40) % 2 ? 0xff87b6b0u : 0xff83a2c7u;
                if (x >= 50 && x < 181 && (line == 19 || line == 25)) color = 0xffbecbd5u;
                if (x >= 50 && x < 123 && line >= 8 && line < 12) color = 0xff526777u;
                image->pixels()[static_cast<std::size_t>(y * image->width() + x)] = color;
            }
        }
        sample.preview = std::move(image);
        return sample;
    }

    // 从已在自动滚动的状态开始，只验证暂停流程。target_ 始终为空，不安装输入钩子，
    // 不调用真实的开始操作，也不读取或改动输入桌面的指针位置。
    static void TestPause(LongCaptureSession& session) {
        constexpr UINT pause = WM_APP + 21;
        const HWND window = session.window();
        const auto buttonHas = [&](const wchar_t* text) {
            return WindowText(session.autoButton_).find(text) != std::wstring::npos;
        };
        const auto paused = [&] {
            return !session.automatic_ && !session.pendingAuto_ && !session.pending_ && !session.finishing_;
        };
        const auto hint = [&] { return std::wstring_view(session.status_).find(L"空格") != std::wstring_view::npos; };
        session.area_ = {280, 12, 920, 492};
        session.automatic_ = session.pendingAuto_ = true;
        MSLLHOOKSTRUCT move{};
        move.pt = {400, 200};
        MSG message{};
        Check(!session.FilterMouse(WM_MOUSEMOVE, move, nullptr, 0) &&
              !PeekMessageW(&message, window, pause, pause, PM_REMOVE), "选区内部移动误暂停了自动滚动");
        move.pt = {120, 200};
        Check(!session.FilterMouse(WM_MOUSEMOVE, move, nullptr, 0) &&
              PeekMessageW(&message, window, pause, pause, PM_REMOVE), "移出选区未投递暂停消息");
        DispatchMessageW(&message);
        Check(paused() && buttonHas(L"保持暂停") && hint(), "移向按钮后没有先暂停或缺少空格恢复提示");
        SaveEvidence(L"11-长截图-移出保持暂停.png", PrintClient(window));
        // 用户向暂停按钮移动的过程中已经暂停。第一次单击应只确认暂停，不能把指针拉回选区。
        const auto lastAuto = session.lastAuto_;
        SendMessageW(session.autoButton_, BM_CLICK, 0, 0);
        Check(paused() && session.lastAuto_ == lastAuto && buttonHas(L"继续滚动") && hint(),
              "首次单击错误地重启自动滚动，或未说明空格恢复方式");
        SaveEvidence(L"11-长截图-确认暂停.png", PrintClient(window));

        // 手动滚动解除上次的暂停提示。模拟下一轮自动滚动时，上轮积压的移出消息应被忽略。
        session.HandleManualWheel(-WHEEL_DELTA);
        ++session.autoGeneration_;
        session.automatic_ = session.pendingAuto_ = true;
        DispatchMessageW(&message);
        Check(session.automatic_ && session.pendingAuto_, "前一轮指针移出消息错误地暂停了新一轮自动滚动");

        // 再模拟一次运行中按住空格的操作。只派发第一次按下所产生的消息，
        // 重复按下即使误投递也不能执行，否则会真的走到重新启动分支。
        const auto takePause = [&](MSG& event) {
            return PeekMessageW(&event, window, pause, pause, PM_REMOVE) ||
                   PeekMessageW(&event, window, WM_COMMAND, WM_COMMAND, PM_REMOVE);
        };
        Check(session.FilterKey(WM_KEYDOWN, {0, VK_SPACE}, true) &&
              session.FilterKey(WM_KEYDOWN, {0, VK_SPACE}, true) && takePause(message) &&
              (message.message == pause || LOWORD(message.wParam) == GetDlgCtrlID(session.autoButton_)),
              "空格按下未被拦截或未发送暂停操作");
        DispatchMessageW(&message);
        Check(paused() && session.FilterKey(WM_KEYUP, {0, VK_SPACE}, true) && !session.held_[VK_SPACE] &&
              !takePause(message) && buttonHas(L"继续滚动") && hint(), "按住空格重复触发，或抬起后未正确显示暂停状态");

        // 空格已绑定为取消时，继续提示空格恢复会导致用户丢失长图。
        session.cancelKey_ = {0, VK_SPACE};
        session.automatic_ = true;
        session.FilterMouse(WM_MOUSEMOVE, move, nullptr, 0);
        Check(PeekMessageW(&message, window, pause, pause, PM_REMOVE) != FALSE, "自定义取消键后移出选区未暂停");
        DispatchMessageW(&message);
        Check(paused() && buttonHas(L"保持暂停") && !hint() && !buttonHas(L"空格"), "空格用作取消时仍提示空格恢复");
    }

    static void Test(HINSTANCE instance, HWND owner) {
        constexpr int automatic = 6003, finish = 6004, cancel = 6005, keep = 6006, resume = 6007;
        const auto original = Sample();
        const auto open = [&](LongCaptureSession& panel) {
            panel.owner_ = owner;
            Check(SUCCEEDED(panel.CreatePanel(instance, {12, 12, 250, 602})), "无法创建长截图审阅面板");
            ShowWindow(panel.window(), SW_SHOWNOACTIVATE);
            panel.ReviewSnapshot(original);
        };
        {
            LongCaptureSession running;
            open(running);
            TestPause(running);
        }
        const auto checkWarning = [&](LongCaptureSession& panel, bool recoverable, const wchar_t* file) {
            const HWND window = panel.window();
            const auto button = [window](int id) { return GetDlgItem(window, id); };
            Check(WindowText(button(keep)) == L"仅保留已截部分" && IsWindowEnabled(button(keep)) &&
                  WindowText(button(cancel)) == L"取消" && !IsWindowVisible(button(finish)) &&
                  !IsWindowVisible(button(automatic)), "未截全时仍允许普通完成或没有明确的保留选项");
            Check(recoverable ? WindowText(button(resume)) == L"继续补截" && IsWindowEnabled(button(resume))
                              : !IsWindowVisible(button(resume)), "继续补截入口与实际可恢复状态不符");
            Check(panel.snapshot_.preview == original.preview && panel.snapshot_.height == original.height,
                  "缺口出现后改变了已确认的缩略图或长度");
            const auto picture = PrintClient(window);
            SaveEvidence(file, picture);
            const auto position = panel.PreviewPosition(panel.snapshot_);
            const auto marker = static_cast<std::size_t>(position.top) * picture.width() +
                                (position.left + position.right) / 2;
            Check(WindowText(window).find(L"未截全") != std::wstring::npos && marker < picture.pixels().size() &&
                  picture.pixels()[marker] == 0xffe45b04u, "未截全时未突出标记最后确认的视口");
            // 调用与键盘钩子相同的过滤入口，不向系统发送按键。按下、抬起必须成对吞掉，
            // 且不得留下完成消息。再检查缺口出现前排队的旧命令也无法提交部分结果。
            constexpr UINT panelControl = WM_APP + 22;
            MSG message{};
            Check(panel.FilterKey(WM_KEYDOWN, {0, VK_RETURN}, true) &&
                  panel.FilterKey(WM_KEYUP, {0, VK_RETURN}, true) &&
                  !PeekMessageW(&message, window, panelControl, panelControl, PM_REMOVE),
                  "缺口审阅时回车被传给原窗口或投递了完成命令");
            panel.PostAction(ScrollAction::Finish);
            SendMessageW(window, WM_COMMAND, finish, 0);
            Check(!panel.finishing_ && !panel.pending_ && !panel.partial(), "未确认便结束或输出了不完整长图");
        };
        LongCaptureSession session;
        open(session);
        auto next = original;
        next.tracking = ScrollTrackingState::Recovering;
        next.stitchStatus = StitchStatus::Unmatched;
        next.failure = StitchFailure::NoOverlap;
        session.ReviewSnapshot(next);
        Check(std::wstring_view(session.status_).find(L"恢复定位") != std::wstring_view::npos, "未提示正在恢复定位");
        checkWarning(session, true, L"10-长截图-尝试恢复.png");
        next.tracking = ScrollTrackingState::Gap;
        session.ReviewSnapshot(next);
        const std::wstring_view warning(session.status_);
        Check(warning.find(L"缺口") != std::wstring_view::npos && warning.find(L"反向") != std::wstring_view::npos,
              "缺口没有解释风险和补截方向");
        checkWarning(session, true, L"10-长截图-缺口.png");
        SendDlgItemMessageW(session.window(), resume, BM_CLICK, 0, 0);
        Check(!session.pending_ && !session.finishing_ && !session.partial() &&
              std::wstring_view(session.status_).find(L"缓慢反向") != std::wstring_view::npos,
              "继续补截提前结束会话或没有说明滚回方向");
        SaveEvidence(L"10-长截图-继续补截.png", PrintClient(session.window()));
        session.ReviewSnapshot(original);
        Check(WindowText(GetDlgItem(session.window(), finish)) == L"完成" &&
              !IsWindowVisible(GetDlgItem(session.window(), keep)) && !IsWindowVisible(GetDlgItem(session.window(), resume)),
              "重新接上原图后没有恢复正常完成操作");
        SaveEvidence(L"10-长截图-恢复拼接.png", PrintClient(session.window()));

        // 正常按完成后，最后一次取帧仍可能暴露缺口。先退回审阅，再由用户明确接受已有部分。
        SendDlgItemMessageW(session.window(), finish, BM_CLICK, 0, 0);
        Check(session.finishing_ && !session.partial(), "正常完成未等待尾帧确认");
        next.finishNeedsReview = true;
        session.ReviewSnapshot(next);
        checkWarning(session, true, L"10-长截图-尾帧缺口.png");
        SendDlgItemMessageW(session.window(), keep, BM_CLICK, 0, 0);
        Check(session.finishing_ && session.partial(), "明确选择保留已截部分后没有发出部分完成请求");
        next.finishNeedsReview = false;
        next.finished = true;
        session.ReviewSnapshot(next);
        MSG command{};
        Check(session.partial() && PeekMessageW(&command, owner, kScrollAction, kScrollAction, PM_REMOVE) &&
              command.wParam == static_cast<WPARAM>(ScrollAction::Finish) &&
              command.lParam == reinterpret_cast<LPARAM>(session.window()), "部分完成后未正确通知编辑入口");
        session.Close();

        // 无法继续采样的状态使用各自独立的会话，避免前一条错误留下的停止标记掩盖后续错误。
        const auto checkStopped = [&](const CapturePipelineSnapshot& failed, const wchar_t* file) {
            LongCaptureSession stopped;
            open(stopped);
            stopped.ReviewSnapshot(failed);
            checkWarning(stopped, false, file);
        };
        auto failed = original;
        failed.tracking = ScrollTrackingState::Limit;
        checkStopped(failed, L"10-长截图-长度上限.png");
        failed = original;
        failed.source = CaptureSourceState::Blocked;
        checkStopped(failed, L"10-长截图-原窗口改变.png");
        failed = original;
        failed.error = E_OUTOFMEMORY;
        checkStopped(failed, L"10-长截图-采集错误.png");
    }
};
}  // namespace picolet

namespace {
// 在实际 WIC 编码线程写到四分之一时暂时等待。UI 线程必须仍能分派定时器和取消动作，
// 否则超时结束且断言失败。测试由事件控制快慢，不要求特定磁盘吞吐量或假定编码耗时。
struct ExportProbe {
    enum class Action { Cancel, Close, EndSession };
    static constexpr UINT_PTR timer = 0x504e;
    Action action{};
    KernelHandle resume{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    std::atomic<ULONGLONG> paused{0};
    DWORD worker = 0;
    bool acted = false;
    Image evidence;
    std::exception_ptr failure;

    static bool Progress(void* data, UINT rows, bool) noexcept {
        auto& self = *static_cast<ExportProbe*>(data);
        if (rows < 1024 || self.paused) return true;
        self.worker = GetCurrentThreadId();
        self.paused = GetTickCount64();
        return WaitForSingleObject(self.resume.get(), 5000) == WAIT_OBJECT_0;
    }

    static LRESULT CALLBACK OwnerProc(HWND owner, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) noexcept {
        if (msg != WM_TIMER || wp != timer) return DefSubclassProc(owner, msg, wp, lp);
        auto& self = *reinterpret_cast<ExportProbe*>(data);
        const auto paused = self.paused.load();
        if (!paused || self.acted || GetTickCount64() - paused < 350) return 0;
        const HWND dialog = FindWindowW(L"#32770", L"Picolet · 保存 PNG");
        if (!dialog || !IsWindowVisible(dialog) || GetWindowThreadProcessId(dialog, nullptr) != GetCurrentThreadId())
            return 0;
        self.acted = true;
        try {
            Check(self.worker != GetCurrentThreadId(), "PNG 编码阻塞了界面线程");
            if (self.action == Action::Cancel) {
                self.evidence = PrintClient(dialog, true);
                SendMessageW(dialog, TDM_CLICK_BUTTON, IDCANCEL, 0);
            } else if (self.action == Action::Close) SendMessageW(dialog, WM_CLOSE, 0, 0);
            else CancelPngExport();  // 复用应用处理锁屏和注销的取消入口，不改变桌面会话。
        } catch (...) {
            self.failure = std::current_exception();
            CancelPngExport();
        }
        SetEvent(self.resume.get());
        return 0;
    }
};

void TestPngProgress(HWND owner, const fs::path& temporary) {
    const auto directory = temporary / L"进度";
    Check(fs::create_directory(directory), "无法创建导出测试目录");
    const auto target = directory / L"已有图片.png";
    const auto initial = MakeFrame({0, 0, 12, 8}, 0xffcc2233u);
    Check(SavePngFile(target.c_str(), initial.image, false) == S_OK, "无法准备待覆盖文件");
    const auto read = [&] { return sample::Read(target); };
    const auto original = read();
    const auto unchanged = [&] {
        Check(!original.empty() && read() == original, "取消或拒绝覆盖后原文件被改写");
        for (const auto& file : fs::directory_iterator(directory))
            Check(file.path() == target, "目录内残留编码临时文件");
    };
    auto source = MakeFrame({0, 0, 512, 4096}, 0xff000000u);
    for (std::size_t i = 0; i < source.image.pixels().size(); ++i)
        source.image.pixels()[i] |= static_cast<std::uint32_t>(i);
    for (const auto action : {ExportProbe::Action::Cancel, ExportProbe::Action::Close, ExportProbe::Action::EndSession}) {
        ExportProbe probe;
        probe.action = action;
        Check(probe.resume && SetWindowSubclass(owner, ExportProbe::OwnerProc, 1, reinterpret_cast<DWORD_PTR>(&probe)),
              "无法安装进度观察器");
        const auto timer = SetTimer(owner, ExportProbe::timer, 30, nullptr);
        bool copied = false;
        const auto result = timer ? detail::RunSaveAndCopy(source.image, [&](const Image& image) noexcept {
            return detail::SavePngWithProgress(owner, target.c_str(), image, true, {&probe, ExportProbe::Progress});
        }, [&](const Image&) noexcept { copied = true; return S_OK; }) : E_FAIL;
        KillTimer(owner, ExportProbe::timer);
        RemoveWindowSubclass(owner, ExportProbe::OwnerProc, 1);
        if (probe.failure) std::rethrow_exception(probe.failure);
        Check(probe.acted && result == S_FALSE && !copied, "取消、关窗或锁屏后仍保存或复制");
        unchanged();
        if (!probe.evidence.empty()) SaveEvidence(L"13-长图-后台保存进度.png", probe.evidence);
    }
    // 最后一批已经写入并关闭编码流，此时撤销提交也必须安全。随后拒绝未授权的覆盖，再成功重试。
    bool reached = false;
    const auto cancelCommit = [](void* context, UINT, bool committing) noexcept {
        if (committing) *static_cast<bool*>(context) = true;
        return !committing;
    };
    Check(SavePngFile(target.c_str(), source.image, true, {&reached, cancelCommit}) == S_FALSE && reached,
          "文件提交前取消未生效");
    unchanged();
    Check(FAILED(detail::SavePngWithProgress(owner, target.c_str(), source.image, false)), "未经授权覆盖了目标文件");
    unchanged();
    Check(detail::SavePngWithProgress(owner, target.c_str(), source.image, true) == S_OK, "后台保存重试失败");
    {
        Gdiplus::Bitmap decoded(target.c_str());
        Gdiplus::BitmapData data{};
        const Gdiplus::Rect area(0, 0, source.image.width(), source.image.height());
        Check(decoded.GetWidth() == static_cast<UINT>(area.Width) && decoded.GetHeight() == static_cast<UINT>(area.Height) &&
              decoded.LockBits(&area, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &data) == Gdiplus::Ok,
              "导出图片尺寸错误或无法解码");
        bool same = true;
        for (int y = 0; y < area.Height; ++y) {
            const auto* row = static_cast<const BYTE*>(data.Scan0) + static_cast<std::ptrdiff_t>(y) * data.Stride;
            const auto* pixels = reinterpret_cast<const std::uint32_t*>(row);
            same = same && std::equal(pixels, pixels + area.Width, source.image.pixels().data() + y * area.Width);
        }
        decoded.UnlockBits(&data);
        Check(same, "后台分批编码后的像素与原图不同");
    }
    Check(fs::remove(target) && fs::remove(directory), "成功保存后有临时文件残留");
}

// 不打开系统目录选择器。直接驱动生产分段对话框，分割线按概览中实际显示的像素高度换算。
// 纯色图片消除自动避开文字的影响，便于把鼠标落点、行号输入和最终返回的切点逐一对照。
struct SplitProbe {
    static constexpr UINT_PTR timer = 0x5350;
    bool accept = false, visited = false;
    int moved = 0;
    std::exception_ptr failure;

    void Inspect(HWND dialog) {
        const auto number = [&](int id) {
            BOOL valid = FALSE;
            const auto value = GetDlgItemInt(dialog, id, &valid, FALSE);
            Check(valid != FALSE, "分段参数不是有效的整数");
            return static_cast<int>(value);
        };
        const auto click = [&](int id) {
            const HWND button = GetDlgItem(dialog, id);
            Check(IsWindowVisible(button) && IsWindowEnabled(button), "分段操作不可用");
            SendMessageW(button, BM_CLICK, 0, 0);
        };
        Check(number(IDC_SPLIT_HEIGHT) == 1600 && !number(IDC_SPLIT_OVERLAP) && number(IDC_SPLIT_ROW) == 1600 &&
              IsDlgButtonChecked(dialog, IDC_SPLIT_AVOID) == BST_CHECKED, "分段窗口初始高度、重叠或避让状态错误");
        if (!accept) SaveEvidence(L"22-分段-初始建议.png", PrintClient(dialog, true));
        Check(SetDlgItemInt(dialog, IDC_SPLIT_HEIGHT, 1200, FALSE) != FALSE, "不能修改目标分段高度");
        click(IDC_SPLIT_RESET);
        Check(number(IDC_SPLIT_ROW) == 1200 && !IsWindowEnabled(GetDlgItem(dialog, IDC_SPLIT_PREVIOUS)) &&
              WindowText(GetDlgItem(dialog, IDC_SPLIT_STATUS)).find(L"4 张") != std::wstring::npos,
              "重新计算没有按 1200 行生成四段");
        const HWND preview = GetDlgItem(dialog, IDC_SPLIT_PREVIEW);
        RECT area{};
        Check(GetClientRect(preview, &area) && area.bottom > 100, "无法读取分段预览范围");
        const LONG line = MulDiv(1200, area.bottom, 4800), destination = MulDiv(1440, area.bottom, 4800);
        // 仅选中拖柄不应把行号反算并取整，尤其是一个概览像素对应多行时。
        SendMessageW(preview, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(8, line + 1));
        SendMessageW(preview, WM_LBUTTONUP, 0, MAKELPARAM(8, line + 1));
        Check(number(IDC_SPLIT_ROW) == 1200, "单击手柄导致分割行跳动");
        const auto drag = [&](bool cancel) {
            const LONG x = cancel ? 8 : area.right / 2;
            SendMessageW(preview, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, line));
            Check(GetCapture() == preview, "拖动分割线未捕获鼠标");
            SendMessageW(preview, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(x, destination));
            Check(number(IDC_SPLIT_ROW) == 1200 + MulDiv(destination - line, 4800, area.bottom), "分割线没有换算成原图行号");
            if (cancel) SendMessageW(dialog, WM_COMMAND, IDCANCEL, 0);
            else SendMessageW(preview, WM_LBUTTONUP, 0, MAKELPARAM(x, destination));
            Check(IsWindowVisible(dialog) && GetCapture() != preview, "结束拖动时误关窗口或未释放捕获");
        };
        drag(true);
        Check(number(IDC_SPLIT_ROW) == 1200, "取消拖动后第一条分割线未恢复");
        drag(false);
        moved = number(IDC_SPLIT_ROW);
        SendMessageW(preview, WM_KEYDOWN, VK_DOWN, 0);
        Check(number(IDC_SPLIT_ROW) == moved + 1, "方向键未按原图像素微调分割线");
        SendMessageW(preview, WM_KEYDOWN, VK_UP, 0);
        Check(SetDlgItemInt(dialog, IDC_SPLIT_OVERLAP, 48, FALSE) != FALSE, "不能输入分段重叠行数");
        click(IDC_SPLIT_NEXT);
        Check(number(IDC_SPLIT_ROW) == 2400, "移动第一条分割线影响了下一条边界");
        click(IDC_SPLIT_PREVIOUS);
        Check(number(IDC_SPLIT_ROW) == moved &&
              WindowText(GetDlgItem(dialog, IDC_SPLIT_STATUS)).find(L"48 行") != std::wstring::npos,
              "修改重叠行数或切换分割线丢失了手工调整");
        if (accept) SaveEvidence(L"22-分段-手动调整与重叠.png", PrintClient(dialog, true));
        else {
            SetDlgItemInt(dialog, IDC_SPLIT_OVERLAP, 1200, FALSE);
            click(IDOK);
            Check(IsWindowVisible(dialog) && GetFocus() == GetDlgItem(dialog, IDC_SPLIT_OVERLAP),
                  "允许重叠行数达到分段高度或没有定位到错误输入框");
            SaveEvidence(L"22-分段-重叠超限提示.png", PrintClient(dialog, true));
        }
        visited = true;
        click(accept ? IDOK : IDCANCEL);
    }

    static LRESULT CALLBACK Proc(HWND owner, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) noexcept {
        if (msg != WM_TIMER || wp != timer) return DefSubclassProc(owner, msg, wp, lp);
        const HWND dialog = FindWindowW(L"#32770", L"分段导出");
        if (!dialog || !IsWindowVisible(dialog) || GetWindowThreadProcessId(dialog, nullptr) != GetCurrentThreadId())
            return 0;
        KillTimer(owner, timer);
        auto& self = *reinterpret_cast<SplitProbe*>(data);
        try { self.Inspect(dialog); }
        catch (...) { self.failure = std::current_exception(); }
        if (IsWindowVisible(dialog)) CancelSplitDialogs();
        return 0;
    }
};

// 仅在第一段已进入文件提交且第二段已写入部分像素后拒绝继续。
// 每段的 rows 从零重新累计，不能用导出总行数推测切换时点。
struct PartProgress {
    bool cancel = false, stopped = false;
    std::size_t commits = 0;
    static bool Observe(void* context, UINT rows, bool committing) noexcept {
        auto& self = *static_cast<PartProgress*>(context);
        if (committing) ++self.commits;
        else if (self.cancel && self.commits == 1 && rows >= 256 && rows < 900) self.stopped = true;
        return !self.stopped;
    }
};

// 从独立临时目录枚举全部产物，包括残留的非 PNG 文件。按文件名排序后逐行解码，
// 用原图上的半开区间核验重叠、切点和末行，不借用分段实现计算参考结果。
void TestPartFiles(HWND owner, const fs::path& temporary, const Image& image, const std::vector<int>& cuts, int overlap) {
    for (const bool cancel : {true, false}) {
        const auto directory = temporary / (cancel ? L"分段取消" : L"分段成功");
        Check(fs::create_directory(directory), "无法创建分段输出测试目录");
        PartProgress progress;
        progress.cancel = cancel;
        std::size_t completed = 0;
        const auto result = SavePartsWithProgress(owner, directory.c_str(), image, cuts, overlap, completed,
                                                  {&progress, PartProgress::Observe});
        const std::size_t expected = cancel ? 1 : cuts.size() + 1;
        Check(result == (cancel ? S_FALSE : S_OK) && completed == expected && progress.commits == expected &&
              progress.stopped == cancel, "分段保存返回状态或已完成数量不准确");
        std::vector<fs::path> files;
        for (const auto& entry : fs::directory_iterator(directory)) files.push_back(entry.path());
        std::ranges::sort(files);
        Check(files.size() == expected, "分段导出丢失了已完成的文件或残留临时文件");
        for (std::size_t i = 0; i < files.size(); ++i) {
            const auto suffix = L"_00" + std::to_wstring(i + 1) + L".png";
            Check(files[i].filename().wstring().ends_with(suffix), "分段文件名没有使用连续的顺序编号");
            const int top = i ? cuts[i - 1] - overlap : 0;
            const int bottom = i == cuts.size() ? image.height() : cuts[i];
            Gdiplus::Bitmap decoded(files[i].c_str());
            const Gdiplus::Rect area(0, 0, image.width(), bottom - top);
            Gdiplus::BitmapData data{};
            Check(decoded.GetWidth() == static_cast<UINT>(area.Width) && decoded.GetHeight() == static_cast<UINT>(area.Height) &&
                  decoded.LockBits(&area, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &data) == Gdiplus::Ok,
                  "分段 PNG 无法解码或导出尺寸错误");
            bool same = true;
            for (int y = 0; y < area.Height; ++y) {
                const auto* row = static_cast<const BYTE*>(data.Scan0) + static_cast<std::ptrdiff_t>(y) * data.Stride;
                const auto* pixels = reinterpret_cast<const std::uint32_t*>(row);
                same = same && std::equal(pixels, pixels + area.Width, image.pixels().data() + (top + y) * area.Width);
            }
            decoded.UnlockBits(&data);
            Check(same, "分段导出的重叠、切点或末行像素发生变化");
        }
        for (const auto& path : files) Check(fs::remove(path), "无法移除已验证的分段测试文件");
        Check(fs::remove(directory), "分段导出后测试目录未清空");
    }
}

void TestSplit(HINSTANCE instance, HWND owner, const fs::path& temporary) {
    auto frame = MakeFrame({0, 0, 900, 4800}, 0xffd8eaf3u);
    const std::vector<int> original{800, 2300};
    auto cuts = original;
    int overlap = 16;
    for (const bool accept : {false, true}) {
        SplitProbe probe;
        probe.accept = accept;
        Check(SetWindowSubclass(owner, SplitProbe::Proc, 1, reinterpret_cast<DWORD_PTR>(&probe)) &&
              SetTimer(owner, SplitProbe::timer, 40, nullptr), "无法监测分段导出窗口");
        const auto result = PlanSplit(instance, owner, frame.image, cuts, overlap);
        KillTimer(owner, SplitProbe::timer);
        RemoveWindowSubclass(owner, SplitProbe::Proc, 1);
        if (probe.failure) std::rethrow_exception(probe.failure);
        Check(probe.visited, "未显示分段导出窗口");
        if (!accept) Check(result == S_FALSE && cuts == original && overlap == 16, "取消分段后输出参数改变");
        else Check(result == S_OK && cuts == std::vector<int>{probe.moved, 2400, 3600} && overlap == 48,
                   "确认分段没有返回准确的内部切点和重叠行数");
    }
    // 分割线已经在均匀图像上确定。切换成逐像素不同的参考内容，保证错一行或一列也能被发现。
    for (std::size_t i = 0; i < frame.image.pixels().size(); ++i)
        frame.image.pixels()[i] = 0xff000000u | static_cast<std::uint32_t>(i);
    TestPartFiles(owner, temporary, frame.image, cuts, overlap);
}

// 定时器只查找本进程隔离线程上的真实窗口。倒计时走系统时钟，既不加速计时也不执行取帧。
// 快速保存设置仅操作已创建的临时目录，所有用户偏好均落入本进程重定向的 HKCU 子树。
struct CaptureOptionsProbe {
    enum class Scenario { Finish, Cancel, Escape, Interrupt, EditCancel, EditSave };
    static constexpr UINT_PTR timer = 0x434f;
    Scenario scenario = Scenario::Finish;
    bool visited = false, lastSecond = false;
    QuickSaveOptions original, changed;
    std::exception_ptr failure;

    bool Editing() const noexcept { return scenario == Scenario::EditCancel || scenario == Scenario::EditSave; }

    static void Click(HWND dialog, int id) {
        const HWND control = GetDlgItem(dialog, id);
        Check(IsWindowVisible(control) && IsWindowEnabled(control), "倒计时或快速保存操作不可用");
        SendMessageW(control, BM_CLICK, 0, 0);
    }

    void Countdown(HWND dialog) {
        const auto remaining = WindowText(GetDlgItem(dialog, IDC_CAPTURE_REMAINING));
        if (remaining.find(L"1 秒后截图") != std::wstring::npos) lastSecond = true;
        if (visited) return;
        visited = true;
        const bool finish = scenario == Scenario::Finish;
        Check((GetWindowLongPtrW(dialog, GWL_EXSTYLE) & WS_EX_NOACTIVATE) && GetActiveWindow() != dialog,
              "截图倒计时夺取了目标窗口焦点");
        Check(remaining.find(finish ? L"3 秒后截图" : L"5 秒后截图") != std::wstring::npos &&
              WindowText(GetDlgItem(dialog, IDCANCEL)).find(L"取消") != std::wstring::npos,
              "倒计时初始剩余时间或取消操作错误");
        if (finish) SaveEvidence(L"25-截图倒计时.png", PrintClient(dialog, true));
        else if (scenario == Scenario::Cancel) Click(dialog, IDCANCEL);
        else if (scenario == Scenario::Escape) SendMessageW(dialog, WM_KEYDOWN, VK_ESCAPE, 0);
        else CancelCaptureOptions();
    }

    // 先故意输入错误，再在同一对话框修正。保存前不应更改原配置或因为预览而创建文件。
    void Edit(HWND dialog) {
        const auto text = [&](int id) { return WindowText(GetDlgItem(dialog, id)); };
        const auto edit = [&](int id, const wchar_t* value) {
            Check(SetDlgItemTextW(dialog, id, value) != FALSE, "快速保存输入失败");
        };
        Check(text(IDC_QUICK_PATTERN) == original.pattern && text(IDC_QUICK_DIRECTORY) == original.directory &&
              IsWindowVisible(GetDlgItem(dialog, IDC_QUICK_BROWSE)), "快速保存未载入原设置或缺少选择目录操作");
        Click(dialog, IDC_QUICK_RESET);
        Check(text(IDC_QUICK_PATTERN) == QuickSaveOptions{}.pattern, "快速保存没有恢复默认模板");
        if (scenario == Scenario::EditCancel) {
            edit(IDC_QUICK_DIRECTORY, changed.directory.c_str());
            edit(IDC_QUICK_PATTERN, L"截图_{未知}");
            Click(dialog, IDOK);
            Check(IsWindowVisible(dialog) && text(IDC_QUICK_STATUS).find(L"模板") != std::wstring::npos,
                  "非法模板被接受或未明确提示原因");
            SaveEvidence(L"25-快速保存模板校验.png", PrintClient(dialog, true));
            edit(IDC_QUICK_PATTERN, changed.pattern.c_str());
            const auto missing = fs::path(changed.directory) / L"不存在的文件夹";
            edit(IDC_QUICK_DIRECTORY, missing.c_str());
            Click(dialog, IDOK);
            Check(IsWindowVisible(dialog) && text(IDC_QUICK_STATUS).find(L"文件夹") != std::wstring::npos &&
                  !fs::exists(missing), "无效目录未报错或被自动创建");
            SaveEvidence(L"25-快速保存目录校验.png", PrintClient(dialog, true));
        }
        edit(IDC_QUICK_DIRECTORY, changed.directory.c_str());
        edit(IDC_QUICK_PATTERN, changed.pattern.c_str());
        QuickSaveOptions before;
        Check(text(IDC_QUICK_PREVIEW).find(L"截图_1920x1080_001.png") != std::wstring::npos &&
              ReadQuickSave(before) == S_OK && before.directory == original.directory &&
              before.pattern == original.pattern && fs::is_empty(changed.directory),
              "快速保存预览展开错误、提前写入文件或改动了原设置");
        if (scenario == Scenario::EditSave) SaveEvidence(L"25-快速保存设置.png", PrintClient(dialog, true));
        visited = true;
        Click(dialog, scenario == Scenario::EditSave ? IDOK : IDCANCEL);
        if (IsWindowVisible(dialog)) CancelCaptureOptions();
    }

    static LRESULT CALLBACK Proc(HWND owner, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) noexcept {
        if (msg != WM_TIMER || wp != timer) return DefSubclassProc(owner, msg, wp, lp);
        auto& self = *reinterpret_cast<CaptureOptionsProbe*>(data);
        const HWND dialog = FindWindowW(L"#32770", self.Editing() ? L"快速保存设置" : L"截图倒计时");
        if (!dialog || !IsWindowVisible(dialog) || GetWindowThreadProcessId(dialog, nullptr) != GetCurrentThreadId())
            return 0;
        if (self.scenario != Scenario::Finish) KillTimer(owner, timer);
        try {
            if (self.Editing()) self.Edit(dialog);
            else self.Countdown(dialog);
        } catch (...) {
            self.failure = std::current_exception();
            KillTimer(owner, timer);
            CancelCaptureOptions();
        }
        return 0;
    }

    HRESULT Run(HINSTANCE instance, HWND owner, QuickSaveOptions& options) {
        Check(SetWindowSubclass(owner, Proc, 1, reinterpret_cast<DWORD_PTR>(this)) &&
              SetTimer(owner, timer, 40, nullptr), "无法监测截图倒计时或快速保存设置");
        const auto started = GetTickCount64();
        const auto result = Editing() ? EditQuickSave(instance, owner, options)
            : ShowCaptureCountdown(instance, owner, scenario == Scenario::Finish ? 3u : 5u);
        const auto duration = GetTickCount64() - started;
        KillTimer(owner, timer);
        RemoveWindowSubclass(owner, Proc, 1);
        if (failure) std::rethrow_exception(failure);
        Check(visited, "未显示截图倒计时或快速保存设置");
        if (scenario == Scenario::Finish)
            Check(lastSecond && duration >= 2950, "倒计时未显示最后一秒或提前结束");
        return result;
    }
};

void TestCaptureOptions(HINSTANCE instance, HWND owner, const fs::path& temporary) {
    using Scenario = CaptureOptionsProbe::Scenario;
    QuickSaveOptions options;
    for (const auto scenario : {Scenario::Finish, Scenario::Cancel, Scenario::Escape, Scenario::Interrupt}) {
        CaptureOptionsProbe probe;
        probe.scenario = scenario;
        Check(probe.Run(instance, owner, options) == (scenario == Scenario::Finish ? S_OK : S_FALSE) &&
              !FindWindowW(L"#32770", L"截图倒计时"), "倒计时到期、主动取消或锁屏中断的结果错误");
    }
    const auto folder = temporary / L"快速保存";
    const QuickSaveOptions original{temporary.wstring(), L"原设置"}, changed{folder.wstring(), L"截图_{w}x{h}_{n}"};
    Check(fs::create_directory(folder) && WriteQuickSave(original) == S_OK && ReadQuickSave(options) == S_OK,
          "无法创建快速保存隔离设置");
    for (const auto scenario : {Scenario::EditCancel, Scenario::EditSave}) {
        CaptureOptionsProbe probe;
        probe.scenario = scenario;
        probe.original = original;
        probe.changed = changed;
        const bool save = scenario == Scenario::EditSave;
        const auto& expected = save ? changed : original;
        QuickSaveOptions persisted;
        Check(probe.Run(instance, owner, options) == (save ? S_OK : S_FALSE) &&
              ReadQuickSave(persisted) == S_OK && persisted.directory == expected.directory &&
              persisted.pattern == expected.pattern && options.directory == expected.directory &&
              options.pattern == expected.pattern, "快速保存确认或取消后，界面参数和持久化设置不一致");
    }

    // 实际走带进度窗口的 PNG 编码。第二次更换图像内容并复用模板，重新读取第一张全部字节，
    // 同时检查第二张文件的实际尺寸和像素，避免仅根据文件存在性判定防覆盖成功。
    auto frame = MakeFrame({0, 0, 416, 238}, 0xff234d86u);
    const auto first = folder / L"截图_416x238_001.png", second = folder / L"截图_416x238_002.png";
    std::wstring saved;
    Check(QuickSavePng(owner, frame.image, options, saved) == S_OK && fs::path(saved) == first,
          "快速保存未按真实图片尺寸和序号生成文件名");
    const auto bytes = sample::Read(first);
    std::ranges::fill(frame.image.pixels(), 0xff1d815au);
    Check(QuickSavePng(owner, frame.image, options, saved) == S_OK && fs::path(saved) == second &&
          sample::Read(first) == bytes, "连续快速保存覆盖了前一张或未递增序号");
    {
        Gdiplus::Bitmap bitmap(second.c_str());
        Gdiplus::Color pixel;
        Check(bitmap.GetWidth() == 416 && bitmap.GetHeight() == 238 &&
              bitmap.GetPixel(200, 120, &pixel) == Gdiplus::Ok && pixel.GetValue() == 0xff1d815au,
              "第二张快速保存 PNG 尺寸错误或保留了上一张的像素");
    }
    Check(fs::remove(first) && fs::remove(second) && fs::remove(folder), "快速保存残留临时文件");
}

void RunWindowTests(const fs::path& temporary) {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    const INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES | ICC_BAR_CLASSES};
    Check(InitCommonControlsEx(&controls) && GifRecordingSession::Register(instance, nullptr) &&
          PinWindows::Register(instance, nullptr) && LongCaptureSession::Register(instance, nullptr),
          "注册原生窗口失败");
    const Window owner(CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"界面验证", WS_POPUP,
                                      0, 0, 1, 1, nullptr, nullptr, instance, nullptr));
    Check(bool(owner), "创建测试所有者窗口失败");
    TestGifCountdown(instance, owner.get(), temporary);
    const auto sample = TestGifPreview(instance, owner.get(), temporary);
    TestPrivacy(instance, owner.get(), temporary, sample);
    TestPinMenu(instance);
    TestPinManagement(instance);
    TestPinReader(instance);
    TestCaptureGuide(owner.get());
    TestSettingsLayout(instance, owner.get());
    TestStartupPaths(instance, owner.get(), temporary);
    LongCaptureTestAccess::Test(instance, owner.get());
    TestPngProgress(owner.get(), temporary);
    TestSplit(instance, owner.get(), temporary);
    TestCaptureOptions(instance, owner.get(), temporary);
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
        // 原生弹出菜单还需要 DESKTOP_CREATEMENU；不要申请切换输入桌面的权限。
        const UniqueHandle<HDESK, CloseDesktop> desktop(CreateDesktopW(name.c_str(), nullptr, nullptr, 0,
            DESKTOP_CREATEWINDOW | DESKTOP_CREATEMENU | DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS, nullptr));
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
