// Camera capture, motion checks and scan timing for the ESP32-S3.
#include "esp_camera.h"
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_pm.h"
#include "jpeg_decoder.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

// These entry points connect the scheduler to display.cpp and vision.cpp.
esp_err_t start_display();
void show(const char *heading, const char *body);
bool start_vision();
bool process_frame(const camera_fb_t &frame);
void skip_rating_frame();
void reset_object_history();
void set_scan_progress(int percent);
void set_result_updates(bool enabled);
void set_oled_sleep(bool asleep);
void set_input_standby(bool standby);
void poll_standby_preview();

enum class MotionSample { error, still, moved, first };

namespace motion {
// VGA and QVGA both decode to 80 × 60 here, so the motion grid stays the same on wake.
constexpr int max_width = 80, max_height = 60;
constexpr int max_cells = max_width * max_height / 4;
// Keep the JPEG workspace, thumbnail and motion history together in PSRAM.
struct Buffers {
    alignas(4) uint8_t decoder[16 * 1024];
    uint8_t thumbnail[max_width * max_height * 3];
    uint8_t reference[max_cells * 3];
    uint8_t changed[3][max_width / 2];
};
Buffers *buffers = nullptr;
int reference_width = 0, reference_height = 0;

// Compare this thumbnail with the last one that triggered motion.
MotionSample compare(int width, int height) {
    uint8_t *grid = buffers->thumbnail;
    const int cols = width / 2, rows = height / 2, count = cols * rows;
    const bool first = width != reference_width || height != reference_height;
    int shift[3]{};
    // Average each 2 × 2 patch in place. Each write lands behind the next unread pixels.
    for (int y = 0; y < rows; ++y) {
        for (int x = 0; x < cols; ++x) {
            const int src = 3 * (2 * y * width + 2 * x);
            const int dst = 3 * (y * cols + x);
            for (int c = 0; c < 3; ++c) {
                const uint8_t *p = grid + src + c;
                int value = (p[0] + p[3] + p[3 * width] + p[3 * width + 3] + 2) / 4;
                grid[dst + c] = value;
                if (!first) shift[c] += value - buffers->reference[dst + c];
            }
        }
    }
    bool moved = false;
    if (!first) {
        for (int &d : shift) d /= count;
        // A sudden brightness jump, such as switching on a light, wakes the OLED.
        moved = std::abs(shift[0] + 2 * shift[1] + shift[2]) >= 4 * 36;
        // Three 40-byte rows hold every neighbour needed for the test below.
        for (int y = 0; y < rows && !moved; ++y) {
            auto *row = buffers->changed[y % 3];
            const auto *above = buffers->changed[(y + 2) % 3];
            const auto *two_above = buffers->changed[(y + 1) % 3];
            for (int x = 0; x < cols; ++x) {
                const int dst = 3 * (y * cols + x);
                // Subtract the average colour shift so small exposure changes cancel out.
                int difference[3];
                for (int c = 0; c < 3; ++c)
                    difference[c] = std::abs(grid[dst + c] - buffers->reference[dst + c] - shift[c]);
                row[x] = difference[0] + 2 * difference[1] + difference[2] >= 4 * 16;
                if (!row[x]) continue;
                // Three touching cells in a line or a 2 × 2 patch count as movement.
                if ((x >= 2 && row[x - 1] && row[x - 2]) ||
                    (y >= 2 && above[x] && two_above[x]) ||
                    (x && y && row[x - 1] + above[x] + above[x - 1] >= 2) ||
                    (y && x + 1 < cols && above[x] && above[x + 1])) {
                    moved = true;
                    break;
                }
            }
        }
    }
    // Keep the reference through quiet probes so a slow-moving object can build up enough change.
    if (first || moved) {
        std::memcpy(buffers->reference, grid, 3 * count);
        reference_width = width;
        reference_height = height;
    }
    if (first) return MotionSample::first;
    return moved ? MotionSample::moved : MotionSample::still;
}
} // namespace motion

// Decode just enough of the JPEG to check motion between full scans.
MotionSample check_motion(const camera_fb_t &frame) {
    using namespace motion;
    if (!frame.buf || !frame.len || frame.format != PIXFORMAT_JPEG) return MotionSample::error;
    const bool vga = frame.width == 640 && frame.height == 480;
    const bool qvga = frame.width == 320 && frame.height == 240;
    if (!vga && !qvga) return MotionSample::error;
    // Allocate once and reuse the same buffers across active and standby probes.
    if (!buffers) buffers = static_cast<Buffers *>(heap_caps_malloc(
        sizeof(Buffers), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buffers) return MotionSample::error;

    esp_jpeg_image_cfg_t cfg{};
    cfg.indata = frame.buf;
    cfg.indata_size = frame.len;
    cfg.outbuf = buffers->thumbnail;
    cfg.outbuf_size = sizeof(buffers->thumbnail);
    cfg.out_format = JPEG_IMAGE_FORMAT_RGB888;
    // VGA at one eighth and QVGA at one quarter both give the same thumbnail.
    cfg.out_scale = vga ? JPEG_IMAGE_SCALE_1_8 : JPEG_IMAGE_SCALE_1_4;
    cfg.advanced.working_buffer = buffers->decoder;
    cfg.advanced.working_buffer_size = sizeof(buffers->decoder);
    esp_jpeg_image_output_t image{};
    if (esp_jpeg_decode(&cfg, &image) != ESP_OK ||
        image.width != max_width || image.height != max_height ||
        image.output_len != 3U * image.width * image.height)
        return MotionSample::error;
    return compare(image.width, image.height);
}

namespace {
constexpr char TAG[] = "face_camera";
constexpr int scan_ms = 3000, quiet_ms = 15000, probe_ms = 300, progress_ms = 150;
// Within 100 ms of a full scan, the scan can supply the motion probe too.
constexpr int merge_window_ms = 100;
constexpr size_t jpeg_capacity = 192 * 1024;
// Use one monotonic clock for all scan, motion and display deadlines.
int64_t clock_ms() {
    return esp_timer_get_time() / 1000;
}

esp_pm_lock_handle_t scan_lock = nullptr;
TaskHandle_t worker = nullptr;
SemaphoreHandle_t finished = nullptr;
camera_fb_t snapshot{};
std::atomic<unsigned> active_epoch{0};
unsigned snapshot_epoch = 0; // The scheduler can overwrite this once the worker finishes.
bool scan_ok = false; // The worker gives the finished semaphore after writing this.

// Let the CPU slow down between scans while the camera keeps running.
esp_err_t start_power_control() {
    esp_pm_config_t policy{};
    policy.max_freq_mhz = 240;
    policy.min_freq_mhz = 80; // Keep the camera peripheral bus clock stable.
    policy.light_sleep_enable = false;
    ESP_RETURN_ON_ERROR(
        esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "inference", &scan_lock), TAG, "CPU lock");
    return esp_pm_configure(&policy);
}

// Set up the OV3660 on this board and reserve one JPEG buffer in PSRAM.
esp_err_t start_camera() {
    camera_config_t camera{};
    // SCCB sets the sensor registers. The eight data pins and sync signals carry the image.
    camera.pin_pwdn = -1;
    camera.pin_reset = -1;
    camera.pin_xclk = 15;
    camera.pin_sccb_sda = 4;
    camera.pin_sccb_scl = 5;
    camera.pin_d0 = 11;
    camera.pin_d1 = 9;
    camera.pin_d2 = 8;
    camera.pin_d3 = 10;
    camera.pin_d4 = 12;
    camera.pin_d5 = 18;
    camera.pin_d6 = 17;
    camera.pin_d7 = 16;
    camera.pin_vsync = 6;
    camera.pin_href = 7;
    camera.pin_pclk = 13;

    camera.xclk_freq_hz = 20000000;
    camera.ledc_timer = LEDC_TIMER_0;
    camera.ledc_channel = LEDC_CHANNEL_0;
    camera.pixel_format = PIXFORMAT_JPEG;
    camera.frame_size = FRAMESIZE_VGA;
    camera.jpeg_quality = 12;
    camera.jpeg_buffer_size = jpeg_capacity; // A detailed VGA frame can exceed the driver default.
    camera.fb_count = 1;
    camera.fb_location = CAMERA_FB_IN_PSRAM;
    camera.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
    ESP_RETURN_ON_ERROR(esp_camera_init(&camera), TAG, "Camera setup");

    sensor_t *sensor = esp_camera_sensor_get();
    if (sensor && sensor->id.PID == OV3660_PID) {
        // This OV3660 mount needs vertical flip off and horizontal mirror on for an upright image.
        if (sensor->set_vflip(sensor, 0) != 0 || sensor->set_hmirror(sensor, 1) != 0) {
            ESP_LOGE(TAG, "Could not set OV3660 orientation");
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

enum class CaptureResult { ready, settling, error };

// Track the requested sensor size separately from the size seen in the JPEG.
struct CaptureMode {
    framesize_t programmed = FRAMESIZE_VGA;
    bool fallback_vga = false;
    int settling_frames = 0, misses = 0;
    int64_t retry_at = 0;
};
CaptureMode capture_mode;

// Request a smaller image in standby and restore VGA for recognition on wake.
void set_capture_mode(bool standby) {
    auto &mode = capture_mode;
    if (!standby) mode.fallback_vga = false;
    const auto target = standby && !mode.fallback_vga ? FRAMESIZE_QVGA : FRAMESIZE_VGA;
    if (target == mode.programmed || clock_ms() < mode.retry_at) return;

    sensor_t *sensor = esp_camera_sensor_get();
    if (!sensor || sensor->id.PID != OV3660_PID || !sensor->set_framesize) {
        // Leave sensors with a different ID or no size control at their startup VGA setting.
        mode.fallback_vga = true;
        mode.retry_at = clock_ms() + 1000;
        return;
    }
    // Set the new size while the scheduler still holds the camera buffer.
    if (sensor->set_framesize(sensor, target) == 0) {
        mode.programmed = target;
        mode.settling_frames = 2;
        mode.misses = 0;
        return;
    }
    // A partial register write can leave the sensor size unknown. Force a VGA recovery.
    mode.programmed = FRAMESIZE_INVALID;
    mode.fallback_vga = standby;
    mode.retry_at = clock_ms() + (target == FRAMESIZE_VGA ? 1000 : 0);
    mode.settling_frames = mode.misses = 0;
    ESP_LOGW(TAG, "Camera size change failed; recovering VGA capture");
}

// Read the size from the JPEG because the driver reports the requested size even during a switch.
framesize_t jpeg_framesize(camera_fb_t &frame) {
    const auto *p = frame.buf;
    if (!p || frame.format != PIXFORMAT_JPEG || frame.len < 4 || frame.len > jpeg_capacity ||
        p[0] != 0xff || p[1] != 0xd8) return FRAMESIZE_INVALID;
    // Each marker segment gives its length. Stop at image data or the end marker.
    for (size_t offset = 2; offset + 4 <= frame.len;) {
        if (p[offset++] != 0xff) break;
        while (offset < frame.len && p[offset] == 0xff) ++offset;
        if (frame.len - offset < 3) break;
        const uint8_t marker = p[offset++];
        const size_t length = (size_t(p[offset]) << 8) | p[offset + 1];
        if (length < 2 || length > frame.len - offset || marker == 0xda || marker == 0xd9) break;
        // The baseline frame header stores precision, height, width and component count.
        if (marker == 0xc0) {
            if (length < 11 || p[offset + 2] != 8 || p[offset + 7] == 0 ||
                length != size_t(8 + 3 * p[offset + 7])) break;
            const int height = (p[offset + 3] << 8) | p[offset + 4];
            const int width = (p[offset + 5] << 8) | p[offset + 6];
            const bool vga = width == 640 && height == 480;
            if (!vga && !(width == 320 && height == 240)) break;
            frame.width = width;
            frame.height = height;
            return vga ? FRAMESIZE_VGA : FRAMESIZE_QVGA;
        }
        offset += length;
    }
    return FRAMESIZE_INVALID;
}

// Release the single camera buffer, then check the size of the new image before using it.
CaptureResult capture_fresh(camera_fb_t *&held, bool standby) {
    set_capture_mode(standby);
    if (held) esp_camera_fb_return(held);
    held = esp_camera_fb_get();
    const auto actual = held ? jpeg_framesize(*held) : FRAMESIZE_INVALID;
    auto &mode = capture_mode;
    const auto wanted = standby && !mode.fallback_vga ? FRAMESIZE_QVGA : FRAMESIZE_VGA;
    if (actual == wanted) {
        mode.settling_frames = mode.misses = 0;
        return CaptureResult::ready;
    }
    const bool settling = mode.settling_frames > 0;
    if (settling) --mode.settling_frames;
    if (++mode.misses >= 3) {
        // If QVGA misses three times, keep using VGA until the next standby period.
        if (wanted == FRAMESIZE_QVGA) mode.fallback_vga = true;
        if (mode.programmed == wanted) mode.programmed = FRAMESIZE_INVALID;
        mode.misses = 0;
    }
    // Either size works for standby motion checks. Active scans and USB previews need VGA.
    if (standby && actual != FRAMESIZE_INVALID) return CaptureResult::ready;
    return settling ? CaptureResult::settling : CaptureResult::error;
}

// Give the worker a private JPEG so the scheduler can keep using the camera for motion checks.
void start_scan(const camera_fb_t &frame) {
    auto *storage = snapshot.buf;
    std::memcpy(storage, frame.buf, frame.len);
    snapshot = frame;
    snapshot.buf = storage;
    snapshot_epoch = active_epoch.load();
    xTaskNotifyGive(worker);
}

} // namespace

// A standby transition invalidates any result still being calculated.
bool scan_is_current() {
    return snapshot_epoch == active_epoch.load();
}

namespace {
// Wait for a snapshot, request full CPU speed for inference, then signal that the buffer is free.
void run_vision(void *) {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        const bool boosted = scan_lock && esp_pm_lock_acquire(scan_lock) == ESP_OK;
        scan_ok = process_frame(snapshot);
        if (boosted) esp_pm_lock_release(scan_lock);
        xSemaphoreGive(finished);
    }
}

// Run motion probes and OLED updates while the vision task processes the current scan.
void monitor_camera() {
    // Hold the startup frame so capture_fresh can discard it before the first scan.
    camera_fb_t *held = esp_camera_fb_get();
    int64_t now = clock_ms();
    int64_t last_change = now, next_probe = now, next_scan = now, next_progress = now;
    bool sleeping = false, busy = false, immediate = true;
    bool interrupted = false, error_shown = false, retry_at_probe = false;
    for (;;) {
        now = clock_ms();
        // Poll completion without holding up the next motion probe.
        if (busy && xSemaphoreTake(finished, 0) == pdTRUE) {
            busy = false;
            if (!scan_ok && scan_is_current()) {
                interrupted = true;
                show("FRAME ERROR", "Open serial monitor");
            }
        }

        const bool scan_due = !sleeping && (now >= next_scan || immediate);
        const int64_t quiet_deadline = last_change + quiet_ms;
        const bool quiet_due = !sleeping && !retry_at_probe && now >= quiet_deadline;

        // Share a capture when a scan is nearly due and the 15-second quiet check can wait.
        if (now >= next_probe && !sleeping && !busy && !scan_due && !retry_at_probe &&
            next_scan - now <= merge_window_ms && quiet_deadline >= next_scan)
            next_probe = next_scan;

        if (now >= next_probe || (scan_due && !busy && !retry_at_probe) || quiet_due) {
            CaptureResult capture = capture_fresh(held, sleeping);
            MotionSample motion = MotionSample::error;
            if (capture == CaptureResult::ready) {
                motion = check_motion(*held);
                if (motion == MotionSample::error) capture = CaptureResult::error;
            }
            now = clock_ms();
            next_probe = now + probe_ms;
            retry_at_probe = capture != CaptureResult::ready;
            // Report a failed capture once and retry at the next probe.
            if (capture == CaptureResult::error) {
                if (!error_shown) {
                    ESP_LOGW(TAG, "Camera motion probe failed");
                    if (!sleeping) show("FRAME ERROR", "Open serial monitor");
                }
                error_shown = interrupted = true;
            } else if (capture == CaptureResult::ready) {
                error_shown = false;
            }

            const bool changed = motion == MotionSample::moved || motion == MotionSample::first;
            if (changed) last_change = now;
            if (sleeping && changed) {
                // Motion wakes the OLED. Take a fresh VGA photo before running either detector.
                sleeping = false;
                immediate = true;
                next_scan = next_progress = now;
                if (!busy) next_probe = now;
                set_input_standby(false);
                set_oled_sleep(false);
                set_scan_progress(0);
                set_capture_mode(false);
            } else if (!sleeping && motion == MotionSample::still && now >= quiet_deadline) {
                // Invalidate the current scan before switching off the OLED.
                sleeping = true;
                active_epoch.fetch_add(1);
                set_result_updates(false);
                set_input_standby(true);
                set_oled_sleep(true);
                set_capture_mode(true);
            } else if (!sleeping && !busy && capture == CaptureResult::ready &&
                       (now >= next_scan || immediate)) {
                // A capture gap breaks the link to earlier face samples and object positions.
                if (interrupted) {
                    skip_rating_frame();
                    reset_object_history();
                    interrupted = false;
                }
                set_result_updates(true);
                start_scan(*held);
                busy = true;
                if (immediate) next_scan = now;
                immediate = false;
            }
            if (sleeping) {
                set_oled_sleep(true); // An OFF command is retried only if the panel state is uncertain.
                poll_standby_preview();
            }
        }

        // Skip missed three-second slots so slow inference never creates a queue of old frames.
        if (!sleeping && now >= next_scan)
            next_scan += ((now - next_scan) / scan_ms + 1) * scan_ms;
        // The bar tracks time until the next scan, independently of inference progress.
        if (!sleeping && now >= next_progress) {
            const int percent = int(std::clamp<int64_t>(
                (scan_ms - (next_scan - now)) * 100 / (scan_ms - progress_ms), 0, 100));
            set_scan_progress(percent);
            next_progress = now + progress_ms;
        }
        // Yield until the next deadline. In standby only the motion probe sets the wake time.
        int64_t next = next_probe;
        if (!sleeping) {
            next = std::min({next, next_scan, next_progress});
            if (!retry_at_probe) next = std::min(next, last_change + quiet_ms);
        }
        const int64_t wait_ms = std::max<int64_t>(1, next - clock_ms());
        vTaskDelay(std::max<TickType_t>(1, pdMS_TO_TICKS(wait_ms)));
    }
}
} // namespace

// Bring up the hardware and models before starting the vision worker and camera scheduler.
extern "C" void app_main() {
    esp_err_t oled = start_display();
    if (oled != ESP_OK)
        ESP_LOGW(TAG, "OLED unavailable (%s); check SDA21 / SCL47. Messages continue on UART.", esp_err_to_name(oled));
    show("STARTING", "Checking camera");
    if (!esp_psram_is_initialized()) {
        show("PSRAM ERROR", "Check N16R8 settings");
        return;
    }
    if (start_power_control() != ESP_OK)
        ESP_LOGW(TAG, "Frequency scaling unavailable; continuing with SDK clocks");
    if (start_camera() != ESP_OK) {
        show("CAMERA ERROR", "Check camera ribbon");
        return;
    }
    show("STARTING", "Loading detectors");
    if (!start_vision()) {
        show("VISION ERROR", "Check PSRAM settings");
        return;
    }
    // The worker signals when the scheduler can reuse its JPEG buffer in PSRAM.
    snapshot.buf = static_cast<uint8_t *>(
        heap_caps_malloc(jpeg_capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    finished = xSemaphoreCreateBinary();
    if (!snapshot.buf || !finished ||
        xTaskCreatePinnedToCore(run_vision, "camera_vision", 16384, nullptr, 2, &worker, 1) != pdPASS) {
        show("VISION ERROR", "Scan memory low");
        return;
    }
    show("READY", "Watching for objects");
    monitor_camera();
}
