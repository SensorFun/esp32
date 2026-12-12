#pragma once

// Motion detection and SD recording settings. Defaults and allowed values come
// from projects/webrtc/config/motion.yaml (motion_config.h is generated from it at build
// time); viewers render whatever motion_command returns.
#include "motion_config.h"
struct MotionSettings {
    bool enabled = motion_config::enabled;
    int method = 0;              // Index into the detection method list.
    // Detection settings are relative to the picture, so they mean the same at
    // every resolution (see motion::scaled_params in optical_flow.h).
    float speed = motion_config::speed;          // Percent of the picture width per second.
    float min_area = motion_config::min_area;    // Percent of cells.
    int grid = motion_config::grid;              // Grid columns; rows follow the picture's shape.
    float min_texture = motion_config::min_texture;
    int smoothing = motion_config::smoothing;    // 0 off, 1 light, 2 strong; scales with the cell size.
    float trigger_seconds = motion_config::trigger_seconds;
    bool overlay = motion_config::overlay;
    bool notify_telegram = motion_config::notify_telegram;
    bool record = motion_config::record;
    int post_seconds = motion_config::post_seconds;
    int max_clip_seconds = motion_config::max_clip_seconds;
    bool overwrite_oldest = motion_config::overwrite_oldest;
};
