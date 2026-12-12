#pragma once

#include <picolet/win32.h>

#include <cstdint>
#include <filesystem>
#include <span>
#include <stdexcept>
#include <vector>

namespace sample {

// 读取测试生成的 PNG、GIF 原始字节，独立于生产编码器和本机区域设置。这里只接收小型样片，
// 按实际文件大小一次读取，任何错误或短读都会使验证失败，避免把两次读取失败当成内容相等。
inline std::vector<std::uint8_t> Read(const std::filesystem::path& path) {
    const auto raw = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (raw == INVALID_HANDLE_VALUE) throw std::runtime_error("无法打开测试输出");
    const picolet::KernelHandle file(raw);
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(raw, &length) || length.QuadPart <= 0 || length.QuadPart > MAXDWORD)
        throw std::runtime_error("测试输出文件大小异常");
    std::vector<std::uint8_t> data(length.LowPart);
    DWORD read{};
    if (!ReadFile(raw, data.data(), length.LowPart, &read, nullptr) || read != length.LowPart)
        throw std::runtime_error("未能读完整个测试文件");
    return data;
}

// 在专用测试目录创建新的二进制样片，拒绝覆盖现有文件。返回前关闭句柄，供后续清理及锁定测试使用。
inline void Create(const std::filesystem::path& path, std::span<const std::uint8_t> bytes) {
    const auto raw = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    if (raw == INVALID_HANDLE_VALUE) throw std::runtime_error("无法创建测试文件");
    const picolet::KernelHandle file(raw);
    DWORD written{};
    if (bytes.size() > MAXDWORD || !WriteFile(raw, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) ||
        written != bytes.size()) throw std::runtime_error("测试文件写入不完整");
}

}  // namespace sample
