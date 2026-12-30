#pragma once

#include "compiler.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <array>
#include <cstddef>
#include <cstring>
#include <string_view>

namespace latch {

// Fixed storage for a password. It never reallocates, attempts to keep its
// dedicated page out of swap and dumps, and wipe() zeros the whole buffer.
class SecretBuffer {
public:
    static constexpr std::size_t capacity = 1024;

    SecretBuffer() { init_storage(); }

    SecretBuffer(const SecretBuffer&) = delete;
    SecretBuffer& operator=(const SecretBuffer&) = delete;

    SecretBuffer(SecretBuffer&& other) noexcept
    {
        init_storage();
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

    ~SecretBuffer() { release(); }

    bool empty() const { return len_ == 0; }
    std::size_t size() const { return len_; }
    int codepoints() const { return codepoints_; }
    std::string_view view() const { return {buf(), len_}; }

    // False when the buffer cannot hold the whole sequence.
    bool append_utf8(std::string_view text);
    void pop_codepoint();
    void wipe();

private:
    char* buf() { return mapped_ != nullptr ? mapped_ : fallback_.data(); }
    const char* buf() const { return mapped_ != nullptr ? mapped_ : fallback_.data(); }

    void init_storage() noexcept
    {
        const long page = sysconf(_SC_PAGESIZE);
        const std::size_t map_size = page > 0 && static_cast<std::size_t>(page) >= capacity
                                         ? static_cast<std::size_t>(page)
                                         : capacity;
        void* mapped = mmap(nullptr, map_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapped != MAP_FAILED) {
            mapped_ = static_cast<char*>(mapped);
            mapped_size_ = map_size;
            (void)madvise(mapped_, mapped_size_, MADV_DONTDUMP);
            locked_ = (mlock(mapped_, mapped_size_) == 0);
            explicit_bzero(mapped_, mapped_size_);
        } else {
            explicit_bzero(fallback_.data(), fallback_.size());
        }
    }

    void take(SecretBuffer& other) noexcept
    {
        len_ = other.len_;
        codepoints_ = other.codepoints_;
        if (len_ > 0) {
            std::memcpy(buf(), other.buf(), len_);
        }
        other.wipe();
    }

    void release() noexcept
    {
        wipe();
        if (mapped_ != nullptr) {
            if (locked_) {
                (void)munlock(mapped_, mapped_size_);
                locked_ = false;
            }
            (void)munmap(mapped_, mapped_size_);
            mapped_ = nullptr;
            mapped_size_ = 0;
        }
    }

    char* mapped_ = nullptr;
    std::size_t mapped_size_ = 0;
    bool locked_ = false;
    std::array<char, capacity> fallback_{};
    std::size_t len_ = 0;
    int codepoints_ = 0;
};

inline void SecretBuffer::wipe()
{
    if (mapped_ != nullptr) {
        explicit_bzero(mapped_, mapped_size_);
    } else {
        explicit_bzero(fallback_.data(), fallback_.size());
    }
    len_ = 0;
    codepoints_ = 0;
}

inline bool SecretBuffer::append_utf8(std::string_view text)
{
    if (text.empty() || len_ + text.size() > capacity) {
        return false;
    }
    std::memcpy(buf() + len_, text.data(), text.size());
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
    char* data = buf();
    do {
        --len_;
    } while (len_ > 0 && (static_cast<unsigned char>(data[len_]) & 0xc0) == 0x80);
    explicit_bzero(data + len_, capacity - len_);
    if (codepoints_ > 0) {
        --codepoints_;
    }
}

} // namespace latch
