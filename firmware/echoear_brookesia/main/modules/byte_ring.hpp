// A queue of bytes in memory that somebody else owns, for sound on its way in or out.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

class ByteRing {
public:
    ByteRing(uint8_t *memory, size_t capacity): memory_(memory), capacity_(capacity) {}

    // Returns how much fitted.
    size_t push(const uint8_t *data, size_t size)
    {
        const size_t count = std::min(size, space());
        const size_t end = (start_ + size_) % capacity_;
        const size_t part = std::min(count, capacity_ - end);
        std::memcpy(memory_ + end, data, part);
        std::memcpy(memory_, data + part, count - part);
        size_ += count;
        return count;
    }

    // Returns how much there was.
    size_t pop(uint8_t *out, size_t max)
    {
        const size_t count = std::min(max, size_);
        const size_t part = std::min(count, capacity_ - start_);
        std::memcpy(out, memory_ + start_, part);
        std::memcpy(out + part, memory_, count - part);
        start_ = (start_ + count) % capacity_;
        size_ -= count;
        return count;
    }

    void clear()
    {
        start_ = size_ = 0;
    }

    size_t size() const
    {
        return size_;
    }

    size_t space() const
    {
        return capacity_ - size_;
    }

private:
    uint8_t *memory_;
    size_t capacity_;
    size_t start_ = 0;
    size_t size_ = 0;
};
