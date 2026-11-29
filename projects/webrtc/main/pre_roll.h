#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace motion {

// The caller supplies a fixed PSRAM pool. Each JPEG stays contiguous so the
// AVI writer can consume it directly, without a second JPEG allocation.
class PreRoll {
public:
    struct Frame { uint8_t *data; size_t size; int64_t time; };

    void reserve(uint8_t *memory, size_t capacity) {
        memory_ = memory;
        capacity_ = memory ? capacity : 0;
        clear();
    }
    bool available() const { return capacity_ != 0; }
    void clear() { count_ = head_ = next_ = 0; }

    void prune(int64_t time, uint16_t width, uint16_t height) {
        if (width_ != width || height_ != height) {
            clear();
            width_ = width;
            height_ = height;
        }
        while (count_ && front().time < time - 1000000) pop();
    }

    void push(const uint8_t *data, size_t size, int64_t time, uint16_t width, uint16_t height) {
        prune(time, width, height);
        if (!size || size > capacity_) return;
        if (next_ + size > capacity_) next_ = 0;
        // Evict a prefix if the destination overlaps frames in the ring.
        size_t evict = count_ == entries_.size() ? 1 : 0;
        for (size_t i = 0; i < count_; ++i) {
            const auto &entry = entries_[(head_ + i) % entries_.size()];
            if (entry.offset < next_ + size && next_ < entry.offset + entry.size) evict = i + 1;
        }
        for (size_t i = 0; i < evict; ++i) pop();
        memcpy(memory_ + next_, data, size);
        entries_[(head_ + count_) % entries_.size()] = {next_, size, time};
        ++count_;
        next_ += size;
    }

    Frame front() const {
        if (!count_) return {};
        const auto &entry = entries_[head_];
        return {memory_ + entry.offset, entry.size, entry.time};
    }
    void pop() {
        head_ = (head_ + 1) % entries_.size();
        --count_;
    }

private:
    struct Entry { size_t offset, size; int64_t time; };
    // More entries than a supported sensor produces in one second.
    std::array<Entry, 64> entries_{};
    uint8_t *memory_ = nullptr;
    size_t capacity_ = 0, count_ = 0, head_ = 0, next_ = 0;
    uint16_t width_ = 0, height_ = 0;
};

}  // namespace motion
