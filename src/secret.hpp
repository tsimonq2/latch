#pragma once

#include "compiler.hpp"

#include <array>
#include <cstddef>
#include <cstring>
#include <string_view>

namespace latch {

// Fixed storage for a password. It never reallocates, and wipe() zeros the
// whole buffer, including bytes that used to be part of a shorter value.
class SecretBuffer {
public:
    static constexpr std::size_t capacity = 1024;

    SecretBuffer() = default;
    SecretBuffer(const SecretBuffer&) = delete;
    SecretBuffer& operator=(const SecretBuffer&) = delete;
    SecretBuffer(SecretBuffer&& other) noexcept { take(other); }
    SecretBuffer& operator=(SecretBuffer&& other) noexcept
    {
        if (this != &other) {
            wipe();
            take(other);
        }
        return *this;
    }
    ~SecretBuffer() { wipe(); }

    bool empty() const { return len_ == 0; }
    std::size_t size() const { return len_; }
    int codepoints() const { return codepoints_; }
    std::string_view view() const { return {data_.data(), len_}; }

    // False when the buffer cannot hold the whole sequence.
    bool append_utf8(std::string_view text);
    void pop_codepoint();
    void wipe();

private:
    void take(SecretBuffer& other);

    std::array<char, capacity> data_{};
    std::size_t len_ = 0;
    int codepoints_ = 0;
};

inline void SecretBuffer::take(SecretBuffer& other)
{
    len_ = other.len_;
    codepoints_ = other.codepoints_;
    if (len_ > 0) {
        std::memcpy(data_.data(), other.data_.data(), len_);
    }
    other.wipe();
}

inline void SecretBuffer::wipe()
{
    explicit_bzero(data_.data(), data_.size());
    len_ = 0;
    codepoints_ = 0;
}

inline bool SecretBuffer::append_utf8(std::string_view text)
{
    if (text.empty() || len_ + text.size() > capacity) {
        return false;
    }
    std::memcpy(data_.data() + len_, text.data(), text.size());
    len_ += text.size();
    for (unsigned char byte : text) {
        if ((byte & 0xc0) != 0x80) {
            ++codepoints_;
        }
    }
    return true;
}

inline void SecretBuffer::pop_codepoint()
{
    if (len_ == 0) {
        return;
    }
    do {
        --len_;
    } while (len_ > 0 && (static_cast<unsigned char>(data_[len_]) & 0xc0) == 0x80);
    explicit_bzero(data_.data() + len_, data_.size() - len_);
    if (codepoints_ > 0) {
        --codepoints_;
    }
}

} // namespace latch
