// Host checks for the firmware's optical flow and AVI writer. Prints one JSON
// line per check; tests/webrtc/test_motion_native.py compiles and runs this file.
#include "optical_flow.h"
#include "motion_capture_profile.h"
#include "jpeg_dimensions.h"
#include "avi_writer.h"
#include "clip_index.h"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include <vector>

using namespace motion;

// Most optical flow checks use a 160x120 analysis image.
static int kWidth = 160, kHeight = 120;

static float scene(float x, float y) {
    return 128 + 35 * std::sin(0.31f * x + 0.17f * y) + 30 * std::sin(0.23f * y - 0.11f * x) + 20 * std::sin(0.53f * x * 0.7f + 0.41f * y);
}

static std::vector<uint8_t> frame(float dx, float dy, float brightness = 0, int noise = 0, unsigned seed = 1) {
    std::vector<uint8_t> out(kWidth * kHeight);
    srand(seed);
    for (int y = 0; y < kHeight; ++y)
        for (int x = 0; x < kWidth; ++x) {
            float v = scene(x - dx, y - dy) + brightness + (noise ? rand() % (2 * noise + 1) - noise : 0);
            out[y * kWidth + x] = uint8_t(v < 0 ? 0 : v > 255 ? 255 : v);
        }
    return out;
}

static unsigned cooperative_calls = 0;
static void cooperate() { ++cooperative_calls; }

static FlowResult run(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b, FlowParams params = {}) {
    OpticalFlow flow;
    FlowResult result;
    flow.process(a.data(), kWidth, kHeight, params, result);
    flow.process(b.data(), kWidth, kHeight, params, result);
    OpticalFlow scheduled;
    FlowResult actual;
    cooperative_calls = 0;
    scheduled.process(a.data(), kWidth, kHeight, params, actual, cooperate);
    scheduled.process(b.data(), kWidth, kHeight, params, actual, cooperate);
    assert(cooperative_calls > 0);
    assert(actual.motion == result.motion && actual.area == result.area && actual.mean_flow == result.mean_flow);
    assert(actual.moving == result.moving);
    return result;
}

static void report(const char *name, const FlowResult &r) {
    printf("{\"check\":\"%s\",\"motion\":%s,\"area\":%.2f,\"flow\":%.3f,\"cols\":%d,\"rows\":%d}\n",
           name, r.motion ? "true" : "false", r.area, r.mean_flow, r.cols, r.rows);
}

int main(int argc, char **argv) {
    report("shift_1px", run(frame(0, 0), frame(1, 0)));
    report("shift_3px", run(frame(0, 0), frame(3, 2)));
    report("noise_only", run(frame(0, 0, 0, 2, 1), frame(0, 0, 0, 2, 2)));
    report("brightness", run(frame(0, 0), frame(0, 0, 25)));
    std::vector<uint8_t> flat(kWidth * kHeight, 90), flat2(kWidth * kHeight, 90);
    report("flat", run(flat, flat2));
    // A textured 24x24 object moves 3 px across a static scene.
    auto background = frame(0, 0), before = background, after = background;
    for (int y = 40; y < 64; ++y)
        for (int x = 60; x < 84; ++x) {
            before[y * kWidth + x] = uint8_t(((x / 3 + y / 3) & 1) ? 230 : 20);
            after[y * kWidth + x + 3] = uint8_t(((x / 3 + y / 3) & 1) ? 230 : 20);
        }
    for (int y = 40; y < 64; ++y) after[y * kWidth + 60] = after[y * kWidth + 61] = after[y * kWidth + 62] = background[y * kWidth + 60];
    FlowParams small; small.min_area = 1;
    report("object_small_area", run(before, after, small));
    FlowParams strict; strict.min_area = 50;
    report("object_strict_area", run(before, after, strict));
    FlowParams fine; fine.columns = 16;
    report("grid_16", run(frame(0, 0), frame(2, 0), fine));
    // A uniform RGB image stays uniform at the analysis size.
    std::vector<uint8_t> rgb(320 * 240 * 3, 200), gray(kWidth * kHeight);
    cooperative_calls = 0;
    rgb888_to_gray(rgb.data(), 320, 240, gray.data(), kWidth, kHeight, cooperate);
    assert(cooperative_calls > 0);
    printf("{\"check\":\"gray\",\"value\":%d,\"last\":%d}\n", gray[0], gray.back());
    // Decoded images, fed as MCU blocks (width x height) in decoder order,
    // must match the reference at each output size.
    const int sizes[][4] = {{160, 120, 160, 120}, {200, 150, 160, 120}, {320, 180, 160, 120}, {256, 192, 160, 120},
                            {240, 240, 160, 120}, {96, 96, 160, 120}, {200, 148, 160, 120}, {40, 30, 40, 30},
                            {100, 75, 100, 75}, {160, 90, 160, 90}, {256, 192, 160, 120}, {50, 37, 50, 37}};
    const int mcus[][2] = {{16, 16}, {16, 8}, {8, 8}, {4, 4}, {2, 2}, {2, 1}, {1, 1}};
    int compared = 0, mismatched = 0;
    for (const auto &size : sizes) {
        const int w = size[0], h = size[1], ow = size[2], oh = size[3];
        std::vector<uint8_t> image(size_t(w) * h * 3), expected(ow * oh), actual(ow * oh, 0);
        uint32_t seed = uint32_t(w * 7919 + h);
        for (auto &value : image) { seed = seed * 1103515245u + 12345u; value = uint8_t(seed >> 16); }
        rgb888_to_gray(image.data(), w, h, expected.data(), ow, oh);
        for (const auto &mcu : mcus) {
            static GrayScaler scaler;
            bool ok = scaler.begin(w, h, ow, oh, actual.data());
            std::vector<uint8_t> block;
            for (int top = 0; ok && top < h; top += mcu[1])
                for (int left = 0; ok && left < w; left += mcu[0]) {
                    const int right = std::min(left + mcu[0], w) - 1, bottom = std::min(top + mcu[1], h) - 1;
                    block.clear();
                    for (int y = top; y <= bottom; ++y)
                        block.insert(block.end(), image.begin() + (size_t(y) * w + left) * 3, image.begin() + (size_t(y) * w + right + 1) * 3);
                    ok = scaler.add(block.data(), left, top, right, bottom);
                }
            ++compared;
            if (!ok || !scaler.finish() || actual != expected) ++mismatched;
        }
    }
    GrayScaler oversized;
    printf("{\"check\":\"scaler\",\"compared\":%d,\"mismatched\":%d,\"oversized\":%s}\n", compared, mismatched,
           oversized.begin(GrayScaler::kMaxSource + 1, 240, 160, 120, gray.data()) || oversized.begin(320, 240, 260, 200, gray.data()) ? "true" : "false");

    // Keep low resolution until confirmation, then retain full resolution
    // through the post-trigger interval, even after moving goes false.
    CaptureProfile capture;
    MotionSettings settings;
    settings.enabled = true;
    settings.post_seconds = 2;
    assert(!capture.update(2000000, settings, {true, 1500000, 2000000}, true));
    assert(capture.update(3000000, settings, {true, 1500000, 3000000}, true));
    assert(capture.update(4500000, settings, {false, 1500000, 3000000}, true));
    assert(!capture.update(5000001, settings, {false, 1500000, 3000000}, true));
    assert(!capture.update(6000000, settings, {true, 4000000, 6000000}, false));
    // Without a rate setting, the continuity gap follows the measured interval:
    // 2 s between analyses still forms one event; a 59 s pause starts a new one.
    Activity slow;
    slow.update(true, 1000000);
    slow.update(true, 3000000);
    assert(slow.gap == 5000000 && slow.confirmed(3000000, 1.0f));
    Activity paused;
    paused.update(true, 1000000);
    paused.update(true, 60000000);
    assert(paused.gap == 5000000 && !paused.confirmed(60000000, 1.0f));
    Activity fast;
    fast.update(true, 1000000);
    fast.update(true, 1200000);
    assert(fast.gap == 1000000);
    const uint8_t qqvga[] = {0xff, 0xd8, 0xff, 0xc0, 0, 8, 8, 0, 120, 0, 160, 3};
    assert(jpeg_matches_capture_size(qqvga, sizeof(qqvga), 160, 120));
    assert(!jpeg_matches_capture_size(qqvga, sizeof(qqvga), 1600, 1200));
    assert(!jpeg_matches_capture_size(qqvga, sizeof(qqvga) - 1, 160, 120));

    // Analysis size at 1/8 scale for landscape, square, and portrait capture.
    const int cameras[][2] = {{160, 120}, {320, 240}, {640, 480}, {800, 600}, {1280, 720},
                              {1280, 1024}, {1600, 1200}, {2048, 1536}, {320, 320}, {864, 1536}};
    printf("{\"check\":\"analysis_size\",\"sizes\":[");
    for (size_t i = 0; i < sizeof(cameras) / sizeof(cameras[0]); ++i) {
        int w, h;
        analysis_size(cameras[i][0], cameras[i][1], w, h);
        printf("%s[%d,%d,%d,%d]", i ? "," : "", cameras[i][0], cameras[i][1], w, h);
    }
    printf("]}\n");

    // Small synthetic analysis frames still detect a 1 px shift,
    // and cells tile sizes that the cell side does not divide.
    kWidth = 40; kHeight = 30;
    report("small_shift_1px", run(frame(0, 0), frame(1, 0)));
    report("small_still", run(frame(0, 0, 0, 2, 1), frame(0, 0, 0, 2, 2)));
    kWidth = 50; kHeight = 37;
    report("uneven_cells", run(frame(0, 0), frame(1, 0)));
    kWidth = 160; kHeight = 120;

    // The grid in use for each analysis size and requested column count.
    const int grids[][3] = {{20, 15, 4}, {20, 15, 8}, {40, 30, 8}, {40, 30, 16}, {80, 60, 16}, {80, 60, 32},
                            {100, 75, 16}, {128, 96, 32}, {160, 90, 32}, {160, 90, 16}, {256, 192, 32}, {108, 192, 32}};
    printf("{\"check\":\"grid_size\",\"grids\":[");
    for (size_t i = 0; i < sizeof(grids) / sizeof(grids[0]); ++i) {
        const Grid g = grid_size(grids[i][0], grids[i][1], grids[i][2]);
        printf("%s[%d,%d,%d,%d,%d,%s]", i ? "," : "", grids[i][0], grids[i][1], grids[i][2], g.cols, g.rows, g.capped ? "true" : "false");
    }
    printf("]}\n");

    // The same scene at four resolutions: a textured object covering a quarter
    // of the width moves 3% of the width per frame over a still background.
    // With relative settings, the grid, the moving share and the measured
    // speed agree; a still, noisy scene stays still at every size.
    const int scaled[][2] = {{40, 30}, {80, 60}, {160, 120}, {256, 192}};
    for (const auto &size : scaled) {
        const int w = size[0], h = size[1];
        const float unit = 160.0f / w;  // Background texture keeps its size relative to the picture.
        auto render = [&](float shift, int noise, unsigned seed) {
            std::vector<uint8_t> out(size_t(w) * h);
            srand(seed);
            const float ox = 0.3f * w + shift, oy = 0.35f * h, side = 0.25f * w;
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    float v = scene(x * unit, y * unit);
                    if (x >= ox && x < ox + side && y >= oy && y < oy + side)
                        v = 128 + 90 * std::sin(6.2832f * (x - ox) / (side / 2)) * std::sin(6.2832f * (y - oy) / (side / 2));
                    v += noise ? rand() % (2 * noise + 1) - noise : 0;
                    out[size_t(y) * w + x] = uint8_t(v < 0 ? 0 : v > 255 ? 255 : v);
                }
            return out;
        };
        const float interval = 0.2f;
        const FlowParams params = scaled_params(w, h, 8, 5.0f, 1, 5.0f, 1.0f, interval);
        OpticalFlow flow;
        FlowResult moving, still;
        const auto a = render(0, 0, 1), b = render(0.03f * w, 0, 1);
        flow.process(a.data(), w, h, params, moving);
        flow.process(b.data(), w, h, params, moving);
        OpticalFlow quiet;
        const auto c = render(0, 2, 1), d = render(0, 2, 2);
        quiet.process(c.data(), w, h, params, still);
        quiet.process(d.data(), w, h, params, still);
        printf("{\"check\":\"scaled_%dx%d\",\"motion\":%s,\"area\":%.2f,\"speed\":%.2f,\"cols\":%d,\"rows\":%d,"
               "\"blur\":%d,\"min_flow\":%.3f,\"still_motion\":%s,\"still_area\":%.2f}\n",
               w, h, moving.motion ? "true" : "false", moving.area, moving.mean_flow / interval * 100.0f / w,
               moving.cols, moving.rows, params.blur, params.min_flow, still.motion ? "true" : "false", still.area);
    }

    // The recorder's clip index: names round-trip, sort like the card's names
    // (a same-second suffix after the plain name), and stay sorted and unique.
    {
        ClipIndex<> index;
        const char *files[] = {"120000A.AVI", "120000.AVI", "090000.AVI", "235959Z.AVI", "notaclip.txt", "12000.AVI", "120000a.AVI"};
        uint32_t day = 0;
        bool day_ok = parse_clip_day("20261129", day) && !parse_clip_day("2026112", day);
        int parsed = 0;
        for (const char *file : files) {
            ClipEntry clip;
            if (parse_clip_file(20261129, file, clip)) { index.append_scanned(clip); ++parsed; }
        }
        ClipEntry older;
        parse_clip_file(20261128, "235959.AVI", older);
        index.append_scanned(older);
        index.append_scanned(older);  // Duplicates collapse.
        index.finish_scan();
        printf("{\"check\":\"clip_index\",\"day_ok\":%s,\"parsed\":%d,\"names\":[", day_ok ? "true" : "false", parsed);
        for (size_t i = 0; i < index.size(); ++i) {
            char name[32];
            clip_name(index.newest(i), name);
            printf("%s\"%s\"", i ? "," : "", name);
        }
        ClipEntry added, missing;
        parse_clip_name("20261130/000001.AVI", added);
        index.add(added);
        index.add(added);
        const bool found = index.find(added) != nullptr;
        index.remove(added);
        const bool viewer_name = parse_clip_name("20261129/120000A.AVI", missing) && index.find(missing) &&
                                 !parse_clip_name("20261129-120000.AVI", missing) && !parse_clip_name("../etc/passwd", missing);
        printf("],\"found_after_add\":%s,\"size_after_remove\":%u,\"viewer_name\":%s}\n",
               found ? "true" : "false", unsigned(index.size()), viewer_name ? "true" : "false");
    }

    if (argc > 1) {
        alignas(4) static uint8_t staging[1024];
        AviWriter avi;
        const uint8_t a[] = {0xff, 0xd8, 1, 2, 3, 0xff, 0xd9};  // odd length: padded
        const uint8_t b[] = {0xff, 0xd8, 4, 5, 0xff, 0xd9};
        std::vector<uint8_t> big(3000, 7); big[0] = 0xff; big[1] = 0xd8;
        bool ok = avi.open(argv[1], 320, 240, staging, sizeof(staging)) && avi.add_frame(a, sizeof(a)) && avi.add_frame(b, sizeof(b)) && avi.sync() && avi.add_frame(big.data(), big.size()) && avi.close(300000);
        int fd = open(argv[1], O_RDONLY);
        AviInfo info;
        bool read = fd >= 0 && read_avi_info(fd, info);
        if (fd >= 0) close(fd);
        printf("{\"check\":\"avi\",\"ok\":%s,\"read\":%s,\"frames\":%u,\"micro\":%u,\"width\":%u,\"height\":%u,\"finalized\":%s}\n",
               ok ? "true" : "false", read ? "true" : "false", info.frames, info.micro_per_frame, info.width, info.height, info.finalized ? "true" : "false");
    }
    return 0;
}
