#include "diagnostics.h"
#include "motion.h"
#include "motion_detector.h"
#include "camera_controls.h"
#include "recorder.h"
#include "telegram_alerts.h"
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <atomic>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace {
constexpr char TAG[] = "motion";

enum class Kind { boolean, number, select };
struct Option { const char *id; double number; const char *label; };  // id set: string value
struct Field {
    const char *name, *label, *group, *unit, *help;
    Kind kind;
    double min, max, step;
    const Option *options;
    size_t option_count;
    double (*get)(const MotionSettings &);
    void (*set)(MotionSettings &, double);
};

// Detection methods. Add new detectors here and dispatch on settings.method.
constexpr Option kMethods[] = {{"optical_flow", 0, "Optical flow"}};
// Numeric options without a label are shown as the number and the field's unit.
constexpr auto kGrids = [] {
    std::array<Option, std::size(motion_config::grid_options)> options{};
    for (size_t i = 0; i < options.size(); ++i) options[i] = {nullptr, double(motion_config::grid_options[i]), nullptr};
    return options;
}();
// generate_motion.py requires smoothing options [0, 1, 2].
constexpr Option kSmoothing[] = {{nullptr, 0, "Off"}, {nullptr, 1, "Light"}, {nullptr, 2, "Strong"}};
static_assert(std::size(motion_config::smoothing_options) == std::size(kSmoothing));
#define RANGE(member) motion_config::member##_range.min, motion_config::member##_range.max, motion_config::member##_range.step

#define FIELD_BOOL(member) [](const MotionSettings &s) { return double(s.member); }, [](MotionSettings &s, double v) { s.member = v != 0; }
#define FIELD_INT(member) [](const MotionSettings &s) { return double(s.member); }, [](MotionSettings &s, double v) { s.member = int(std::lround(v)); }
#define FIELD_FLOAT(member) [](const MotionSettings &s) { return double(s.member); }, [](MotionSettings &s, double v) { s.member = float(v); }
const Field kFields[] = {
    {"enabled", "Detect motion", "detection", "", "Analyse the camera continuously, even with no viewer connected.", Kind::boolean, 0, 1, 1, nullptr, 0, FIELD_BOOL(enabled)},
    {"method", "Method", "detection", "", "Detection algorithm.", Kind::select, 0, 0, 1, kMethods, std::size(kMethods), FIELD_INT(method)},
    // Detection settings are relative to the picture, so they mean the same at
    // every resolution. They use new names: values saved by older firmware in
    // analysis pixels (min_speed, cell, blur) are not reinterpreted.
    {"speed", "Minimum speed", "detection", "%/s", "Share of the picture width per second that marks a cell as moving.", Kind::number, RANGE(speed), nullptr, 0, FIELD_FLOAT(speed)},
    {"min_area", "Moving area", "detection", "%", "Share of cells that must move to report motion.", Kind::number, RANGE(min_area), nullptr, 0, FIELD_FLOAT(min_area)},
    {"grid", "Grid", "detection", "columns", "Cells across the picture; rows follow its shape (8 columns is 8 × 6 at 4:3). More columns notice smaller objects.", Kind::select, 0, 0, 1, kGrids.data(), kGrids.size(), FIELD_INT(grid)},
    {"min_texture", "Minimum texture", "detection", "", "Skips flat cells where flow is unreliable. Higher values ignore more of the scene.", Kind::number, RANGE(min_texture), nullptr, 0, FIELD_FLOAT(min_texture)},
    {"smoothing", "Smoothing", "detection", "", "Blurs the analysis image before measuring flow to reduce sensor noise, in proportion to the cell size (light about 10%, strong about 20% of a cell).", Kind::select, 0, 0, 1, kSmoothing, std::size(kSmoothing), FIELD_INT(smoothing)},
    {"trigger_seconds", "Motion duration", "detection", "s", "Motion must last this long before recording starts.", Kind::number, RANGE(trigger_seconds), nullptr, 0, FIELD_FLOAT(trigger_seconds)},
    {"overlay", "Show motion in preview", "detection", "", "Highlight moving cells over the live picture.", Kind::boolean, 0, 1, 1, nullptr, 0, FIELD_BOOL(overlay)},
    {"notify_telegram", "Notify Telegram on motion", "detection", "", "Send a full-resolution picture when motion is confirmed. Set the bot token in USB provisioning.", Kind::boolean, 0, 1, 1, nullptr, 0, FIELD_BOOL(notify_telegram)},
    {"record", "Record to SD card", "recording", "", "Store a clip while motion lasts, at the selected camera resolution.", Kind::boolean, 0, 1, 1, nullptr, 0, FIELD_BOOL(record)},
    {"post_seconds", "Keep recording", "recording", "s", "Continue this long after motion stops.", Kind::number, RANGE(post_seconds), nullptr, 0, FIELD_INT(post_seconds)},
    {"max_clip_seconds", "Maximum clip length", "recording", "s", "Longer motion continues in a new clip.", Kind::number, RANGE(max_clip_seconds), nullptr, 0, FIELD_INT(max_clip_seconds)},
    {"overwrite_oldest", "Replace oldest clips when full", "recording", "", "Otherwise recording stops when the card is full.", Kind::boolean, 0, 1, 1, nullptr, 0, FIELD_BOOL(overwrite_oldest)},
};
#undef RANGE
#undef FIELD_BOOL
#undef FIELD_INT
#undef FIELD_FLOAT

SemaphoreHandle_t lock;
MotionSettings settings;
uint32_t generation = 0;  // Changes whenever settings change; resets the detector.
TaskHandle_t task;
std::atomic<bool> busy{false}, media_paused{false};
uint8_t *job = nullptr;
size_t job_capacity = 0, job_length = 0;
int64_t job_time = 0;  // Capture time of the frame in job.
// Frames are not analysed this long after the sensor restarts.
constexpr int64_t kSettleUs = 1000000;
int64_t seen_restart = 0;  // Worker only.
int64_t last_telegram_motion = 0;  // Motion event start, worker only.
constexpr int64_t kStreamingAnalysisIntervalUs = 125000;  // Reserve camera time for live video.
int64_t last_analysis_job = 0;  // Worker only.
// Average JPEG size at the current stream resolution, measured by the worker.
std::atomic<uint32_t> frame_dimensions{0};  // dimensions: width << 16 | height
// Results, guarded by lock.
motion::Activity activity;
float area = 0, speed = 0, rate = 0;  // speed: mean of moving cells, percent of picture width per second
int cols = 0, rows = 0;
std::array<uint8_t, motion::kMaxPixels / 25> grid{};
// Where analysis time goes, logged every 5 s while detection runs: frames the
// worker offered, ones it handed over, ones skipped because the previous frame
// was still being analysed, and the analysis time of each handed-over frame.
std::atomic<uint32_t> offered{0}, accepted{0}, skipped_busy{0}, offered_bytes{0};
uint32_t analysed = 0;           // Motion task only, like the timings below.
int64_t analysis_us = 0, analysis_max_us = 0, timing_since = 0;

struct Lock {
    Lock() { xSemaphoreTake(lock, portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(lock); }
};

bool read_value(const Field &field, const cJSON *item, double &value) {
    if (field.kind == Kind::boolean) {
        if (!cJSON_IsBool(item)) return false;
        value = cJSON_IsTrue(item);
        return true;
    }
    if (field.kind == Kind::select) {
        for (size_t i = 0; i < field.option_count; ++i) {
            const Option &option = field.options[i];
            if (option.id ? cJSON_IsString(item) && !strcmp(item->valuestring, option.id)
                          : cJSON_IsNumber(item) && item->valuedouble == option.number) {
                value = option.id ? double(i) : option.number;
                return true;
            }
        }
        return false;
    }
    if (!cJSON_IsNumber(item) || !std::isfinite(item->valuedouble)) return false;
    value = item->valuedouble;
    const double steps = (value - field.min) / field.step;
    return value >= field.min - 1e-9 && value <= field.max + 1e-9 && std::fabs(steps - std::round(steps)) < 1e-6;
}

void write_value(cJSON *object, const Field &field, const MotionSettings &values) {
    double value = field.get(values);
    // Floats hold 0.1 steps inexactly (10.9 reads back as 10.8999996...), which
    // read_value would reject when the saved settings are loaded. Write numbers
    // on the field's step grid.
    if (field.kind == Kind::number) value = field.min + std::round((value - field.min) / field.step) * field.step;
    if (field.kind == Kind::boolean) cJSON_AddBoolToObject(object, field.name, value != 0);
    else if (field.kind == Kind::select && field.options[0].id) cJSON_AddStringToObject(object, field.name, field.options[size_t(value)].id);
    else cJSON_AddNumberToObject(object, field.name, value);
}

cJSON *values_json(const MotionSettings &values) {
    cJSON *object = cJSON_CreateObject();
    for (const Field &field : kFields) write_value(object, field, values);
    return object;
}

// Validates every provided field; absent fields keep their current values.
bool parse(const cJSON *object, MotionSettings &out, const char *&error) {
    if (!cJSON_IsObject(object)) { error = "Invalid motion settings"; return false; }
    for (const Field &field : kFields) {
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, field.name);
        if (!item) continue;
        double value;
        if (!read_value(field, item, value)) { error = field.label; return false; }
        field.set(out, value);
    }
    return true;
}

esp_err_t store(const MotionSettings &values) {
    cJSON *json = values_json(values);
    char *text = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    if (!text) return ESP_ERR_NO_MEM;
    nvs_handle_t handle;
    esp_err_t err = nvs_open("motion", NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_str(handle, "settings", text);
        if (err == ESP_OK) err = nvs_commit(handle);
        nvs_close(handle);
    }
    cJSON_free(text);
    return err;
}

void load() {
    nvs_handle_t handle;
    if (nvs_open("motion", NVS_READONLY, &handle) != ESP_OK) return;
    size_t size = 0;
    if (nvs_get_str(handle, "settings", nullptr, &size) == ESP_OK && size > 0 && size <= 2048) {
        std::string text(size, '\0');
        if (nvs_get_str(handle, "settings", text.data(), &size) == ESP_OK) {
            cJSON *json = cJSON_Parse(text.c_str());
            // Restore field by field so one out-of-range value (after a firmware
            // update narrowed its range) does not discard the others.
            for (const Field &field : kFields) {
                double value;
                if (read_value(field, cJSON_GetObjectItemCaseSensitive(json, field.name), value)) field.set(settings, value);
            }
            cJSON_Delete(json);
        }
    }
    nvs_close(handle);
}

// The analysis image size of the current capture, when the camera is running.
bool current_analysis_size(int &width, int &height) {
    int capture_width, capture_height;
    if (!camera_capture_dimensions(capture_width, capture_height)) return false;
    motion::analysis_size(capture_width, capture_height, width, height);
    return true;
}

// Grid choices the current resolution cannot give (cells under 5 analysis
// pixels) are not offered, and the grid in use is shown as the value. The
// saved choice is kept, so a higher resolution brings it back.
void show_grid_in_use(cJSON *values, int grid, int width, int height) {
    cJSON_ReplaceItemInObjectCaseSensitive(values, "grid", cJSON_CreateNumber(motion::grid_size(width, height, grid).cols));
}

cJSON *describe(const char *error = nullptr, bool saved = false) {
    int analysis_width = 0, analysis_height = 0;
    const bool sized = current_analysis_size(analysis_width, analysis_height);
    cJSON *reply = cJSON_CreateObject();
    cJSON_AddStringToObject(reply, "type", "motion");
    cJSON *fields = cJSON_AddArrayToObject(reply, "fields");
    for (const Field &field : kFields) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "name", field.name);
        cJSON_AddStringToObject(item, "label", field.label);
        cJSON_AddStringToObject(item, "group", field.group);
        cJSON_AddStringToObject(item, "type", field.kind == Kind::boolean ? "boolean" : field.kind == Kind::select ? "select" : "number");
        if (*field.unit) cJSON_AddStringToObject(item, "unit", field.unit);
        cJSON_AddStringToObject(item, "help", field.help);
        if (!strcmp(field.name, "notify_telegram") && !telegram_alerts::configured()) {
            cJSON_AddBoolToObject(item, "disabled", true);
        }
        if (field.kind == Kind::number) {
            cJSON_AddNumberToObject(item, "min", field.min);
            cJSON_AddNumberToObject(item, "max", field.max);
            cJSON_AddNumberToObject(item, "step", field.step);
        }
        if (field.kind == Kind::select) {
            cJSON *options = cJSON_AddArrayToObject(item, "options");
            for (size_t i = 0; i < field.option_count; ++i) {
                // The smallest grid stays offered even when it is capped too
                // (96 x 96), so the list is never empty.
                if (sized && i > 0 && !strcmp(field.name, "grid") &&
                    motion::grid_size(analysis_width, analysis_height, int(field.options[i].number)).capped) continue;
                cJSON *option = cJSON_CreateObject();
                if (field.options[i].id) cJSON_AddStringToObject(option, "value", field.options[i].id);
                else cJSON_AddNumberToObject(option, "value", field.options[i].number);
                if (field.options[i].label) cJSON_AddStringToObject(option, "label", field.options[i].label);
                else {
                    char label[32];
                    snprintf(label, sizeof(label), "%g%s%s", field.options[i].number, *field.unit ? " " : "", field.unit);
                    cJSON_AddStringToObject(option, "label", label);
                }
                cJSON_AddItemToArray(options, option);
            }
        }
        cJSON_AddItemToArray(fields, item);
    }
    MotionSettings current, defaults;
    { Lock guard; current = settings; }
    cJSON *values = values_json(current), *default_values = values_json(defaults);
    if (sized) {
        show_grid_in_use(values, current.grid, analysis_width, analysis_height);
        show_grid_in_use(default_values, defaults.grid, analysis_width, analysis_height);
    }
    cJSON_AddItemToObject(reply, "values", values);
    cJSON_AddItemToObject(reply, "defaults", default_values);
    if (saved) cJSON_AddBoolToObject(reply, "saved", true);
    if (error) cJSON_AddStringToObject(reply, "error", error);
    return reply;
}

void use(const MotionSettings &next) {
    Lock guard;
    settings = next;
    ++generation;
    if (!next.enabled) { activity = {}; area = speed = rate = 0; grid.fill(0); }
}

cJSON *save(const MotionSettings &next) {
    if (store(next) != ESP_OK) return describe("Could not save motion settings");
    use(next);
    diagnostic_eventf("info", "Motion settings saved: detection=%d recording=%d", int(next.enabled), int(next.record));
    ESP_LOGI(TAG, "Settings saved: detection %s, recording %s", next.enabled ? "on" : "off", next.record ? "on" : "off");
    return describe(nullptr, true);
}

// Yield between bounded blocks of work so other priority-1 tasks on CPU0 are
// never kept waiting for a whole frame. The idle task (and the watchdog it
// feeds) runs while the task waits for each frame.
void cooperate() { taskYIELD(); }

// A full-size sensor can produce two 48 KiB luma buffers at 1/8 scale.
// Keep those in PSRAM so Wi-Fi, TLS and camera DMA have internal memory.
EXT_RAM_BSS_ATTR uint8_t flow_frames[2][motion::kMaxPixels];
#if CONFIG_IDF_TARGET_ESP32
EXT_RAM_BSS_ATTR
#endif
motion::JpegWorkspace jpeg_workspace;
motion::Detector detector(flow_frames[0], flow_frames[1], jpeg_workspace);
uint32_t seen_generation = UINT32_MAX;
int64_t previous = 0;

void analyze(const uint8_t *jpeg, size_t size, int64_t captured) {
    if (media_paused || recorder_manual_state() != ManualRecording::idle) return;
    MotionSettings s;
    uint32_t current_generation;
    { Lock guard; s = settings; current_generation = generation; }
    if (current_generation != seen_generation) {
        detector.reset();
        seen_generation = current_generation;
        previous = 0;
    }
    if (detector.analyze(jpeg, size, captured, s, cooperate) != motion::FrameResult::analyzed)
        return;
    const int64_t now = esp_timer_get_time();
    Lock guard;
    if (generation != current_generation) return;
    activity.update(detector.flow.motion, now);
    area = detector.flow.area; speed = detector.speed;
    cols = detector.flow.cols; rows = detector.flow.rows; grid = detector.flow.moving;
    if (previous) rate = 0.8f * rate + 0.2f * (1e6f / float(now - previous));
    previous = now;
}

void report_timing(int64_t now) {
    if (!timing_since) { timing_since = now; return; }
    const int64_t window = now - timing_since;
    if (window < 5000000) return;
    const uint32_t frames = offered.exchange(0), handed = accepted.exchange(0), skipped = skipped_busy.exchange(0);
    const uint32_t bytes = offered_bytes.exchange(0);
    const uint32_t dimensions = frame_dimensions.load();
    ESP_LOGI(TAG, "Motion timing: %u.%u analyses/s, analysis avg %u ms (max %u ms, %u%% busy); frames offered %u, "
                  "handed over %u, skipped while busy %u; %ux%u avg %u B",
             unsigned(analysed * 10000000LL / window / 10), unsigned(analysed * 10000000LL / window % 10),
             unsigned(analysed ? analysis_us / analysed / 1000 : 0), unsigned(analysis_max_us / 1000),
             unsigned(analysis_us * 100 / window), unsigned(frames), unsigned(handed), unsigned(skipped),
             unsigned(dimensions >> 16), unsigned(dimensions & 0xffff), unsigned(frames ? bytes / frames : 0));
    analysed = 0; analysis_us = analysis_max_us = 0; timing_since = now;
}

void detect(void *) {
    for (;;) {
        // Wake at least every second so the timing log keeps its 5 s rhythm.
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000))) {
            const int64_t started = esp_timer_get_time();
            analyze(job, job_length, job_time);
            const int64_t spent = esp_timer_get_time() - started;
            ++analysed; analysis_us += spent;
            if (spent > analysis_max_us) analysis_max_us = spent;
            cooperate();
            busy = false;
        }
        if (motion_settings().enabled) report_timing(esp_timer_get_time());
        else timing_since = 0;
    }
}
}  // namespace

void motion_start() {
    lock = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(lock ? ESP_OK : ESP_ERR_NO_MEM);
    load();
    recorder_start();
    // The stack lives in PSRAM so internal RAM can hold the detection buffers;
    // this task never writes flash, which a PSRAM stack would not survive.
    // Without a live stream, each finished analysis admits the next frame. It
    // runs on CPU0 at priority 1: the peer worker, camera task and camera
    // interrupt own CPU1, and Wi-Fi and lwIP on CPU0 preempt it. Measured on the
    // ESP32-CAM streaming 1600 x 1200: sharing CPU1 with the worker cut the
    // stream from 1.25 to 0.2 frames per second, and idle priority left
    // analysis only 0.3 frames per second.
    if (xTaskCreatePinnedToCoreWithCaps(detect, "motion", 6144, nullptr, 1, &task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS)
        ESP_ERROR_CHECK(ESP_ERR_NO_MEM);
}

MotionSettings motion_settings() { Lock guard; return settings; }

static bool analysis_due(int64_t now, bool streaming) {
    return !busy && (!streaming || now - last_analysis_job >= kStreamingAnalysisIntervalUs);
}

bool motion_frame_due(bool streaming) {
    if (media_paused) return false;
    const int64_t now = esp_timer_get_time();
    MotionSettings s = motion_settings();
    if (!s.enabled) return false;
    return analysis_due(now, streaming) || recorder_frame_due(s, now);
}

void motion_feed(const camera_fb_t *frame, bool streaming) {
    if (media_paused) return;
    if (!frame || frame->format != PIXFORMAT_JPEG) return;
    const uint32_t dimensions = uint32_t(frame->width) << 16 | uint32_t(frame->height);
    frame_dimensions = dimensions;
    MotionSettings s = motion_settings();
    if (!s.enabled) return;
    const int64_t now = esp_timer_get_time();
    // A sensor restart (a capture size switch, or recovery) restarts auto
    // exposure and white balance. Measured on the ESP32-CAM, the first frames
    // after a switch then changed brightness enough to show 12-29% of the
    // picture moving and trigger motion. Analysis restarts once they settle.
    const int64_t restarted = camera_restarted_at();
    if (restarted != seen_restart) {
        seen_restart = restarted;
        Lock guard;
        ++generation;
        area = speed = 0;
        grid.fill(0);
    }
    const bool settling = now - restarted < kSettleUs;
    ++offered; offered_bytes += frame->len;
    if (busy) ++skipped_busy;
    // The worker copies a JPEG only when the analysis task can use it.
    if (!settling && analysis_due(now, streaming)) {
        if (frame->len > job_capacity) {
            heap_caps_free(job);
            job = static_cast<uint8_t *>(heap_caps_malloc(frame->len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            job_capacity = job ? frame->len : 0;
        }
        if (job) {
            memcpy(job, frame->buf, frame->len);
            job_length = frame->len;
            job_time = now;
            last_analysis_job = now;
            busy = true;
            ++accepted;
            xTaskNotifyGive(task);
        }
    }
    // Motion recording can take frames independently of the analysis cadence.
    recorder_feed(frame, s);

    const uint32_t destination = s.notify_telegram && !settling ? telegram_alerts::destination() : 0;
    if (destination) {
        const auto event = motion_activity();
        if (event.since != last_telegram_motion && now - event.last <= event.gap &&
            event.confirmed(now, s.trigger_seconds) &&
            telegram_alerts::queue_jpeg(destination, frame->buf, frame->len)) {
            last_telegram_motion = event.since;
        }
    }
}

motion::Activity motion_activity() {
    Lock guard;
    return activity;
}

bool motion_overlay_active() {
    Lock guard;
    return settings.enabled && settings.overlay;
}

cJSON *motion_status(bool include_overlay) {
    cJSON *status = cJSON_CreateObject();
    cJSON_AddStringToObject(status, "type", "motion_status");
    const bool suspended = recorder_manual_state() != ManualRecording::idle;
    {
        Lock guard;
        cJSON_AddBoolToObject(status, "enabled", settings.enabled);
        cJSON_AddBoolToObject(status, "telegram_configured", telegram_alerts::configured());
        // Viewers warn over the picture when motion should record but the card cannot.
        cJSON_AddBoolToObject(status, "record", settings.record);
        cJSON_AddBoolToObject(status, "analysis_suspended", suspended);
        cJSON_AddStringToObject(status, "method", kMethods[settings.method].id);
        cJSON_AddBoolToObject(status, "motion", settings.enabled && activity.moving);
        cJSON_AddNumberToObject(status, "area", std::round(double(area) * 10) / 10);
        cJSON_AddNumberToObject(status, "speed", std::round(double(speed) * 10) / 10);
        cJSON_AddNumberToObject(status, "fps", std::round(double(rate) * 10) / 10);
        int capture_width, capture_height;
        if (!suspended && camera_capture_dimensions(capture_width, capture_height)) {
            int width, height;
            motion::analysis_size(capture_width, capture_height, width, height);
            cJSON_AddNumberToObject(status, "analysis_width", width);
            cJSON_AddNumberToObject(status, "analysis_height", height);
            // The grid in use; capped when the picture is too small for the chosen columns.
            const motion::Grid in_use = motion::grid_size(width, height, settings.grid);
            cJSON_AddNumberToObject(status, "grid_cols", in_use.cols);
            cJSON_AddNumberToObject(status, "grid_rows", in_use.rows);
            if (in_use.capped) cJSON_AddBoolToObject(status, "grid_capped", true);
        }
        if (include_overlay && settings.enabled && settings.overlay && cols && rows) {
            // Row-major moving-cell bits, packed into hex nibbles, MSB first.
            const size_t cells = size_t(cols) * rows;
            std::string hex((cells + 3) / 4, '0');
            for (size_t i = 0; i < cells; ++i) if (grid[i]) hex[i / 4] |= 1 << (3 - i % 4);
            for (char &c : hex) c = "0123456789abcdef"[c - '0'];
            cJSON_AddNumberToObject(status, "cols", cols);
            cJSON_AddNumberToObject(status, "rows", rows);
            cJSON_AddStringToObject(status, "grid", hex.c_str());
        }
    }
    recorder_status(status);
    return status;
}

cJSON *motion_command(const cJSON *request) {
    const cJSON *op = cJSON_GetObjectItemCaseSensitive(request, "op");
    if (!cJSON_IsString(op)) return nullptr;
    const bool start_manual = !strcmp(op->valuestring, "recording_start");
    if (start_manual || !strcmp(op->valuestring, "recording_stop")) {
        const char *error = recorder_set_manual(start_manual);
        if (start_manual && !error) {
            // The worker is the only producer. Let any last analysis finish
            // before taking the first manual frame, then start fresh after Stop.
            {
                Lock guard;
                ++generation;
                activity = {};
                area = speed = rate = 0;
                cols = rows = 0;
                grid.fill(0);
            }
            while (busy.load()) vTaskDelay(1);
        }
        cJSON *reply = cJSON_CreateObject();
        cJSON_AddStringToObject(reply, "type", "manual_recording");
        if (error) cJSON_AddStringToObject(reply, "error", error);
        recorder_status(reply);
        return reply;
    }
    if (!strcmp(op->valuestring, "motion_get")) return describe();
    if (!strcmp(op->valuestring, "motion_reset")) {
        // Live, like camera reset_defaults: motion_apply saves.
        use(MotionSettings{});
        cJSON *reply = describe();
        cJSON_AddBoolToObject(reply, "live", true);
        return reply;
    }
    // motion_set applies live until reboot, like camera "set"; motion_apply also saves.
    const bool live = !strcmp(op->valuestring, "motion_set");
    if (live || !strcmp(op->valuestring, "motion_apply")) {
        MotionSettings next = motion_settings();
        const cJSON *values = cJSON_GetObjectItemCaseSensitive(request, "settings");
        const char *error = nullptr;
        cJSON *reply = nullptr;
        if (!parse(values, next, error)) {
            std::string message = std::string("Invalid value: ") + error;
            reply = describe(message.c_str());
        }
        if (!reply && live) { use(next); reply = describe(); }
        if (!reply) return save(next);
        if (live) cJSON_AddBoolToObject(reply, "live", true);
        return reply;
    }
    if (!strcmp(op->valuestring, "recordings")) {
        const cJSON *offset = cJSON_GetObjectItemCaseSensitive(request, "offset");
        return recorder_list(cJSON_IsNumber(offset) && offset->valuedouble >= 0 && offset->valuedouble < 100000 ? offset->valueint : 0);
    }
    if (!strcmp(op->valuestring, "recording_index")) {
        const cJSON *offset = cJSON_GetObjectItemCaseSensitive(request, "offset");
        return recorder_index(cJSON_IsNumber(offset) && offset->valuedouble >= 0 && offset->valuedouble < 100000 ? offset->valueint : 0);
    }
    if (!strcmp(op->valuestring, "recording_info")) return recorder_info(cJSON_GetObjectItemCaseSensitive(request, "names"));
    if (!strcmp(op->valuestring, "sd_format")) {
        const char *error = recorder_request_format();
        cJSON *reply = recorder_list(0);
        if (error) cJSON_AddStringToObject(reply, "error", error);
        return reply;
    }
    if (!strcmp(op->valuestring, "recording_delete")) {
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(request, "name");
        const char *error = cJSON_IsString(name) ? recorder_delete(name->valuestring) : "Missing recording name";
        cJSON *reply = recorder_list(0);
        if (error) cJSON_AddStringToObject(reply, "error", error);
        return reply;
    }
    return nullptr;
}

void motion_pause(bool paused) {
    media_paused = paused;
    if (paused) while (busy.load()) vTaskDelay(1);
    else { Lock guard; ++generation; }
}
