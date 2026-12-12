#include <picolet/desktop/export.h>

#include <picolet/win32.h>

#include <commctrl.h>
#include <objbase.h>
#include <shobjidl.h>

#include <atomic>
#include <algorithm>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <thread>

namespace picolet {
namespace {

// 文件选择器、覆盖确认和编码进度均会嵌套分派窗口消息。用线程内的计数区分进入这些窗口
// 前后的会话，锁屏后即便文件已提交，也不能再自动把内容写入剪贴板。
thread_local std::uint64_t exportGeneration = 0;
// 历史另存时，文件对话框也会延长成品图片的生命周期。锁屏时主动收起，及时释放引用。
thread_local IFileSaveDialog* activePicker = nullptr;

struct PngJob {
    enum class Phase { Encoding, Cancelling, Committing };
    const wchar_t* path;
    const Image& image;
    bool replaceExisting;
    PngProgress observer;
    PngJob* previous;
    std::atomic<Phase> phase{Phase::Encoding};
    std::atomic<UINT> rows{0};
    std::atomic<bool> done{false};
    HRESULT result = E_PENDING;
    std::thread worker{};
    std::span<const int> cuts{};
    int overlap = 0;
    std::atomic<std::size_t> completed{0};
    std::atomic<bool> stopAfterPart{false};
    bool splitting = false;

    // 取消和最终提交竞争同一个状态。即使点击发生在最后一行与文件移动之间，
    // 只要取消先成功，编码器就会放弃其临时文件，绝不会替换目标。
    void Cancel() noexcept {
        stopAfterPart = true;
        auto expected = Phase::Encoding;
        phase.compare_exchange_strong(expected, Phase::Cancelling);
    }

    static bool Progress(void* context, UINT written, bool committing) noexcept {
        auto& job = *static_cast<PngJob*>(context);
        job.rows = written;
        if (job.stopAfterPart || !job.observer.Continue(written, committing)) return false;
        if (!committing) return job.phase == Phase::Encoding;
        auto expected = Phase::Encoding;
        return job.phase.compare_exchange_strong(expected, Phase::Committing);
    }

    // 逐段分配像素，成功落盘后才记入计数。一段提交期间若用户取消，不再生成下一段。
    HRESULT EncodeParts() noexcept {
        std::vector<std::wstring> paths;
        HRESULT status = MakeSplitPaths(path, cuts, paths);
        if (FAILED(status)) return status;
        for (std::size_t index = 0; index < paths.size(); ++index) {
            if (stopAfterPart) return S_FALSE;
            RECT source{};
            status = SplitRange({image.width(), image.height()}, cuts, index, overlap, source);
            if (FAILED(status)) return status;
            Image part;
            status = CopyImageRect(image, source, part);
            if (status != S_OK || stopAfterPart) return stopAfterPart ? S_FALSE : status;
            status = SavePngFile(paths[index].c_str(), part, false, {this, Progress});
            if (status != S_OK) return status;
            rows = 0;
            completed = index + 1;
            phase = Phase::Encoding;
        }
        return S_OK;
    }

    // WIC 对象从创建到释放均在工作线程完成，只借用原图只读像素。窗口代码不在此线程执行。
    void Encode() noexcept {
        result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(result)) {
            result = splitting ? EncodeParts() : SavePngFile(path, image, replaceExisting, {this, Progress});
            CoUninitialize();
        }
        done = true;
    }

    static HRESULT CALLBACK Callback(HWND dialog, UINT notification, WPARAM, LPARAM, LONG_PTR data) noexcept {
        auto& job = *reinterpret_cast<PngJob*>(data);
        switch (notification) {
        case TDN_CREATED:
            // 先确认进度窗口已创建，再开始写入。创建线程失败时仍由定时回调关闭窗口。
            try { job.worker = std::thread(&PngJob::Encode, &job); }
            catch (...) { job.result = E_OUTOFMEMORY; job.done = true; }
            break;
        case TDN_BUTTON_CLICKED:
            if (job.done) return S_OK;
            job.Cancel();
            // 取消、Esc 和关闭按钮走相同路径，等 WIC 关闭流、清理文件后才允许窗口退出。
            return S_FALSE;
        case TDN_TIMER: {
            if (job.done) {
                SendMessageW(dialog, TDM_ENABLE_BUTTON, IDCANCEL, TRUE);
                SendMessageW(dialog, TDM_CLICK_BUTTON, IDCANCEL, 0);
                break;
            }
            const auto phase = job.phase.load();
            const auto written = job.rows.load();
            auto percent = static_cast<UINT>(100ull * written / job.image.height());
            wchar_t progress[96]{};
            std::swprintf(progress, std::size(progress), L"已编码 %u%%（%u / %d 行）", percent, written, job.image.height());
            if (job.splitting) {
                const auto total = job.cuts.size() + 1;
                const auto count = std::min(job.completed.load(), total);
                const auto first = count ? std::max(0, job.cuts[count - 1] - job.overlap) : 0;
                const auto last = count < job.cuts.size() ? job.cuts[count] : job.image.height();
                const auto fraction = std::min(100ull, 100ull * written / std::max(1, last - first));
                percent = static_cast<UINT>(std::min(100ull, (count * 100ull + fraction) / total));
                std::swprintf(progress, std::size(progress), L"已保存 %zu / %zu 张（%u%%）。取消后保留已完成的文件。", count, total, percent);
            }
            const auto* label = phase == Phase::Cancelling ? L"正在取消保存并清理临时文件…" :
                                phase == Phase::Committing ? L"编码已完成，正在写入目标文件…" : progress;
            SendMessageW(dialog, TDM_SET_PROGRESS_BAR_POS, percent, 0);
            SendMessageW(dialog, TDM_UPDATE_ELEMENT_TEXT, TDE_CONTENT, reinterpret_cast<LPARAM>(label));
            if (phase != Phase::Encoding && !job.splitting) SendMessageW(dialog, TDM_ENABLE_BUTTON, IDCANCEL, FALSE);
            break;
        }
        case TDN_DESTROYED:
            job.Cancel();
            break;
        }
        return S_OK;
    }
};

// 进度窗口可能嵌套另一张贴图的输出，锁屏时按调用顺序向前遍历，所有任务均需失效。
thread_local PngJob* activeJob = nullptr;

bool AskRetryCopy(HWND owner) noexcept {
    const TASKDIALOG_BUTTON actions[]{{IDRETRY, L"重试复制"}, {IDCANCEL, L"仅保留文件"}};
    TASKDIALOGCONFIG dialog{};
    dialog.cbSize = sizeof(dialog);
    dialog.hwndParent = owner;
    dialog.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    dialog.pszWindowTitle = L"Picolet · 图片已保存";
    dialog.pszMainInstruction = L"PNG 已保存，但图片未能复制到剪贴板";
    dialog.pszContent = L"重试只会复制图片，已保存的文件不会被再次写入。";
    dialog.pButtons = actions;
    dialog.cButtons = static_cast<UINT>(std::size(actions));
    dialog.nDefaultButton = IDRETRY;
    int choice = IDCANCEL;
    if (FAILED(TaskDialogIndirect(&dialog, &choice, nullptr, nullptr))) {
        choice = MessageBoxW(owner, L"PNG 已保存，复制失败。点击“重试”只重试复制，点击“取消”仅保留文件。",
                             L"Picolet · 图片已保存", MB_RETRYCANCEL | MB_ICONWARNING);
    }
    return choice == IDRETRY;
}

}  // namespace

void CancelPngExport() noexcept {
    ++exportGeneration;
    if (activePicker) activePicker->Close(HRESULT_FROM_WIN32(ERROR_CANCELLED));
    for (auto* job = activeJob; job; job = job->previous) job->Cancel();
}

static HRESULT RunPngJob(HWND owner, PngJob& job) noexcept {
    if (!job.path || !*job.path || job.image.empty()) return E_INVALIDARG;
    const auto generation = exportGeneration;
    const TASKDIALOG_BUTTON cancel{IDCANCEL, L"取消保存"};
    TASKDIALOGCONFIG dialog{};
    dialog.cbSize = sizeof(dialog);
    dialog.hwndParent = owner;
    dialog.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW |
                     TDF_SHOW_PROGRESS_BAR | TDF_CALLBACK_TIMER;
    dialog.pszWindowTitle = L"Picolet · 保存 PNG";
    dialog.pszMainInstruction = job.splitting ? L"正在分段导出 PNG 图片" : L"正在保存 PNG 图片";
    dialog.pszContent = L"正在准备编码，取消后不会替换原文件。";
    dialog.cButtons = 1;
    dialog.pButtons = &cancel;
    dialog.pfCallback = PngJob::Callback;
    dialog.lpCallbackData = reinterpret_cast<LONG_PTR>(&job);
    activeJob = &job;
    const auto shown = TaskDialogIndirect(&dialog, nullptr, nullptr, nullptr);
    activeJob = job.previous;
    // 所有者关闭或系统强制结束模态循环时也必须收回线程，避免借用的路径和像素失效。
    if (!job.done) job.Cancel();
    if (job.worker.joinable()) job.worker.join();
    if (generation != exportGeneration || (owner && !IsWindow(owner))) return S_FALSE;
    return FAILED(shown) ? shown : job.result;
}

HRESULT detail::SavePngWithProgress(HWND owner, const wchar_t* path, const Image& image, bool replaceExisting,
                                    PngProgress observer) noexcept {
    PngJob job{path, image, replaceExisting, observer, activeJob};
    return RunPngJob(owner, job);
}

HRESULT SavePartsWithProgress(HWND owner, const wchar_t* directory, const Image& image,
                              std::span<const int> cuts, int overlap, std::size_t& completed, PngProgress observer) noexcept {
    completed = 0;
    RECT first{};
    if (FAILED(SplitRange({image.width(), image.height()}, cuts, 0, overlap, first))) return E_INVALIDARG;
    PngJob job{directory, image, false, observer, activeJob};
    job.splitting = true;
    job.cuts = cuts;
    job.overlap = overlap;
    const auto status = RunPngJob(owner, job);
    completed = job.completed.load();
    return status;
}

HRESULT CopyImageToClipboard(HWND owner, const Image& image) noexcept {
    if (!owner || image.empty()) {
        return E_INVALIDARG;
    }
    const auto info = image.BitmapInfo(false);
    const auto headerSize = sizeof(info.bmiHeader);
    GlobalMemory dib(GlobalAlloc(GMEM_MOVEABLE, headerSize + image.byte_size()));
    if (!dib) {
        return E_OUTOFMEMORY;
    }
    auto* destination = static_cast<BYTE*>(GlobalLock(dib.get()));
    if (!destination) {
        return LastErrorResult();
    }

    // CF_DIB 不包含磁盘 BMP 文件头。发布从下到上的未压缩 DIB，兼容常见粘贴目标。
    std::memcpy(destination, &info.bmiHeader, headerSize);
    destination += headerSize;
    const auto* pixels = reinterpret_cast<const BYTE*>(image.pixels().data());
    const auto stride = static_cast<std::size_t>(image.stride());
    for (int row = image.height() - 1; row >= 0; --row) {
        std::memcpy(destination, pixels + static_cast<std::size_t>(row) * stride, stride);
        destination += stride;
    }
    GlobalUnlock(dib.get());

    // 先准备好数据再打开剪贴板，以减少对其他程序的占用时间。
    if (!detail::OpenClipboardWithRetry([owner]() noexcept { return OpenClipboard(owner) != FALSE; },
                                       [](DWORD delay) noexcept { Sleep(delay); })) {
        return LastErrorResult();
    }
    HRESULT status = S_OK;
    if (EmptyClipboard() && SetClipboardData(CF_DIB, dib.get())) {
        dib.release();  // 成功后全局内存归剪贴板所有。
    } else {
        status = LastErrorResult();
    }
    CloseClipboard();
    return status;
}

HRESULT SavePngWithDialog(HWND owner, const Image& image) noexcept {
    const auto generation = exportGeneration;
    ComPtr<IFileSaveDialog> dialog;
    HRESULT status = CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(dialog.put()));
    if (FAILED(status)) return status;
    FILEOPENDIALOGOPTIONS options{};
    status = dialog->GetOptions(&options);
    if (FAILED(status)) return status;
    // 由应用记录覆盖授权。若确认后其他程序才创建目标，移动操作仍会拒绝静默覆盖。
    options = (options | FOS_FORCEFILESYSTEM | FOS_STRICTFILETYPES | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR)
              & ~static_cast<DWORD>(FOS_OVERWRITEPROMPT);
    status = dialog->SetOptions(options);
    if (FAILED(status)) return status;
    const COMDLG_FILTERSPEC format{L"PNG 图片 (*.png)", L"*.png"};
    status = dialog->SetFileTypes(1, &format);
    if (FAILED(status)) return status;
    status = dialog->SetDefaultExtension(L"png");
    if (FAILED(status)) return status;
    status = dialog->SetTitle(L"另存为 PNG");
    if (FAILED(status)) return status;

    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t name[64]{};
    std::swprintf(name, std::size(name), L"Picolet_%04u-%02u-%02u_%02u-%02u-%02u.png",
                  static_cast<unsigned>(now.wYear), static_cast<unsigned>(now.wMonth),
                  static_cast<unsigned>(now.wDay), static_cast<unsigned>(now.wHour),
                  static_cast<unsigned>(now.wMinute), static_cast<unsigned>(now.wSecond));
    status = dialog->SetFileName(name);
    if (FAILED(status)) return status;

    for (;;) {
        if (generation != exportGeneration) return S_FALSE;
        auto* previousPicker = activePicker;
        activePicker = dialog.get();
        status = dialog->Show(owner);
        activePicker = previousPicker;
        if (generation != exportGeneration || (owner && !IsWindow(owner))) return S_FALSE;
        if (status == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return S_FALSE;
        if (FAILED(status)) return status;

        ComPtr<IShellItem> item;
        status = dialog->GetResult(item.put());
        if (FAILED(status)) return status;
        PWSTR rawPath = nullptr;
        status = item->GetDisplayName(SIGDN_FILESYSPATH, &rawPath);
        const UniqueHandle<PWSTR, CoTaskMemFree> path(rawPath);
        if (FAILED(status)) return status;
        const DWORD attributes = GetFileAttributesW(path.get());
        const bool exists = attributes != INVALID_FILE_ATTRIBUTES;
        if (!exists) {
            const DWORD error = GetLastError();
            if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) {
                return HRESULT_FROM_WIN32(error);
            }
        } else if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            return HRESULT_FROM_WIN32(ERROR_DIRECTORY);
        } else if (MessageBoxW(owner, L"同名文件已存在。要替换它吗？", L"确认覆盖",
                               MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) {
            if (generation != exportGeneration || (owner && !IsWindow(owner))) return S_FALSE;
            continue;
        }
        if (generation != exportGeneration || (owner && !IsWindow(owner))) return S_FALSE;
        // 桌面层负责取得覆盖授权，再交给 capture 完成编码和文件提交。
        // 选择路径时文件不存在，则编码期间新出现的同名文件也会由写入接口保护。
        if (image.byte_size() >= 8u * 1024u * 1024u || image.height() >= 4096)
            return detail::SavePngWithProgress(owner, path.get(), image, exists);
        return SavePngFile(path.get(), image, exists);
    }
}

HRESULT CopyAfterSave(HWND owner, const Image& image) noexcept {
    if (!owner || image.empty()) return E_INVALIDARG;
    const auto generation = exportGeneration;
    return detail::RunCopyAfterSave(image,
        [owner](const Image& source) noexcept { return CopyImageToClipboard(owner, source); },
        [owner, generation]() noexcept { return AskRetryCopy(owner) && generation == exportGeneration && IsWindow(owner); });
}

HRESULT SaveAndCopy(HWND owner, const Image& image) noexcept {
    if (!owner || image.empty()) return E_INVALIDARG;
    return detail::RunSaveAndCopy(image,
        [owner](const Image& source) noexcept { return SavePngWithDialog(owner, source); },
        [owner](const Image& source) noexcept { return CopyAfterSave(owner, source); });
}

}  // namespace picolet
