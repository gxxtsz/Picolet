#pragma once

#include <picolet/capture/image.h>
#include <picolet/desktop/preferences.h>

#include <array>
#include <cstddef>
#include <memory>
#include <new>
#include <utility>

namespace picolet {

// 注册表只保存是否允许记录历史。缺失、读取失败、类型或数值错误一律按关闭处理。
inline bool ReadHistoryEnabled() noexcept {
    return ReadPreference(L"HistoryEnabled", 0) == 1;
}

// 持久化开关，不接触当前会话的图片。调用方应在成功后才切换内存列表的启用状态。
inline HRESULT WriteHistoryEnabled(bool enabled) noexcept {
    return WritePreference(L"HistoryEnabled", enabled ? 1 : 0);
}

// image 是用户实际输出的最终图片，不包含冻结桌面或可撤销的标注数据。
// anchor 保留原桌面物理坐标，可为负数，长图尺寸无需与其相同。time 是加入列表时的本地时间。
struct HistoryItem {
    std::shared_ptr<const Image> image;
    RECT anchor{};
    SYSTEMTIME time{};
};

// 由主窗口线程管理的会话历史。仅在内存中保存最近十张图片，所持像素合计不超过 128 MiB。
// 固定槽位只移动共享指针和元数据，避免插入时再次复制完整截图。
class ScreenshotHistory {
public:
    ScreenshotHistory() = default;
    ScreenshotHistory(const ScreenshotHistory&) = delete;
    ScreenshotHistory& operator=(const ScreenshotHistory&) = delete;

    // 默认关闭。关闭立即清空，重复开启保留现有记录。此处不隐式改写用户偏好。
    void Enable(bool enabled) noexcept {
        enabled_ = enabled;
        if (!enabled) Clear();
    }
    bool enabled() const noexcept { return enabled_; }

    // 仅释放历史所持引用，不改变开关。已由其他操作单独持有的图片仍可完成该操作。
    void Clear() noexcept {
        while (size_) items_[--size_] = {};
        bytes_ = 0;
    }

    // 贴图窗口需要接管原图，先为历史准备独立副本。关闭时返回 S_FALSE，单图超限直接
    // 返回 ERROR_FILE_TOO_LARGE 对应的 HRESULT，两者均不分配像素。只有 S_OK 才替换 pending。
    // 本次准备不改变列表。贴图成功后再把副本交给 Remember，失败时直接释放副本。
    HRESULT PreparePin(const Image& source, Image& pending) const noexcept {
        if (!enabled_) return S_FALSE;
        if (source.byte_size() > kMaxBytes) return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
        return CopyImageRect(source, {0, 0, source.width(), source.height()}, pending);
    }

    // 仅在输出成功后传入最终图。成功返回 S_OK 并接管像素，超出任一上限时从最旧一张起淘汰。
    // 关闭时返回 S_FALSE，空图返回 E_INVALIDARG，单张超限返回 ERROR_FILE_TOO_LARGE 对应的 HRESULT。
    // 以上情况及分配失败均保留原有记录和调用方图像，不影响已经完成的输出。
    HRESULT Remember(Image&& image, RECT anchor) noexcept {
        if (!enabled_) return S_FALSE;
        if (image.empty()) return E_INVALIDARG;
        const std::size_t incoming = image.byte_size();
        if (incoming > kMaxBytes) return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
        HistoryItem next;
        try {
            next.image = std::make_shared<const Image>(std::move(image));
        } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
        next.anchor = anchor;
        GetLocalTime(&next.time);
        while (size_ == items_.size() || bytes_ > kMaxBytes - incoming) {
            auto& oldest = items_[--size_];
            bytes_ -= oldest.image->byte_size();
            oldest = {};
        }
        for (std::size_t i = size_; i > 0; --i) items_[i] = std::move(items_[i - 1]);
        items_[0] = std::move(next);
        ++size_;
        bytes_ += incoming;
        return S_OK;
    }

    // bytes 只统计列表仍持有的图片像素，不计元数据或外部引用。
    std::size_t size() const noexcept { return size_; }
    std::size_t bytes() const noexcept { return bytes_; }

    // 下标 0 为最新记录，越界返回空指针。返回值借用到下次列表变更为止；
    // 需要跨菜单、对话框或异步操作使用时，调用方应先复制 HistoryItem 以持有图片。
    const HistoryItem* Get(std::size_t index) const noexcept {
        return index < size_ ? &items_[index] : nullptr;
    }

private:
    static constexpr std::size_t kMaxBytes = 128 * 1024 * 1024;
    std::array<HistoryItem, 10> items_{};
    std::size_t size_ = 0;
    std::size_t bytes_ = 0;
    bool enabled_ = false;
};

}  // namespace picolet
