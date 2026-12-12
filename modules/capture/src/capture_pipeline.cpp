#include <picolet/capture/capture_pipeline.h>

#include <algorithm>
#include <chrono>

namespace picolet {
namespace {
std::atomic<std::uint64_t> nextSession{0};
constexpr ULONGLONG kDisplayCheckIntervalMs = 250;

bool NeedsReview(const CapturePipelineSnapshot& snapshot) noexcept {
    return snapshot.tracking != ScrollTrackingState::Capturing || snapshot.source != CaptureSourceState::Ready ||
           FAILED(snapshot.error);
}

class NativeScrollSource final : public ScrollCaptureSource {
public:
    explicit NativeScrollSource(NativeScrollCaptureOptions options) noexcept
        : options_(options), permission_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    HRESULT Open(std::uint64_t session, HANDLE stop) noexcept override {
        session_ = session; stop_ = stop;
        if (options_.hideBeforeCapture && !permission_) return E_OUTOFMEMORY;
        lastDisplayCheck_ = GetTickCount64();
        // 在采集线程用普通截图的首帧配置打开同屏采集器。显示范围或参考白已变化时，
        // Open 会拒绝继续采集，防止后续帧与已经冻结的首帧使用不同的采集配置。
        return source_.Open(options_.area, options_.seedDisplay ? &*options_.seedDisplay : nullptr, stop_);
    }
    HRESULT Read(Image& image, CaptureSourceState& state) noexcept override {
        RECT rect{};
        if (!IsWindow(options_.target) || IsIconic(options_.target) || !GetWindowRect(options_.target, &rect) ||
            !EqualRect(&rect, &options_.targetRect) || GetDpiForWindow(options_.target) != options_.dpi) {
            state = CaptureSourceState::Blocked; return S_FALSE;
        }
        if (GetAncestor(GetForegroundWindow(), GA_ROOT) != options_.target) {
            lostFocus_ = true;
            state = CaptureSourceState::Paused;
            return S_FALSE;
        }
        state = CaptureSourceState::Ready;
        // 固定本次滚动的显示配置。焦点恢复时立即复核，持续滚动时定期检查 SDR 白位和 HDR 模式。
        const auto now = GetTickCount64();
        if (lostFocus_ || now - lastDisplayCheck_ >= kDisplayCheckIntervalMs) {
            const auto verified = source_.VerifyDisplay();
            if (verified == S_FALSE) state = CaptureSourceState::Blocked;
            if (verified != S_OK) return verified;
            lastDisplayCheck_ = now;
        }
        std::uint64_t request = 0;
        if (options_.hideBeforeCapture) {
            ResetEvent(permission_.get());
            request = waiting_.fetch_add(1) + 1;
            if (!PostMessageW(options_.coordinator, options_.prepareMessage, static_cast<WPARAM>(session_), static_cast<LPARAM>(request))) return E_ABORT;
            const HANDLE events[]{stop_, permission_.get()};
            if (WaitForMultipleObjects(2, events, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) {
                // 停止信号可能在面板已经隐藏后到达。补发恢复请求，保留完成已有长图的入口。
                PostMessageW(options_.coordinator, options_.restoreMessage, static_cast<WPARAM>(session_), static_cast<LPARAM>(request));
                return E_ABORT;
            }
        }
        const auto hr = source_.Read(image, options_.hideBeforeCapture || lostFocus_);
        lostFocus_ = false;
        if (options_.hideBeforeCapture)
            PostMessageW(options_.coordinator, options_.restoreMessage, static_cast<WPARAM>(session_), static_cast<LPARAM>(request));
        if (!GetWindowRect(options_.target, &rect) || !EqualRect(&rect, &options_.targetRect) ||
            GetDpiForWindow(options_.target) != options_.dpi) { state = CaptureSourceState::Blocked; return S_FALSE; }
        if (GetAncestor(GetForegroundWindow(), GA_ROOT) != options_.target) {
            lostFocus_ = true;
            state = CaptureSourceState::Paused;
            return S_FALSE;
        }
        return hr;
    }
    void Close() noexcept override { source_.Close(); }
    void AllowCapture(std::uint64_t request) noexcept override {
        if (waiting_.load() == request && permission_) SetEvent(permission_.get());
    }
private:
    NativeScrollCaptureOptions options_;
    RegionCaptureSource source_;
    KernelHandle permission_;
    HANDLE stop_ = nullptr;
    std::atomic<std::uint64_t> waiting_{0};
    std::uint64_t session_ = 0;
    ULONGLONG lastDisplayCheck_ = 0;
    bool lostFocus_ = false;
};

std::uint64_t FrameHash(const Image& image) noexcept {
    std::uint64_t hash = 1469598103934665603ull;
    for (int y = 0; y < image.height(); y += std::max(1, image.height() / 48))
        for (int x = 0; x < image.width(); x += std::max(1, image.width() / 48)) {
            hash ^= image.pixels()[static_cast<std::size_t>(y) * image.width() + x];
            hash *= 1099511628211ull;
        }
    return hash;
}
}

std::unique_ptr<ScrollCaptureSource> MakeNativeScrollSource(const NativeScrollCaptureOptions& options) noexcept {
    try { return std::make_unique<NativeScrollSource>(options); } catch (...) { return {}; }
}

std::uint64_t ScrollCapturePipeline::Now() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

HRESULT ScrollCapturePipeline::Start(const Image& seed, Image&& annotated, std::unique_ptr<ScrollCaptureSource> source,
    SIZE preview, CapturePipelineLimits limits) noexcept {
    Cancel();
    if (!source || seed.empty() || preview.cx <= 0 || preview.cy <= 0 || !limits.maxFrames || !limits.cacheBytes ||
        (!annotated.empty() && (annotated.width() != seed.width() || annotated.height() != seed.height()))) return E_INVALIDARG;
    limits.framesPerSecond = std::clamp(limits.framesPerSecond, 1, 120);
    limits.maxFrames = std::min<std::size_t>(12, limits.maxFrames);
    limits.cacheBytes = std::min<std::uint64_t>(128ull * 1024 * 1024, limits.cacheBytes);
    capacity_ = std::max<std::size_t>(1, std::min<std::uint64_t>(limits.maxFrames, limits.cacheBytes / seed.byte_size()));
    const auto hr = tracker_.Start(seed, limits.image, std::min<std::size_t>(3, capacity_ - 1));
    if (FAILED(hr)) return hr;
    stopEvent_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!stopEvent_) return LastErrorResult();
    limits_ = limits; previewSize_ = preview; frameSize_ = {seed.width(), seed.height()};
    source_ = std::move(source); annotatedSeed_ = std::move(annotated);
    session_ = ++nextSession;
    snapshot_ = {}; snapshot_.session = session_; snapshot_.width = seed.width(); snapshot_.height = seed.height();
    snapshot_.viewport = tracker_.image().viewport();
    queuedBytes_ = lastPreview_ = 0;
    producerDone_ = processing_ = materialize_ = acceptPartial_ = false;
    cancel_ = finish_ = stopCapture_ = false;
    direction_ = ScrollDirection::Unknown; directionTime_ = 0;
    resultError_ = E_PENDING;
    try {
        pool_.reserve(capacity_ + 3);
        processThread_ = std::thread([this] { ProcessLoop(); });
        captureThread_ = std::thread([this] { CaptureLoop(); });
        return S_OK;
    } catch (...) { Cancel(); return E_OUTOFMEMORY; }
}

void ScrollCapturePipeline::RequestFinish(bool acceptPartial) noexcept {
    {
        std::lock_guard lock(mutex_);
        acceptPartial_ = acceptPartial;
        snapshot_.finishNeedsReview = snapshot_.finished = false;
        finish_ = materialize_ = true;
        ++snapshot_.revision;
    }
    finalizeReady_.notify_all();
}

void ScrollCapturePipeline::StopCapture() noexcept {
    {
        std::lock_guard lock(mutex_);
        stopCapture_ = true;
    }
    if (stopEvent_) SetEvent(stopEvent_.get());
    buffersReady_.notify_all();
}

void ScrollCapturePipeline::Cancel() noexcept {
    {
        std::lock_guard lock(mutex_);
        cancel_ = true;
    }
    if (stopEvent_) SetEvent(stopEvent_.get());
    framesReady_.notify_all(); buffersReady_.notify_all(); finalizeReady_.notify_all();
    if (captureThread_.joinable()) captureThread_.join();
    if (processThread_.joinable()) processThread_.join();
    source_.reset(); stopEvent_.reset();
    tracker_.Clear(); annotatedSeed_ = {};
    {
        std::lock_guard lock(mutex_);
        queue_.clear(); pool_.clear(); snapshot_ = {}; result_.reset();
        queuedBytes_ = 0; producerDone_ = true; resultError_ = E_PENDING;
    }
    session_ = 0;
}

void ScrollCapturePipeline::SetDirection(ScrollDirection direction) noexcept { direction_ = direction; directionTime_ = Now(); }
CapturePipelineSnapshot ScrollCapturePipeline::Snapshot() const noexcept { std::lock_guard lock(mutex_); return snapshot_; }

HRESULT ScrollCapturePipeline::Result(Image& image, SeedPlacement& placement) const noexcept {
    std::shared_ptr<const Image> result;
    SeedPlacement mapping;
    {
        std::lock_guard lock(mutex_);
        if (!snapshot_.finished) return E_PENDING;
        if (FAILED(resultError_)) return resultError_;
        result = result_; mapping = placement_;
    }
    if (!result) return E_UNEXPECTED;
    const auto hr = CopyImageRect(*result, {0, 0, result->width(), result->height()}, image);
    if (SUCCEEDED(hr)) placement = mapping;
    return hr;
}

void ScrollCapturePipeline::AllowCapture(std::uint64_t session, std::uint64_t request) noexcept {
    if (session == session_ && source_ && !cancel_) source_->AllowCapture(request);
}

void ScrollCapturePipeline::Recycle(Image&& image) noexcept {
    if (image.empty()) return;
    try {
        std::lock_guard lock(mutex_);
        if (!cancel_) pool_.push_back(std::move(image));
    } catch (...) {}
    buffersReady_.notify_one();
}

bool ScrollCapturePipeline::CheckTail(bool dropped) noexcept {
    std::unique_lock lock(mutex_);
    if (acceptPartial_) return true;
    // 队列为空仍可能有一帧刚被取走。必须等定位和状态发布都结束，才能决定是否关闭来源。
    buffersReady_.wait(lock, [this] { return cancel_ || stopCapture_ || (queue_.empty() && !processing_); });
    if (cancel_ || stopCapture_ || acceptPartial_ || (!dropped && !NeedsReview(snapshot_))) return true;
    // 末帧因积压未能入队且没有后续帧可供验证，界面同样需要提供补截或保留部分结果的选择。
    if (dropped && snapshot_.tracking == ScrollTrackingState::Capturing) snapshot_.tracking = ScrollTrackingState::Gap;
    finish_ = false;
    snapshot_.finishNeedsReview = true;
    ++snapshot_.revision;
    return false;
}

void ScrollCapturePipeline::CaptureLoop() noexcept {
    HRESULT error = S_OK;
    try {
        // 队列预算之外仅保留采集、当前确认和下一帧三个必要工作缓冲；传递所有权时不复制像素。
        for (std::size_t i = 0; i < capacity_ + 3 && !cancel_; ++i) {
            Image image;
            error = image.Resize(frameSize_.cx, frameSize_.cy);
            if (FAILED(error)) break;
            Recycle(std::move(image));
        }
        if (SUCCEEDED(error) && !cancel_) error = source_->Open(session_, stopEvent_.get());
        if (error == S_FALSE) {
            std::lock_guard lock(mutex_);
            snapshot_.source = CaptureSourceState::Blocked;
        }
        KernelHandle timer(CreateWaitableTimerExW(nullptr, nullptr, 0x00000002, TIMER_ALL_ACCESS));
        if (!timer) timer.reset(CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS));
        if (!timer && error == S_OK) error = LastErrorResult();
        const auto period = std::chrono::microseconds(1000000 / limits_.framesPerSecond);
        auto next = std::chrono::steady_clock::now();
        std::uint64_t sequence = 0, finishAt = 0, lastHash = 0;
        bool haveHash = false, gap = false;
        int still = 0;
        while (error == S_OK && !cancel_ && !stopCapture_) {
            next = std::max(next + period, std::chrono::steady_clock::now());
            LARGE_INTEGER due{};
            due.QuadPart = -std::max<LONGLONG>(1, std::chrono::duration_cast<std::chrono::nanoseconds>(next - std::chrono::steady_clock::now()).count() / 100);
            if (!SetWaitableTimerEx(timer.get(), &due, 0, nullptr, nullptr, nullptr, 0)) { error = LastErrorResult(); break; }
            const HANDLE events[]{stopEvent_.get(), timer.get()};
            const auto wait = WaitForMultipleObjects(2, events, FALSE, INFINITE);
            if (wait != WAIT_OBJECT_0 + 1) {
                if (wait == WAIT_FAILED) error = LastErrorResult();
                break;
            }
            if (finish_ && !finishAt) finishAt = Now();
            if (finishAt && Now() - finishAt > 500) {
                if (CheckTail(gap)) break;
                finishAt = 0;
            }
            CapturedScrollFrame frame;
            frame.session = session_; frame.sequence = ++sequence;
            {
                std::unique_lock lock(mutex_);
                if (pool_.empty()) buffersReady_.wait_for(lock, std::chrono::milliseconds(2), [this] { return cancel_ || stopCapture_ || !pool_.empty(); });
                if (cancel_ || stopCapture_) break;
                if (pool_.empty()) { ++snapshot_.stats.samplingGaps; gap = true; continue; }
                frame.image = std::move(pool_.back()); pool_.pop_back();
            }
            CaptureSourceState state = CaptureSourceState::Ready;
            const auto captureStarted = std::chrono::steady_clock::now();
            error = source_->Read(frame.image, state);
            const auto captureCost = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - captureStarted).count());
            if (cancel_ || stopCapture_) {
                Recycle(std::move(frame.image));
                break;
            }
            {
                std::lock_guard lock(mutex_);
                snapshot_.source = state;
            }
            if (error == S_FALSE) {
                Recycle(std::move(frame.image));
                error = S_OK;
                // WGC 在静止时可以没有新帧。完成阶段仍等待剩余窗口，以便接收滚动惯性的末尾画面。
                if (state == CaptureSourceState::Blocked) break;
                if (state == CaptureSourceState::Paused && finish_) {
                    if (CheckTail(gap)) break;
                    finishAt = 0;
                }
                continue;
            }
            if (FAILED(error)) { Recycle(std::move(frame.image)); break; }
            frame.timestamp = Now(); frame.desktopTick = GetTickCount64();
            frame.direction = frame.timestamp <= directionTime_.load() + 200 ? direction_.load() : ScrollDirection::Unknown;
            frame.gapBefore = gap;
            const auto hash = FrameHash(frame.image);
            still = haveHash && hash == lastHash ? still + 1 : 0;
            lastHash = hash; haveHash = true;
            bool queued = false;
            {
                std::lock_guard lock(mutex_);
                ++snapshot_.stats.captured;
                if (!snapshot_.stats.firstCaptureTime) snapshot_.stats.firstCaptureTime = frame.timestamp;
                snapshot_.stats.lastCaptureTime = frame.timestamp;
                snapshot_.stats.captureMicroseconds = captureCost;
                // 超大选区的唯一交接帧属于必要工作缓冲，不额外分配大于缓存预算的排队空间。
                if (queue_.size() < capacity_ && (queue_.empty() || queuedBytes_ + frame.image.byte_size() <= limits_.cacheBytes)) {
                    queuedBytes_ += frame.image.byte_size(); queue_.push_back(std::move(frame)); queued = true;
                    snapshot_.stats.queued = queue_.size();
                    snapshot_.stats.peakQueued = std::max(snapshot_.stats.peakQueued, queue_.size());
                } else { ++snapshot_.stats.samplingGaps; }
            }
            if (queued) { gap = false; framesReady_.notify_one(); }
            else { gap = true; Recycle(std::move(frame.image)); }
            if (finishAt && Now() - finishAt >= 180 && still >= 1 && queued) {
                if (CheckTail(false)) break;
                finishAt = 0;
            }
        }
    } catch (...) { error = E_OUTOFMEMORY; }
    source_->Close();  // 与 Open/Read 同线程释放 GDI 或 HDR 采集资源。
    {
        std::lock_guard lock(mutex_);
        if (FAILED(error) && !cancel_ && !stopCapture_) snapshot_.error = error;
        producerDone_ = true;
    }
    framesReady_.notify_all();
}

void ScrollCapturePipeline::Publish(const ScrollTrackingUpdate& update, bool force) noexcept {
    const auto now = Now();
    std::shared_ptr<Image> preview;
    const auto started = std::chrono::steady_clock::now();
    if (force || now >= lastPreview_ + 100) {
        try {
            const auto& image = tracker_.image();
            int width = previewSize_.cx;
            int height = std::max(1, static_cast<int>(static_cast<std::int64_t>(image.height()) * width / image.width()));
            if (height > previewSize_.cy) {
                height = previewSize_.cy; width = std::max(1, static_cast<int>(static_cast<std::int64_t>(image.width()) * height / image.height()));
            }
            preview = std::make_shared<Image>();
            if (FAILED(image.Preview(width, height, *preview, annotatedSeed_.empty() ? nullptr : &annotatedSeed_))) preview.reset();
            lastPreview_ = now;
        } catch (...) { preview.reset(); }
    }
    std::lock_guard lock(mutex_);
    snapshot_.tracking = update.state; snapshot_.stitchStatus = update.stitch.status; snapshot_.failure = update.stitch.failure;
    snapshot_.height = tracker_.image().height(); snapshot_.viewport = tracker_.image().viewport();
    if (update.desktopTick) snapshot_.lastFrameTick = update.desktopTick;
    // 使用拼接确认的有符号位移记录方向，包括回到已拼接区域的移动。
    if (update.motion > snapshot_.stats.motion) {
        snapshot_.lastMotionDirection = update.stitch.displacement < 0 ? ScrollDirection::Up : ScrollDirection::Down;
        snapshot_.lastMotionTick = update.motionTick;
    }
    snapshot_.stats.motion = update.motion;
    if (preview) {
        snapshot_.preview = std::move(preview);
        snapshot_.stats.previewMicroseconds = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count());
    }
    ++snapshot_.revision;
}

void ScrollCapturePipeline::Materialize() noexcept {
    HRESULT error = S_OK;
    std::shared_ptr<Image> image;
    try {
        image = std::make_shared<Image>();
        error = tracker_.image().Finish(*image);
    } catch (...) { error = E_OUTOFMEMORY; }
    std::lock_guard lock(mutex_);
    if (SUCCEEDED(error)) { result_ = std::move(image); placement_ = tracker_.image().placement(); }
    resultError_ = error; snapshot_.finished = true;
    if (FAILED(error)) snapshot_.error = error;
    ++snapshot_.revision;
}

void ScrollCapturePipeline::FinalizeLoop() noexcept {
    std::unique_lock lock(mutex_);
    while (!cancel_) {
        materialize_ = false;
        // 即使来源在按下完成前已经停止，也要等待用户确认，不能把可靠前缀当成完整长图。
        if (!acceptPartial_ && (stopCapture_ || NeedsReview(snapshot_))) {
            snapshot_.finishNeedsReview = true;
            ++snapshot_.revision;
        } else {
            lock.unlock();
            Materialize();
            lock.lock();
        }
        // 用户确认保留部分结果或生成失败后重试时唤醒，不重新打开来源或重新拼接。
        finalizeReady_.wait(lock, [this] { return cancel_ || materialize_; });
    }
}

void ScrollCapturePipeline::ProcessLoop() noexcept {
    ScrollTrackingUpdate update;
    std::uint64_t lastFullSearch = 0;
    std::vector<Image> retired;
    bool stoppedMatching = false, canFlush = true;
    try {
        retired.reserve(16);
        Publish(update, true);
        while (!cancel_) {
            CapturedScrollFrame frame;
            {
                std::unique_lock lock(mutex_);
                processing_ = false;
                if (queue_.empty()) buffersReady_.notify_all();
                framesReady_.wait(lock, [this] { return cancel_ || producerDone_ || !queue_.empty(); });
                if (cancel_) return;
                if (queue_.empty() && producerDone_) break;
                processing_ = true;
                frame = std::move(queue_.front()); queue_.pop_front();
                queuedBytes_ -= frame.image.byte_size(); snapshot_.stats.queued = queue_.size();
            }
            if (frame.session != session_) { Recycle(std::move(frame.image)); continue; }
            // 达到上限或发生资源错误后，只回收已排队像素，避免后续重复帧覆盖终止状态。
            if (stoppedMatching) { Recycle(std::move(frame.image)); continue; }
            const bool fullSearch = frame.timestamp >= lastFullSearch + 200;
            if (fullSearch) lastFullSearch = frame.timestamp;
            const auto started = std::chrono::steady_clock::now();
            const auto hr = tracker_.Push(std::move(frame), update, retired, fullSearch);
            const auto elapsed = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count());
            for (auto& image : retired) Recycle(std::move(image));
            retired.clear();
            {
                std::lock_guard lock(mutex_);
                ++snapshot_.stats.processed; snapshot_.stats.matchMicroseconds = elapsed;
                if (FAILED(hr)) snapshot_.error = hr;
            }
            Publish(update, false);
            if (FAILED(hr) || update.state == ScrollTrackingState::Limit) {
                stoppedMatching = true; canFlush = SUCCEEDED(hr); StopCapture();
            }
        }
        if (cancel_) return;
        const auto hr = canFlush ? tracker_.Flush(update, retired) : S_OK;
        for (auto& image : retired) Recycle(std::move(image));
        retired.clear();
        if (FAILED(hr)) { std::lock_guard lock(mutex_); snapshot_.error = hr; }
        Publish(update, true);
    } catch (...) {
        StopCapture();
        std::lock_guard lock(mutex_);
        snapshot_.error = E_OUTOFMEMORY;
    }
    FinalizeLoop();
}

}  // namespace picolet
