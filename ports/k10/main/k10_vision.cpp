/* On-device vision for the K10: small ESP-DL detection models.
 *
 *   person  pedestrian_detect (Pico, int8)
 *   face    human_face_detect (MSR+MNP, int8, the fastest)
 *   cat     cat_detect (ESPDet Pico 224)
 *   dog     dog_detect (ESPDet Pico 224)
 *
 * One model is loaded at a time (they live in flash; their working memory
 * in PSRAM). The vision app, the sentry's AI filter and "what do you see"
 * all share it. Detection takes the camera's RGB565 frame as it is. */
#include <string.h>

#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

#include "cat_detect.hpp"
#include "dog_detect.hpp"
#include "human_face_detect.hpp"
#include "pedestrian_detect.hpp"

extern "C" {
#include "k10_board.h"
}

static const char *const names[] = {"off", "person", "face", "cat", "dog"};
#define NMODELS (sizeof names / sizeof names[0])

static SemaphoreHandle_t lock;
static dl::detect::Detect *model;
static int current;  /* index into names */
static int wanted = 1;

static void load_locked(void)
{
    if (current == wanted) {
        return;
    }
    delete model; /* frees the old model's memory first */
    model = nullptr;
    switch (wanted) {
    case 1: model = new PedestrianDetect(); break;
    case 2: model = new HumanFaceDetect(); break;
    case 3: model = new CatDetect(); break;
    case 4: model = new DogDetect(); break;
    default: break;
    }
    current = wanted;
}

extern "C" void k10_vision_init(void)
{
    lock = xSemaphoreCreateMutex();
    nvs_handle_t h;
    uint8_t v = 1;
    if (nvs_open("deck", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "vis_model", &v);
        nvs_close(h);
    }
    wanted = v < NMODELS ? v : 1;
}

extern "C" bool k10_vision_select(const char *name)
{
    for (size_t i = 0; i < NMODELS; i++) {
        if (strcmp(name, names[i]) == 0) {
            wanted = (int)i; /* loaded on the next detection, on that task */
            nvs_handle_t h;
            if (nvs_open("deck", NVS_READWRITE, &h) == ESP_OK) {
                nvs_set_u8(h, "vis_model", (uint8_t)i);
                nvs_commit(h);
                nvs_close(h);
            }
            return true;
        }
    }
    return false;
}

extern "C" const char *k10_vision_model(void) { return names[wanted]; }

extern "C" const char *k10_vision_next(void)
{
    int n = wanted % (int)(NMODELS - 1) + 1; /* person -> face -> cat -> dog -> person */
    k10_vision_select(names[n]);
    return names[n];
}

extern "C" int k10_vision_detect(const camera_fb_t *fb, k10_det_t *out, int max, uint32_t *ms)
{
    if (fb == nullptr || fb->format != PIXFORMAT_RGB565 || wanted == 0) {
        return -1;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    int64_t t0 = esp_timer_get_time();
    load_locked();
    int n = 0;
    if (model != nullptr) {
        dl::image::img_t img = {};
        img.data = fb->buf;
        img.width = fb->width;
        img.height = fb->height;
        img.pix_type = dl::image::DL_IMAGE_PIX_TYPE_RGB565BE; /* the camera's byte order */
        auto &results = model->run(img);
        for (const auto &r : results) {
            if (n >= max) {
                break;
            }
            out[n].x0 = r.box[0];
            out[n].y0 = r.box[1];
            out[n].x1 = r.box[2];
            out[n].y1 = r.box[3];
            out[n].score = r.score;
            n++;
        }
    }
    if (ms != nullptr) {
        *ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    }
    xSemaphoreGive(lock);
    return model != nullptr ? n : -1;
}

/* Box outline into an RGB565 big-endian image (the camera's), clipped. */
extern "C" void k10_vision_draw_box(uint8_t *img, int w, int h, const k10_det_t *d, uint16_t color)
{
    int x0 = d->x0 < 0 ? 0 : d->x0, y0 = d->y0 < 0 ? 0 : d->y0;
    int x1 = d->x1 >= w ? w - 1 : d->x1, y1 = d->y1 >= h ? h - 1 : d->y1;
    uint8_t hi = (uint8_t)(color >> 8), lo = (uint8_t)color;
    for (int t = 0; t < 2; t++) { /* 2 px thick */
        for (int x = x0; x <= x1; x++) {
            for (int y : {y0 + t, y1 - t}) {
                if (y >= 0 && y < h) {
                    img[(y * w + x) * 2] = hi;
                    img[(y * w + x) * 2 + 1] = lo;
                }
            }
        }
        for (int y = y0; y <= y1; y++) {
            for (int x : {x0 + t, x1 - t}) {
                if (x >= 0 && x < w) {
                    img[(y * w + x) * 2] = hi;
                    img[(y * w + x) * 2 + 1] = lo;
                }
            }
        }
    }
}
