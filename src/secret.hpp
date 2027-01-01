// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#pragma once

#include "compiler.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string_view>

namespace latch {

// Fixed storage for a password. It never reallocates, and wipe() zeros the
// whole buffer, including bytes that used to be part of a shorter value.
class SecretBuffer {
public:
    static constexpr std::size_t capacity = 1024;

    SecretBuffer() { map_pages(); }
    SecretBuffer(const SecretBuffer&) = delete;
    SecretBuffer& operator=(const SecretBuffer&) = delete;
    SecretBuffer(SecretBuffer&& other) noexcept
    {
        map_pages();
        take(other);
    }
    SecretBuffer& operator=(SecretBuffer&& other) noexcept
    {
        if (this != &other) {
            wipe();
            take(other);
        }
        return *this;
    }
    ~SecretBuffer()
    {
        wipe();
        if (mapped_ > 0) {
            // This also ends the page lock.
            (void)munmap(data_, mapped_);
        }
    }

    bool empty() const { return len_ == 0; }
    std::size_t size() const { return len_; }
    int codepoints() const { return codepoints_; }
    std::string_view view() const { return {data_, len_}; }

    // False when the buffer cannot hold the whole sequence.
    bool append_utf8(std::string_view text);
    void pop_codepoint();
    void wipe();

private:
    void take(SecretBuffer& other);
    void map_pages();

    // Page locks do not nest. Each buffer has its own mapping, so that the end
    // of one cannot unlock a page that another still uses, whatever the page
    // size is. The array is used only when the mapping fails.
    std::array<char, capacity> fallback_{};
    char* data_ = fallback_.data();
    std::size_t mapped_ = 0;
    std::size_t len_ = 0;
    int codepoints_ = 0;
};

inline void SecretBuffer::map_pages()
{
    const long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) {
        return;
    }
    const auto unit = static_cast<std::size_t>(page);
    const std::size_t bytes = (capacity + unit - 1) / unit * unit;
    void* pages = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pages == MAP_FAILED) {
        return;
    }
    data_ = static_cast<char*>(pages);
    mapped_ = bytes;
    (void)madvise(data_, mapped_, MADV_DONTDUMP);
    if (mlock(data_, mapped_) != 0) {
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true)) {
            std::fprintf(stderr, "latch: mlock failed: %s\n", std::strerror(errno));
        }
    }
}

inline void SecretBuffer::take(SecretBuffer& other)
{
    len_ = other.len_;
    codepoints_ = other.codepoints_;
    if (len_ > 0) {
        std::memcpy(data_, other.data_, len_);
    }
    other.wipe();
}

inline void SecretBuffer::wipe()
{
    explicit_bzero(data_, capacity);
    len_ = 0;
    codepoints_ = 0;
}

inline bool SecretBuffer::append_utf8(std::string_view text)
{
    if (text.empty() || len_ + text.size() > capacity) {
        return false;
    }
    std::memcpy(data_ + len_, text.data(), text.size());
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
    explicit_bzero(data_ + len_, capacity - len_);
    if (codepoints_ > 0) {
        --codepoints_;
    }
}

} // namespace latch
