#pragma once
// The recorder's list of clips on the SD card, free of ESP-IDF so host tests
// can compile it. Clips are stored as REC/YYYYMMDD/HHMMSS[A-Z].AVI.
//
// A card with thousands of clips takes a few hundred milliseconds to scan, and
// one std::string per name lands in internal RAM (allocations under 512 bytes
// stay internal), which Wi-Fi needs. So the recorder scans the card once per
// mount into this packed, sorted list, keeps it in step as clips are created
// and deleted, and caches each finished clip's header details the first time
// a viewer asks for them.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace motion {

struct ClipEntry {
    uint32_t day = 0;  // YYYYMMDD
    uint32_t key = 0;  // HHMMSS * 32 + suffix (0, or 1-26 for A-Z): sorts like the names.
    // Header details, valid when `known`; a finished clip never changes.
    uint32_t size = 0, frames = 0, duration_ms = 0;
    uint16_t width = 0, height = 0;
    bool known = false, complete = false;
    bool operator<(const ClipEntry &other) const { return day != other.day ? day < other.day : key < other.key; }
    bool same_clip(const ClipEntry &other) const { return day == other.day && key == other.key; }
};

namespace clip_detail {
inline bool digits(const char *text, int count, uint32_t &value) {
    value = 0;
    for (int i = 0; i < count; ++i) {
        if (text[i] < '0' || text[i] > '9') return false;
        value = value * 10 + uint32_t(text[i] - '0');
    }
    return true;
}
inline bool avi_extension(const char *text) {
    return text[0] == '.' && (text[1] | 0x20) == 'a' && (text[2] | 0x20) == 'v' && (text[3] | 0x20) == 'i' && !text[4];
}
}  // namespace clip_detail

// A day folder's name, YYYYMMDD.
inline bool parse_clip_day(const char *name, uint32_t &day) {
    return strlen(name) == 8 && clip_detail::digits(name, 8, day);
}

// A file in a day folder: HHMMSS.AVI or HHMMSS[A-Z].AVI.
inline bool parse_clip_file(uint32_t day, const char *file, ClipEntry &out) {
    const size_t length = strlen(file);
    uint32_t clock;
    if ((length != 10 && length != 11) || !clip_detail::digits(file, 6, clock)) return false;
    uint32_t suffix = 0;
    if (length == 11) {
        if (file[6] < 'A' || file[6] > 'Z') return false;
        suffix = uint32_t(file[6] - 'A' + 1);
    }
    if (!clip_detail::avi_extension(file + length - 4)) return false;
    out = ClipEntry{};
    out.day = day;
    out.key = clock * 32 + suffix;
    return true;
}

// A viewer's clip name: YYYYMMDD/HHMMSS[A-Z].AVI.
inline bool parse_clip_name(const char *name, ClipEntry &out) {
    if (!name || strlen(name) < 9 || strlen(name) > 20 || name[8] != '/') return false;
    char day[9];
    memcpy(day, name, 8);
    day[8] = 0;
    uint32_t value;
    return parse_clip_day(day, value) && parse_clip_file(value, name + 9, out);
}

// Writes "YYYYMMDD/HHMMSS[A-Z].AVI" (20 characters for any valid clip).
inline void clip_name(const ClipEntry &clip, char (&out)[32]) {
    const uint32_t clock = clip.key / 32, suffix = clip.key % 32;
    if (suffix) snprintf(out, sizeof(out), "%08lu/%06lu%c.AVI", (unsigned long)clip.day, (unsigned long)clock, char('A' + suffix - 1));
    else snprintf(out, sizeof(out), "%08lu/%06lu.AVI", (unsigned long)clip.day, (unsigned long)clock);
}

// Sorted, unique clips, oldest first.
template <class Allocator = std::allocator<ClipEntry>>
class ClipIndex {
public:
    using Entries = std::vector<ClipEntry, Allocator>;
    bool valid() const { return valid_; }
    void invalidate() { entries_.clear(); entries_.shrink_to_fit(); valid_ = false; }
    // After a scan appended clips in any order.
    void finish_scan() {
        std::sort(entries_.begin(), entries_.end());
        entries_.erase(std::unique(entries_.begin(), entries_.end(),
                                   [](const ClipEntry &a, const ClipEntry &b) { return a.same_clip(b); }),
                       entries_.end());
        valid_ = true;
    }
    void append_scanned(const ClipEntry &clip) { entries_.push_back(clip); }
    void add(const ClipEntry &clip) {
        if (!valid_) return;  // The next scan finds it.
        auto at = std::lower_bound(entries_.begin(), entries_.end(), clip);
        if (at == entries_.end() || !at->same_clip(clip)) entries_.insert(at, clip);
    }
    void remove(const ClipEntry &clip) {
        auto at = std::lower_bound(entries_.begin(), entries_.end(), clip);
        if (at != entries_.end() && at->same_clip(clip)) entries_.erase(at);
    }
    ClipEntry *find(const ClipEntry &clip) {
        auto at = std::lower_bound(entries_.begin(), entries_.end(), clip);
        return at != entries_.end() && at->same_clip(clip) ? &*at : nullptr;
    }
    size_t size() const { return entries_.size(); }
    // Newest first: newest(0) is the latest clip.
    ClipEntry &newest(size_t index) { return entries_[entries_.size() - 1 - index]; }
    const Entries &oldest_first() const { return entries_; }

private:
    Entries entries_;
    bool valid_ = false;
};

}  // namespace motion
