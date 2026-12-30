// A window without a screen, W by H pixels, whose whole area shows the video in SLOT.
#pragma once
#include <stdlib.h>

#include "native.h"
#include "ui_linux.h"

static uint64_t open_host(void) {
    uint64_t host = blood_linux_open_kind(W, H, (uint8_t const *)"test", 4, UI_WINDOW_HEADLESS_DAEMON | UI_WINDOW_SCALE_1X);
    if (!host) {
        fprintf(stderr, "no headless host\n");
        exit(1);
    }
    return host;
}

static void present_app_scene(uint64_t host) {
    uint32_t w = 0, h = 0;
    CHECK(blood_linux_video_size(host, &w, &h) == 1);
    ImageInst image = {
        .rect = {0, 0, (float)w, (float)h},
        .uv = {0, 0, 1, 1},
        .tint = {1, 1, 1, 1},
        .image = UI_IMAGE_EXTERNAL | SLOT,
    };
    CHECK(blood_linux_present(host, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &image, 1, NULL, 0, 2, 0) > 0);
}
