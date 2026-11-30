#include "diagnostics.h"
#include "recorder.h"
#include "motion_detector.h"
#include "avi_writer.h"
#include "clip_index.h"
#include "pre_roll.h"
#include "recording_thumbnail.h"
#include "sd_card.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <string>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {
constexpr char TAG[] = "recorder";
constexpr char kFolder[] = "/sdcard/REC";
constexpr int kPage = 25;
constexpr int kIndexPage = 200;  // About 4 KB of names per message.
constexpr int64_t kSecond = 1000000;
#if CONFIG_IDF_TARGET_ESP32
constexpr size_t kStaging = 8 * 1024;  // Internal RAM is scarce on the original ESP32.
#else
constexpr size_t kStaging = 16 * 1024;
#endif

struct Frame {
    uint8_t *data;
    uint32_t length;
    uint16_t width, height;
    int64_t time;
    uint32_t manual_id;  // Zero for motion-triggered recording.
};

QueueHandle_t queue;
QueueHandle_t thumbnail_requests, thumbnail_replies;
SemaphoreHandle_t sd_lock;   // Serializes mount changes with list/delete/open.
SemaphoreHandle_t state_lock;
SemaphoreHandle_t pre_roll_lock;  // Held by the recorder while draining to SD.
motion::PreRoll pre_roll;
std::atomic<size_t> buffered{0};
size_t budget = 0;
// Shared state, guarded by state_lock.
std::string active_clip, last_error, format_result;
// Set by viewers, handled by the recorder task, which owns mounting.
std::atomic<bool> format_requested{false};
std::atomic<bool> motion_capture{false};
std::atomic<bool> media_paused{false}, pause_acknowledged{false};
std::atomic<ManualRecording> manual_state{ManualRecording::idle};
std::atomic<uint32_t> manual_id{0};
int64_t clip_started = 0;
uint32_t clip_frames = 0;

// Keeps the clip index in PSRAM; small allocations would otherwise use internal RAM.
template <class T> struct PsramAllocator {
    using value_type = T;
    PsramAllocator() = default;
    template <class U> PsramAllocator(const PsramAllocator<U> &) {}
    T *allocate(size_t count) {
        void *memory = heap_caps_malloc(count * sizeof(T), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!memory) memory = heap_caps_malloc(count * sizeof(T), MALLOC_CAP_8BIT);
        if (!memory) abort();
        return static_cast<T *>(memory);
    }
    void deallocate(T *memory, size_t) { heap_caps_free(memory); }
    template <class U> bool operator==(const PsramAllocator<U> &) const { return true; }
    template <class U> bool operator!=(const PsramAllocator<U> &) const { return false; }
};
// Every clip on the mounted card; guarded by sd_lock. Scanned once per mount
// (see clip_index.h), then kept in step as clips are created and deleted.
motion::ClipIndex<PsramAllocator<motion::ClipEntry>> clips;

struct Guard {
    explicit Guard(SemaphoreHandle_t handle) : handle_(handle) { xSemaphoreTakeRecursive(handle_, portMAX_DELAY); }
    ~Guard() { xSemaphoreGiveRecursive(handle_); }
    SemaphoreHandle_t handle_;
};

void release(Frame &frame) {
    heap_caps_free(frame.data);
    buffered -= frame.length;
    frame.data = nullptr;
}



void set_error(const char *message) {
    Guard guard(state_lock);
    if (message && last_error != message) diagnostic_event("error", message);
    last_error = message ? message : "";
}

bool digits(const char *text, int count) {
    for (int i = 0; i < count; ++i) if (!isdigit(static_cast<unsigned char>(text[i]))) return false;
    return true;
}
bool is_clip(const char *name) {
    const size_t length = strlen(name);
    if (length != 10 && length != 11) return false;
    if (!digits(name, 6)) return false;
    if (length == 11 && !(name[6] >= 'A' && name[6] <= 'Z')) return false;
    return !strcasecmp(name + length - 4, ".AVI");
}
// Names viewers may request: YYYYMMDD/HHMMSS[A-Z].AVI
bool valid_name(const char *name) {
    // The length check comes first: a viewer can send any string.
    return name && strlen(name) > 9 && strlen(name) <= 20 && name[8] == '/' && digits(name, 8) && is_clip(name + 9);
}

struct ThumbnailRequest {
    int id;
    char name[21];
};

std::string thumbnail_path(const std::string &clip_path, const char *extension) {
    return clip_path.substr(0, clip_path.size() - 4) + extension;
}

void remove_thumbnail(const std::string &clip_path) {
    unlink(thumbnail_path(clip_path, ".JPG").c_str());
    unlink(thumbnail_path(clip_path, ".TMP").c_str());
}

void save_thumbnail(const std::string &clip_path, const uint8_t *data, size_t length) {
    const auto temporary = thumbnail_path(clip_path, ".TMP");
    const int fd = open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    const bool written = write(fd, data, length) == ssize_t(length) && fsync(fd) == 0;
    const int result = close(fd);
    if (!written || result != 0 || rename(temporary.c_str(), thumbnail_path(clip_path, ".JPG").c_str()) != 0)
        unlink(temporary.c_str());
}

using ThumbnailBuffer = std::unique_ptr<uint8_t, decltype(&heap_caps_free)>;
ThumbnailBuffer allocate_thumbnail(size_t size) {
    return ThumbnailBuffer(static_cast<uint8_t *>(heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)),
                           heap_caps_free);
}

size_t load_thumbnail(const char *name, uint8_t *data) {
    Guard sd(sd_lock);
    if (format_requested || sd_card::state() != sd_card::State::mounted) return 0;
    { Guard guard(state_lock); if (active_clip == name) return 0; }
    const std::string clip_path = std::string(kFolder) + "/" + name;
    struct stat info;
    if (stat(clip_path.c_str(), &info) != 0) return 0;
    const int fd = open(thumbnail_path(clip_path, ".JPG").c_str(), O_RDONLY);
    if (fd < 0) return 0;
    const bool valid = fstat(fd, &info) == 0 && info.st_size >= 4 &&
        size_t(info.st_size) <= motion::kThumbnailBytes && read(fd, data, info.st_size) == info.st_size &&
        data[0] == 0xff && data[1] == 0xd8 && data[info.st_size - 2] == 0xff && data[info.st_size - 1] == 0xd9;
    close(fd);
    return valid ? size_t(info.st_size) : 0;
}

cJSON *thumbnail_reply(int id, const char *name) {
    cJSON *reply = cJSON_CreateObject();
    cJSON_AddStringToObject(reply, "type", "recording_thumbnail");
    cJSON_AddNumberToObject(reply, "id", id);
    cJSON_AddStringToObject(reply, "name", name);
    return reply;
}

void service_thumbnail() {
    ThumbnailRequest request;
    if (xQueueReceive(thumbnail_requests, &request, 0) != pdTRUE) return;
    cJSON *reply = thumbnail_reply(request.id, request.name);
    auto data = allocate_thumbnail(motion::kThumbnailBytes);
    const size_t size = data ? load_thumbnail(request.name, data.get()) : 0;
    if (size) {
        const size_t capacity = 4 * ((size + 2) / 3) + 1;
        auto encoded = allocate_thumbnail(capacity);
        size_t length;
        if (encoded && mbedtls_base64_encode(encoded.get(), capacity, &length, data.get(), size) == 0)
            cJSON_AddStringToObject(reply, "jpeg", reinterpret_cast<const char *>(encoded.get()));
    }
    if (xQueueSend(thumbnail_replies, &reply, 0) != pdTRUE) cJSON_Delete(reply);
}

// The card's clips, scanned on first use after a mount. Call with sd_lock held.
decltype(clips) &card_clips() {
    if (clips.valid() || sd_card::state() != sd_card::State::mounted) return clips;
    const int64_t started = esp_timer_get_time();
    if (DIR *root = opendir(kFolder)) {
        std::vector<uint32_t, PsramAllocator<uint32_t>> days;
        while (dirent *entry = readdir(root)) {
            uint32_t day;
            if (motion::parse_clip_day(entry->d_name, day)) days.push_back(day);
        }
        closedir(root);
        char folder[32];
        for (const uint32_t day : days) {
            snprintf(folder, sizeof(folder), "%s/%08lu", kFolder, (unsigned long)day);
            if (DIR *dir = opendir(folder)) {
                while (dirent *entry = readdir(dir)) {
                    motion::ClipEntry clip;
                    if (motion::parse_clip_file(day, entry->d_name, clip)) clips.append_scanned(clip);
                }
                closedir(dir);
            }
        }
    }
    clips.finish_scan();
    ESP_LOGI(TAG, "Indexed %u clips in %lld ms", unsigned(clips.size()), (esp_timer_get_time() - started) / 1000);
    return clips;
}

bool remove_clip(const std::string &name) {
    const std::string path = std::string(kFolder) + "/" + name;
    if (unlink(path.c_str()) != 0) return false;
    remove_thumbnail(path);
    rmdir((std::string(kFolder) + "/" + name.substr(0, 8)).c_str());  // Only succeeds once empty.
    motion::ClipEntry clip;
    if (motion::parse_clip_name(name.c_str(), clip)) clips.remove(clip);
    return true;
}

// Keeps at least 1/50 of the card (64 MB minimum) free, deleting the oldest
// finished clips when allowed. Returns false when the card stays full.
bool ensure_space(bool overwrite) {
    uint64_t total = 0, free = 0;
    if (!sd_card::space(total, free)) return false;
    const uint64_t reserve = std::max<uint64_t>(64ull << 20, total / 50);
    if (free >= reserve) return true;
    if (!overwrite) return false;
    std::string active;
    { Guard guard(state_lock); active = active_clip; }
    // Oldest first; a clip that cannot be deleted is skipped.
    for (size_t index = 0; index < card_clips().size();) {
        char name[32];
        motion::clip_name(clips.oldest_first()[index], name);
        if (active == name || !remove_clip(name)) { ++index; continue; }
        diagnostic_event("warning", "SD space low; oldest recording deleted");
        ESP_LOGI(TAG, "Card full: deleted oldest clip %s", name);
        if (!sd_card::space(total, free) || free >= reserve) return free >= reserve;
    }
    return false;
}

class Clip {
public:
    bool open(const Frame &first, bool overwrite) {
        Guard sd(sd_lock);
        if (!ensure_space(overwrite)) { set_error(overwrite ? "SD card full" : "SD card full; recording paused"); return false; }
        staging_ = static_cast<uint8_t *>(heap_caps_malloc(kStaging, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
        if (!staging_) { set_error("Not enough memory to record"); return false; }
        // Name the clip after its first frame's wall-clock time (UTC).
        const time_t start = time(nullptr) - time_t((esp_timer_get_time() - first.time) / kSecond);
        tm utc{};
        gmtime_r(&start, &utc);
        char day[16], path[48];
        strftime(day, sizeof(day), "%Y%m%d", &utc);
        mkdir(kFolder, 0775);
        snprintf(path, sizeof(path), "%s/%s", kFolder, day);
        mkdir(path, 0775);
        char clock[8];
        strftime(clock, sizeof(clock), "%H%M%S", &utc);
        struct stat info;
        name_.clear();
        for (char suffix = 0; suffix <= 'Z'; suffix = suffix ? suffix + 1 : 'A') {
            snprintf(path, sizeof(path), "%s/%s/%s%.1s.AVI", kFolder, day, clock, suffix ? &suffix : "");
            if (stat(path, &info) != 0) { name_ = path + strlen(kFolder) + 1; break; }
        }
        if (name_.empty() || !avi_.open(path, first.width, first.height, staging_, kStaging)) {
            heap_caps_free(staging_); staging_ = nullptr;
            set_error("Cannot create a file on the SD card");
            return false;
        }
        remove_thumbnail(path);
        motion::ClipEntry entry;
        if (motion::parse_clip_name(name_.c_str(), entry)) card_clips().add(entry);
        first_ = last_ = first.time;
        last_sync_ = last_space_check_ = esp_timer_get_time();
        {
            Guard guard(state_lock);
            active_clip = name_; clip_started = first.time; clip_frames = 0; last_error.clear();
        }
        diagnostic_eventf("info", "Recording started: %ux%u", unsigned(first.width), unsigned(first.height));
        ESP_LOGI(TAG, "Recording %s at %ux%u", name_.c_str(), first.width, first.height);
        return true;
    }
    bool is_open() const { return avi_.is_open(); }
    void thumbnail(const Frame &frame) const {
        auto data = allocate_thumbnail(motion::kThumbnailBytes);
        const size_t size = data ? motion::make_thumbnail(frame.data, frame.length, data.get()) : 0;
        if (!size) return;
        Guard sd(sd_lock);
        save_thumbnail(std::string(kFolder) + "/" + name_, data.get(), size);
    }
    bool matches(const Frame &frame) const { return frame.width == avi_.width() && frame.height == avi_.height(); }
    int64_t started() const { return first_; }
    bool write(const Frame &frame, bool overwrite) {
        if (!avi_.add_frame(frame.data, frame.length)) return false;
        last_ = frame.time;
        { Guard guard(state_lock); clip_frames = avi_.frames(); }
        const int64_t now = esp_timer_get_time();
        // Make data durable regularly, so a power cut loses only seconds.
        if (now - last_sync_ > 3 * kSecond) {
            last_sync_ = now;
            if (!avi_.sync()) return false;
        }
        if (now - last_space_check_ > 10 * kSecond) {
            last_space_check_ = now;
            Guard sd(sd_lock);
            if (!ensure_space(overwrite)) { set_error("SD card full"); close(); }
        }
        return true;
    }
    void close() {
        if (!avi_.is_open()) return;
        const uint32_t frames = avi_.frames();
        // Spread the measured span over the frame count; frame times mark starts.
        const uint64_t span = frames > 1 ? uint64_t(last_ - first_) * frames / (frames - 1) : kSecond / 10;
        const bool ok = avi_.close(span);
        diagnostic_eventf(ok ? "info" : "error", "Recording closed: %lu frames; %.1f s; success=%d", (unsigned long)frames, span / 1e6, int(ok));
        ESP_LOGI(TAG, "Closed %s: %lu frames, %.1f s%s", name_.c_str(), (unsigned long)frames, span / 1e6, ok ? "" : " (write error)");
        if (!ok) set_error("Could not finalize the recording on the SD card");
        finish();
    }
    void abort() {
        avi_.abort();
        finish();
    }

private:
    void finish() {
        heap_caps_free(staging_); staging_ = nullptr;
        Guard guard(state_lock);
        active_clip.clear(); clip_frames = 0;
    }
    motion::AviWriter avi_;
    uint8_t *staging_ = nullptr;
    std::string name_;
    int64_t first_ = 0, last_ = 0, last_sync_ = 0, last_space_check_ = 0;
};

void record(void *) {
    Clip clip;
    int64_t next_mount = 0, next_check = 0, retry_open = 0;
    uint32_t session = 0;
    const auto finish_manual = [&] {
        clip.close();
        session = 0;
        manual_state = ManualRecording::idle;
    };
    for (;;) {
        Frame frame;
        const bool received = xQueueReceive(queue, &frame, pdMS_TO_TICKS(200)) == pdTRUE;
        if (!received || !uxQueueMessagesWaiting(queue)) service_thumbnail();
        if (media_paused) {
            if (received) release(frame);
            clip.close();
            Frame queued;
            while (xQueueReceive(queue, &queued, 0) == pdTRUE) release(queued);
            { Guard guard(pre_roll_lock); pre_roll.clear(); }
            pause_acknowledged = true;
            continue;
        }
        pause_acknowledged = false;
        const auto mode = manual_state.load();
        const uint32_t current_session = mode == ManualRecording::idle ? 0 : manual_id.load();
        if (current_session != session) {
            clip.close();
            session = current_session;
            retry_open = 0;
            if (session) { Guard guard(pre_roll_lock); pre_roll.clear(); }
        }
        const int64_t now = esp_timer_get_time();
        const MotionSettings s = motion_settings();
        if (format_requested) {
            if (received) release(frame);
            // Close files first; frames captured meanwhile are dropped.
            clip.close();
            { Guard guard(pre_roll_lock); pre_roll.clear(); }
            esp_err_t err;
            {
                Guard sd(sd_lock);
                err = sd_card::format();
                clips.invalidate();
            }
            {
                Guard guard(state_lock);
                format_result = err == ESP_OK ? "SD card formatted" : std::string("Format failed: ") + esp_err_to_name(err);
                if (err == ESP_OK) last_error.clear();
            }
            format_requested = false;
            next_mount = esp_timer_get_time() + 10 * kSecond;
            continue;
        }
        // There is no card-detect pin. A card removed or reseated while mounted
        // keeps the old volume and fails every read, so probe it while no clip
        // is open; an open clip finds out from its next write.
        if (sd_card::state() == sd_card::State::mounted && !clip.is_open() && now >= next_check) {
            next_check = now + 2 * kSecond;
            Guard sd(sd_lock);
            if (!sd_card::check()) { next_mount = now; clips.invalidate(); }  // Remount as soon as a card answers.
        }
        const sd_card::State state = sd_card::state();
        if (state != sd_card::State::mounted && state != sd_card::State::unsupported && state != sd_card::State::formatting && now >= next_mount) {
            Guard sd(sd_lock);
            sd_card::mount();
            clips.invalidate();  // Possibly another card: scan it on first use.
            // A live-inserted card should appear within a few seconds.
            next_mount = now + 3 * kSecond;
        }
        const bool wanted = (session || (s.enabled && s.record)) && sd_card::state() == sd_card::State::mounted;
        if (!wanted) {
            if (received) release(frame);
            { Guard guard(pre_roll_lock); pre_roll.clear(); }
            if (session) {
                set_error("SD card unavailable; manual recording stopped");
                finish_manual();
            } else {
                clip.close();
            }
            continue;
        }
        if (received) {
            if (frame.manual_id == session && (session || now >= retry_open)) {
                if (clip.is_open() && !clip.matches(frame)) clip.close();
                bool opened = clip.is_open(), written = true;
                const bool new_clip = !opened;
                if (!opened && !session) {
                    Guard guard(pre_roll_lock);
                    pre_roll.prune(frame.time, frame.width, frame.height);
                    auto buffered_frame = pre_roll.front();
                    const bool has_prefix = buffered_frame.data && buffered_frame.time < frame.time;
                    const Frame first = has_prefix
                        ? Frame{buffered_frame.data, uint32_t(buffered_frame.size), frame.width, frame.height, buffered_frame.time, 0}
                        : frame;
                    opened = clip.open(first, s.overwrite_oldest);
                    while (clip.is_open() && written && buffered_frame.data && buffered_frame.time < frame.time) {
                        const Frame prefix{buffered_frame.data, uint32_t(buffered_frame.size), frame.width, frame.height,
                                           buffered_frame.time, 0};
                        written = clip.write(prefix, s.overwrite_oldest);
                        pre_roll.pop();
                        buffered_frame = pre_roll.front();
                    }
                } else if (!opened) {
                    opened = clip.open(frame, s.overwrite_oldest);
                }
                if (!opened) {
                    if (session) finish_manual();
                    else retry_open = now + 10 * kSecond;
                } else if (!written || (clip.is_open() && !clip.write(frame, s.overwrite_oldest))) {
                    ESP_LOGE(TAG, "SD write failed; unmounting card");
                    clip.abort();
                    set_error("SD card write failed");
                    { Guard sd(sd_lock); sd_card::unmount(sd_card::State::error); }
                    if (session) finish_manual();
                } else if (!clip.is_open() && session) {
                    finish_manual();
                } else if (new_clip && clip.is_open()) {
                    // This frame came from the write queue, after the trigger.
                    // The older frames drained from pre-roll are not previews.
                    clip.thumbnail(frame);
                }
            }
            release(frame);
        }
        if (session && mode == ManualRecording::stopping && !uxQueueMessagesWaiting(queue)) {
            finish_manual();
        }
        if (clip.is_open() && ((!session && !motion_capture && !uxQueueMessagesWaiting(queue)) ||
                               now - clip.started() > int64_t(s.max_clip_seconds) * kSecond)) {
            clip.close();
        }
    }
}

void add_card(cJSON *object) {
    cJSON *card = cJSON_AddObjectToObject(object, "sd");
    cJSON_AddStringToObject(card, "state", sd_card::state_name());
    uint64_t total = 0, free = 0;
    if (sd_card::space(total, free)) {
        cJSON_AddNumberToObject(card, "total_mb", double(total >> 20));
        cJSON_AddNumberToObject(card, "free_mb", double(free >> 20));
    }
}

void add_manual_state(cJSON *object) {
    const auto state = manual_state.load();
    cJSON_AddStringToObject(object, "manual_recording",
        state == ManualRecording::active ? "active" : state == ManualRecording::stopping ? "stopping" : "idle");
}
}  // namespace

void recorder_start() {
    queue = xQueueCreate(48, sizeof(Frame));
    thumbnail_requests = xQueueCreate(1, sizeof(ThumbnailRequest));
    thumbnail_replies = xQueueCreate(1, sizeof(cJSON *));
    sd_lock = xSemaphoreCreateRecursiveMutex();
    state_lock = xSemaphoreCreateRecursiveMutex();
    pre_roll_lock = xSemaphoreCreateRecursiveMutex();
    ESP_ERROR_CHECK(queue && thumbnail_requests && thumbnail_replies && sd_lock && state_lock && pre_roll_lock
        ? ESP_OK : ESP_ERR_NO_MEM);
    budget = std::clamp<size_t>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 4, 512 * 1024, 3 * 1024 * 1024);
    {
        Guard sd(sd_lock);
        sd_card::mount();  // Optional: without a card, motion is signalled but not recorded.
    }
    // PSRAM stack: internal RAM is kept for Wi-Fi, DMA and motion analysis.
    // The task only touches the SD card, never flash; the SD driver bounces
    // non-DMA buffers through internal RAM.
    if (xTaskCreatePinnedToCoreWithCaps(record, "recorder", 6144, nullptr, 4, nullptr, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS)
        ESP_ERROR_CHECK(ESP_ERR_NO_MEM);
}

void recorder_prepare_pre_roll() {
    static bool attempted = false;
    if (attempted) return;
    attempted = true;
    // Use the ordinary PSRAM heap so this works on the original ESP32 too,
    // where some chips have more PSRAM than the heap can address.
    const size_t bytes = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) * motion_config::pre_roll_psram_percent / 100;
    if (!bytes) return;
    auto *memory = static_cast<uint8_t *>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!memory) {
        ESP_LOGW(TAG, "Could not reserve %u bytes of PSRAM for pre-roll", unsigned(bytes));
        return;
    }
    Guard guard(pre_roll_lock);
    pre_roll.reserve(memory, bytes);
    budget = std::min(budget, heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 2);
    ESP_LOGI(TAG, "Reserved %u bytes of PSRAM for pre-roll", unsigned(bytes));
}


bool recorder_available() { return sd_card::state() == sd_card::State::mounted && !format_requested; }

void recorder_set_motion_capture(bool active) { motion_capture = active; }

// No rate cap: recording takes every frame the camera delivers while the PSRAM
// write queue has room. When the card writes slower than the camera captures,
// frames are skipped until the queue drains.
bool recorder_frame_due(const MotionSettings &s, int64_t) {
    return s.enabled && s.record && recorder_available() &&
        (motion_capture ? buffered < budget : pre_roll.available());
}

static void queue_frame(const camera_fb_t *frame, int64_t now, uint32_t session) {
    if (frame->format != PIXFORMAT_JPEG || buffered + frame->len > budget) return;
    auto *data = static_cast<uint8_t *>(heap_caps_malloc(frame->len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!data) return;
    memcpy(data, frame->buf, frame->len);
    Frame copy{data, uint32_t(frame->len),
               uint16_t(frame->width), uint16_t(frame->height), now, session};
    buffered += copy.length;
    if (xQueueSend(queue, &copy, 0) != pdTRUE) release(copy);
}

void recorder_feed(const camera_fb_t *frame, const MotionSettings &s) {
    const int64_t now = esp_timer_get_time();
    if (!recorder_frame_due(s, now)) return;
    if (motion_capture) { queue_frame(frame, now, 0); return; }
    // A slow SD card must never stall the capture worker.
    if (frame->format == PIXFORMAT_JPEG && xSemaphoreTakeRecursive(pre_roll_lock, 0) == pdTRUE) {
        pre_roll.push(frame->buf, frame->len, now, frame->width, frame->height);
        xSemaphoreGiveRecursive(pre_roll_lock);
    }
}

ManualRecording recorder_manual_state() { return manual_state.load(); }

const char *recorder_set_manual(bool start) {
    if (!start) {
        auto expected = ManualRecording::active;
        manual_state.compare_exchange_strong(expected, ManualRecording::stopping);
        return nullptr;
    }
    if (manual_state != ManualRecording::idle) return "A manual recording is already active or finishing";
    if (format_requested) return "Wait until the SD card finishes formatting";
    switch (sd_card::state()) {
        case sd_card::State::unsupported: return "This board has no SD card slot";
        case sd_card::State::absent: return "No SD card inserted";
        case sd_card::State::formatting: return "Wait until the SD card finishes formatting";
        case sd_card::State::error: return "SD card unavailable";
        case sd_card::State::mounted: break;
    }
    set_error(nullptr);
    if (++manual_id == 0) ++manual_id;
    manual_state = ManualRecording::active;
    return nullptr;
}

static bool manual_frame_due() {
    return manual_state == ManualRecording::active && sd_card::state() == sd_card::State::mounted &&
           buffered < budget;
}

bool recorder_manual_frame_due() { return manual_frame_due(); }

void recorder_manual_feed(const camera_fb_t *frame) {
    if (manual_frame_due()) queue_frame(frame, esp_timer_get_time(), manual_id.load());
}

void recorder_status(cJSON *status) {
    add_manual_state(status);
    {
        Guard guard(state_lock);
        cJSON_AddBoolToObject(status, "recording", !active_clip.empty());
        if (!active_clip.empty()) {
            cJSON_AddStringToObject(status, "clip", active_clip.c_str());
            cJSON_AddNumberToObject(status, "clip_seconds", double((esp_timer_get_time() - clip_started) / kSecond));
            cJSON_AddNumberToObject(status, "clip_frames", clip_frames);
        }
        if (!last_error.empty()) cJSON_AddStringToObject(status, "recorder_error", last_error.c_str());
        if (!format_result.empty()) cJSON_AddStringToObject(status, "format_result", format_result.c_str());
    }
    add_card(status);
    cJSON_AddBoolToObject(status, "clock", time(nullptr) > 1700000000);
}

const char *recorder_request_format() {
    if (manual_state != ManualRecording::idle) return "Stop the manual recording before formatting the SD card";
    const sd_card::State state = sd_card::state();
    if (state == sd_card::State::unsupported) return "This board has no SD card slot";
    if (state == sd_card::State::formatting || format_requested) return "The SD card is already being formatted";
    if (state == sd_card::State::absent) return "No SD card inserted";
    { Guard guard(state_lock); format_result.clear(); }
    format_requested = true;
    ESP_LOGW(TAG, "SD card format requested by a viewer");
    return nullptr;
}

// One clip's entry: its size, and its frames, duration and picture size once
// finished. A finished clip's details are read from its file once, then served
// from the index. Call with sd_lock held.
static cJSON *clip_item(motion::ClipEntry &clip, const std::string &active) {
    char name[32];
    motion::clip_name(clip, name);
    cJSON *item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "name", name);
    const std::string path = std::string(kFolder) + "/" + name;
    if (active == name) {
        struct stat info;
        if (stat(path.c_str(), &info) == 0) cJSON_AddNumberToObject(item, "size", double(info.st_size));
        cJSON_AddBoolToObject(item, "recording", true);
        return item;
    }
    if (!clip.known) {
        struct stat info;
        if (stat(path.c_str(), &info) != 0) return item;
        clip.size = uint32_t(info.st_size);
        if (int fd = open(path.c_str(), O_RDONLY); fd >= 0) {
            motion::AviInfo avi;
            if (motion::read_avi_info(fd, avi)) {
                clip.frames = avi.frames;
                clip.duration_ms = avi.finalized ? uint32_t(uint64_t(avi.frames) * avi.micro_per_frame / 1000) : 0;
                clip.width = uint16_t(avi.width);
                clip.height = uint16_t(avi.height);
                clip.complete = avi.finalized;
                clip.known = true;  // Unreadable headers are retried next time.
            }
            close(fd);
        }
        if (!clip.known) { cJSON_AddNumberToObject(item, "size", double(clip.size)); return item; }
    }
    cJSON_AddNumberToObject(item, "size", double(clip.size));
    cJSON_AddNumberToObject(item, "frames", clip.frames);
    cJSON_AddNumberToObject(item, "duration", double(clip.duration_ms) / 1000);
    cJSON_AddNumberToObject(item, "width", clip.width);
    cJSON_AddNumberToObject(item, "height", clip.height);
    cJSON_AddBoolToObject(item, "complete", clip.complete);
    return item;
}

cJSON *recorder_list(int offset) {
    cJSON *reply = cJSON_CreateObject();
    cJSON_AddStringToObject(reply, "type", "recordings");
    cJSON_AddBoolToObject(reply, "thumbnails", true);
    add_manual_state(reply);
    cJSON *files = cJSON_AddArrayToObject(reply, "files");
    if (format_requested || sd_card::state() == sd_card::State::formatting) {
        add_card(reply);
        cJSON_AddNumberToObject(reply, "total", 0);
        cJSON_AddNumberToObject(reply, "offset", 0);
        cJSON_AddNumberToObject(reply, "page", kPage);
        return reply;
    }
    Guard sd(sd_lock);
    add_card(reply);
    const bool mounted = sd_card::state() == sd_card::State::mounted;
    auto &index = card_clips();
    const size_t total = mounted ? index.size() : 0;
    std::string active;
    { Guard guard(state_lock); active = active_clip; }
    cJSON_AddNumberToObject(reply, "total", double(total));
    cJSON_AddNumberToObject(reply, "offset", offset);
    cJSON_AddNumberToObject(reply, "page", kPage);
    for (size_t i = size_t(offset); i < total && i < size_t(offset) + kPage; ++i)
        cJSON_AddItemToArray(files, clip_item(index.newest(i), active));
    return reply;
}

// Every clip's name, newest first, kIndexPage at a time: the viewer's date
// tabs and timelines need all start times, which the names carry, without
// opening each file.
cJSON *recorder_index(int offset) {
    cJSON *reply = cJSON_CreateObject();
    cJSON_AddStringToObject(reply, "type", "recording_index");
    cJSON *names = cJSON_AddArrayToObject(reply, "names");
    size_t total = 0;
    {
        Guard sd(sd_lock);
        if (!format_requested && sd_card::state() == sd_card::State::mounted) {
            auto &index = card_clips();
            total = index.size();
            char name[32];
            for (size_t i = size_t(offset); i < total && i < size_t(offset) + kIndexPage; ++i) {
                motion::clip_name(index.newest(i), name);
                cJSON_AddItemToArray(names, cJSON_CreateString(name));
            }
        }
    }
    {
        Guard guard(state_lock);
        if (!active_clip.empty()) cJSON_AddStringToObject(reply, "active", active_clip.c_str());
    }
    cJSON_AddNumberToObject(reply, "total", double(total));
    cJSON_AddNumberToObject(reply, "offset", offset);
    cJSON_AddNumberToObject(reply, "page", kIndexPage);
    return reply;
}

// Details of up to kPage named clips (those on the date a viewer opened).
cJSON *recorder_info(const cJSON *names) {
    cJSON *reply = cJSON_CreateObject();
    cJSON_AddStringToObject(reply, "type", "recording_info");
    cJSON *files = cJSON_AddArrayToObject(reply, "files");
    if (format_requested || !cJSON_IsArray(names)) return reply;
    Guard sd(sd_lock);
    if (sd_card::state() != sd_card::State::mounted) return reply;
    auto &index = card_clips();
    std::string active;
    { Guard guard(state_lock); active = active_clip; }
    int count = 0;
    const cJSON *name = nullptr;
    cJSON_ArrayForEach(name, names) {
        if (count++ >= kPage) break;
        motion::ClipEntry key;
        if (!cJSON_IsString(name) || !valid_name(name->valuestring) || !motion::parse_clip_name(name->valuestring, key)) continue;
        if (motion::ClipEntry *clip = index.find(key)) cJSON_AddItemToArray(files, clip_item(*clip, active));
    }
    return reply;
}

const char *recorder_delete(const char *name) {
    if (!valid_name(name)) return "Invalid recording name";
    if (format_requested || sd_card::state() == sd_card::State::formatting) return "The SD card is being formatted";
    Guard sd(sd_lock);
    if (sd_card::state() != sd_card::State::mounted) return "No SD card";
    { Guard guard(state_lock); if (active_clip == name) return "This clip is still recording"; }
    return remove_clip(name) ? nullptr : "Recording not found";
}

cJSON *recorder_thumbnail(const cJSON *request) {
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(request, "name");
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(request, "id");
    if (!cJSON_IsString(name) || !valid_name(name->valuestring) || !cJSON_IsNumber(id) ||
        id->valueint <= 0 || id->valuedouble != id->valueint) return thumbnail_reply(0, "");
    ThumbnailRequest job{.id = id->valueint, .name = {}};
    strcpy(job.name, name->valuestring);
    return xQueueSend(thumbnail_requests, &job, 0) == pdTRUE ? nullptr : thumbnail_reply(job.id, job.name);
}

cJSON *recorder_thumbnail_reply() {
    cJSON *reply = nullptr;
    xQueueReceive(thumbnail_replies, &reply, 0);
    return reply;
}

const char *recorder_open(const char *name, int &fd, uint32_t &size) {
    if (!valid_name(name)) return "Invalid recording name";
    if (format_requested || sd_card::state() == sd_card::State::formatting) return "The SD card is being formatted";
    Guard sd(sd_lock);
    if (sd_card::state() != sd_card::State::mounted) return "No SD card";
    { Guard guard(state_lock); if (active_clip == name) return "This clip is still recording"; }
    const std::string path = std::string(kFolder) + "/" + name;
    struct stat info;
    if (stat(path.c_str(), &info) != 0 || info.st_size <= 0) return "Recording not found";
    fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return "Cannot open recording";
    size = uint32_t(info.st_size);
    return nullptr;
}

void recorder_pause(bool paused) {
    media_paused = paused;
    while (pause_acknowledged.load() != paused) vTaskDelay(1);
}
