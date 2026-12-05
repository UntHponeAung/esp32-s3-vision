// Drive the 128 × 32 OLED and share the serial port with the USB camera preview.
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <array>
#include <cstring>
#include <string>
#include <string_view>

#include "driver/i2c_master.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

namespace {
// UART0 carries both logs and JPEGs. Keep four short log lines while a preview packet is in flight.
struct DeferredLog { char text[144]; };
constexpr unsigned log_capacity = 4;
StaticQueue_t log_queue_storage;
uint8_t log_bytes[log_capacity * sizeof(DeferredLog)];
QueueHandle_t deferred_logs;
std::atomic<unsigned> missed_logs{0};
std::atomic<bool> sending_packet{false};

// Print the waiting lines and report how many were dropped once the queue filled.
void flush_deferred_logs() {
    DeferredLog line;
    for (unsigned i = 0; i < log_capacity && xQueueReceive(deferred_logs, &line, 0) == pdTRUE; ++i)
        std::fputs(line.text, stdout);
    unsigned missed = missed_logs.exchange(0);
    if (missed) std::fprintf(stdout, "preview: %u additional log lines omitted\n", missed);
}

// Give diagnostics a turn on stdout when the preview sender leaves the port free.
int console_log(const char *format, va_list args) {
    if (!sending_packet.load() && ftrylockfile(stdout) == 0) {
        flush_deferred_logs();
        int written = std::vprintf(format, args);
        funlockfile(stdout);
        return written;
    }
    // Store a short copy so the calling task can carry on while a JPEG is transmitting.
    DeferredLog line{};
    int length = std::vsnprintf(line.text, sizeof(line.text), format, args);
    if (length < 0) return length;
    if (size_t(length) >= sizeof(line.text)) line.text[sizeof(line.text) - 2] = '\n';
    if (xQueueSend(deferred_logs, &line, 0) != pdTRUE) ++missed_logs;
    return length;
}
} // namespace

// Route ESP-IDF logs through the same output lock as USB previews.
void start_preview_console() {
    deferred_logs = xQueueCreateStatic(
        log_capacity, sizeof(DeferredLog), log_bytes, &log_queue_storage);
    esp_log_set_vprintf(console_log);
}

// Reserve stdout for the whole packet so log text cannot split a JPEG.
void preview_packet_begin() {
    flockfile(stdout);
    sending_packet.store(true); // The sender can also trigger a diagnostic while it holds the lock.
    std::fflush(stdout);
}

// Flush waiting diagnostics after the packet, then let other tasks write to stdout.
void preview_packet_end() {
    flush_deferred_logs();
    std::fflush(stdout);
    sending_packet.store(false);
    funlockfile(stdout);
}

namespace {
constexpr char TAG[] = "display";
constexpr auto OLED_SDA = GPIO_NUM_21;
constexpr auto OLED_SCL = GPIO_NUM_47;
using Packet = std::array<uint8_t, 1 + 128 * 4>; // One I²C control byte and four 8-pixel pages.
std::string last_heading, last_body;
bool showing_search = false;
Packet screen{0x40}, previous{};
bool previous_valid = false;
bool want_sleep = false;
enum class Panel { Awake, Asleep, Unknown };
Panel panel = Panel::Unknown;
int scan_percent = -1;
bool results_enabled = true;
StaticSemaphore_t mutex_storage;
SemaphoreHandle_t oled_mutex;
// The scheduler and vision task share the framebuffer and I²C device.
struct DisplayGuard {
    // Hold the display until this call has finished changing and sending pixels.
    DisplayGuard() {
        xSemaphoreTake(oled_mutex, portMAX_DELAY);
    }

    // Release the lock on every exit path, including an early return.
    ~DisplayGuard() {
        xSemaphoreGive(oled_mutex);
    }
};
i2c_master_dev_handle_t display = nullptr;
extern const uint8_t font[64][5];

} // namespace

// Find the SSD1306 on I²C and initialise it for this 32-row panel.
esp_err_t start_display() {
    // Create the lock before the first OLED call, even if the device is unplugged.
    oled_mutex = xSemaphoreCreateMutexStatic(&mutex_storage);
    DisplayGuard guard;
    i2c_master_bus_handle_t bus = nullptr;
    i2c_master_bus_config_t pins{};
    pins.i2c_port = I2C_NUM_1; // The camera uses the other controller.
    pins.sda_io_num = OLED_SDA;
    pins.scl_io_num = OLED_SCL;
    pins.clk_source = I2C_CLK_SRC_DEFAULT;
    pins.glitch_ignore_cnt = 7;
    pins.flags.enable_internal_pullup = true;
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&pins, &bus), TAG, "OLED bus");

    // The address strap selects 0x3C or 0x3D. Use the first one that answers.
    i2c_device_config_t device{};
    device.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    device.scl_speed_hz = 100000;
    for (uint8_t address : {0x3C, 0x3D}) {
        if (i2c_master_probe(bus, address, 40) != ESP_OK) continue;
        device.device_address = address;
        ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &device, &display), TAG, "OLED device");
        // Set the multiplex ratio to 32 rows, enable the charge pump and select horizontal addressing.
        const uint8_t setup[] = {
            0x00, 0xae, 0xd5, 0x80, 0xa8, 0x1f, 0xd3, 0x00, 0x40, 0x8d, 0x14, 0x20,
            0x00, 0xa1, 0xc8, 0xda, 0x02, 0x81, 0x8f, 0xd9, 0xf1, 0xdb, 0x40, 0xa4,
            0xa6, 0x2e, 0xaf
        };
        esp_err_t err = i2c_master_transmit(display, setup, sizeof(setup), 150);
        if (err == ESP_OK) {
            panel = Panel::Awake;
            ESP_LOGI(TAG, "OLED ready at 0x%02x", address);
            return ESP_OK;
        }
        i2c_master_bus_rm_device(display);
        display = nullptr;
        i2c_del_master_bus(bus);
        return err;
    }
    i2c_del_master_bus(bus);
    return ESP_ERR_NOT_FOUND;
}

// Draw the 5 × 7 font into the pixel buffer. Each byte covers eight vertical pixels.
static void draw(uint8_t *pixels, int x, int y, std::string_view text, int scale = 1) {
    for (char character : text) {
        unsigned char c = character;
        if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
        if (c < ' ' || c > '_') c = '?';
        for (int col = 0; col < 5; ++col) {
            uint8_t bits = font[c - ' '][col];
            for (int row = 0; row < 7; ++row) {
                if (!(bits & (1u << row))) continue;
                // A scale of two turns each lit font pixel into a 2 × 2 square.
                for (int dy = 0; dy < scale; ++dy)
                    for (int dx = 0; dx < scale; ++dx) {
                        int px = x + col * scale + dx, py = y + row * scale + dy;
                        if (static_cast<unsigned>(px) < 128 && static_cast<unsigned>(py) < 32)
                            pixels[128 * (py / 8) + px] |= 1u << (py % 8);
                    }
            }
        }
        x += 6 * scale;
    }
}

// Clear the bottom 24 pixels and keep the scan bar in the top eight.
static void clear_result() {
    std::fill(screen.begin() + 129, screen.end(), 0);
}

// Fill the top-page bar as the next scan deadline approaches.
static void draw_progress(int percent) {
    scan_percent = std::clamp(percent, -1, 100);
    uint8_t *top = screen.data() + 1;
    std::fill_n(top, 128, 0);
    if (scan_percent < 0) return;
    // Use a bitmap for "Scanning..." because the text font only includes uppercase letters.
    static constexpr uint8_t heading[] = {
        0x46, 0x49, 0x49, 0x49, 0x31, 0, 0x38, 0x44, 0x44, 0x44, 0x20, 0, // Sc
        0x20, 0x54, 0x54, 0x54, 0x78, 0, 0x7c, 0x08, 0x04, 0x04, 0x78, 0, // an
        0x7c, 0x08, 0x04, 0x04, 0x78, 0, 0, 0x44, 0x7d, 0x40, 0, 0,       // ni
        0x7c, 0x08, 0x04, 0x04, 0x78, 0, 0x0c, 0x52, 0x52, 0x52, 0x3e, 0, // ng
        0, 0x60, 0x60, 0, 0, 0, 0, 0x60, 0x60, 0, 0, 0, 0, 0x60, 0x60, 0, 0 // ...
    };
    std::copy_n(heading, sizeof(heading), top);
    constexpr int left = 69, right = 127;
    top[left] = top[right] = 0x7e;
    int filled = scan_percent * (right - left - 1) / 100;
    for (int x = left + 1; x < right; ++x)
        top[x] = x <= left + filled ? 0x7e : 0x42;
}

// Send only the changed columns when the scan bar is the sole difference.
static bool flush_pixels() {
    if (previous_valid && screen == previous) return true;
    bool header_only = previous_valid &&
        std::equal(screen.begin() + 129, screen.end(), previous.begin() + 129);
    uint8_t window[] = {0x00, 0x21, 0, 127, 0x22, 0, 3};
    uint8_t strip[129];  // Control byte plus at most one page.
    const uint8_t *data = screen.data();
    size_t size = screen.size();
    if (header_only) {
        // Limit the SSD1306's address window to the changed part of the top page.
        int first = 0, last = 127;
        while (screen[1 + first] == previous[1 + first]) ++first;
        while (screen[1 + last] == previous[1 + last]) --last;
        window[2] = first;
        window[3] = last;
        window[6] = 0;
        strip[0] = 0x40;
        size = 1 + (last - first + 1);
        std::memcpy(strip + 1, screen.data() + 1 + first, size - 1);
        data = strip;
    }
    // If either transfer fails, send a full frame next time to recover from a partial write.
    if (i2c_master_transmit(display, window, sizeof(window), 150) != ESP_OK ||
        i2c_master_transmit(display, data, size, 150) != ESP_OK) {
        ESP_LOGW(TAG, "OLED pixel transfer failed");
        previous_valid = false;
        return false;
    }
    previous = screen;
    previous_valid = true;
    return true;
}

// Send the panel ON or OFF command and record whether the transfer succeeded.
static void set_panel(Panel target) {
    const uint8_t command[] = {0x00, static_cast<uint8_t>(target == Panel::Asleep ? 0xae : 0xaf)};
    if (i2c_master_transmit(display, command, sizeof(command), 150) == ESP_OK) {
        panel = target;
    } else {
        panel = Panel::Unknown;
        ESP_LOGW(TAG, "OLED power command failed");
    }
}

// On wake, send fresh pixels before lighting the panel so the old result never flashes.
static void present() {
    if (!display || want_sleep) return;
    if (flush_pixels() && panel != Panel::Awake) set_panel(Panel::Awake);
}

// Drop the old result when entering or leaving standby and apply the requested panel state.
void set_oled_sleep(bool sleep) {
    DisplayGuard guard;
    if (want_sleep != sleep) {
        want_sleep = sleep;
        clear_result();
        last_heading.clear();
        last_body.clear();
        showing_search = false;
        draw_progress(scan_percent < 0 ? -1 : 0);
        previous_valid = false;
    }
    if (!display) return;
    if (want_sleep) {
        if (panel != Panel::Asleep) set_panel(Panel::Asleep);
    } else {
        present();
    }
}

// Update the top page while the camera scheduler counts down to the next scan.
void set_scan_progress(int percent) {
    DisplayGuard guard;
    if (want_sleep) return;
    if (std::clamp(percent, -1, 100) != scan_percent) draw_progress(percent);
    present(); // Retry a failed transfer even if the percentage is unchanged.
}

// Log a changed message and fit its heading and body below the scan bar.
static void show_lines(const char *heading, const char *body) {
    if (showing_search || heading != last_heading || body != last_body) {
        ESP_LOGI(TAG, "%s | %s", heading, body);
        last_heading = heading;
        last_body = body;
    }
    showing_search = false;
    if (display) {
        constexpr size_t columns = 21;
        clear_result();
        uint8_t *pixels = screen.data() + 1;
        std::string_view title = std::string_view(heading).substr(0, columns);
        std::string_view line = std::string_view(body).substr(0, columns);
        draw(pixels, (128 - 6 * static_cast<int>(title.size())) / 2, line.empty() ? 17 : 8, title);
        size_t space = line.rfind(' ');
        if (space != std::string_view::npos && line.size() >= 4 && line.substr(line.size() - 3) == "/10") {
            // Leave the face label on the left and give the score twice the normal text size.
            draw(pixels, 2, 22, line.substr(0, space));
            auto score = line.substr(space + 1);
            draw(pixels, 128 - 12 * static_cast<int>(score.size()), 17, score, 2);
        } else {
            draw(pixels, (128 - 6 * static_cast<int>(line.size())) / 2, 21, line);
        }
        present();
    }
}

// The scheduler closes this gate on standby so a late vision result cannot redraw the screen.
void set_result_updates(bool enabled) {
    DisplayGuard guard;
    results_enabled = enabled;
}

// Show startup and camera status whenever the screen is awake.
void show(const char *heading, const char *body) {
    DisplayGuard guard;
    if (!want_sleep) show_lines(heading, body);
}

// Show a detector message only while the scheduler accepts results.
void show_vision(const char *heading, const char *body) {
    DisplayGuard guard;
    if (!want_sleep && results_enabled) show_lines(heading, body);
}

// Show the object and its measured details, with room for a face result from the same frame.
void show_objects(const char *heading, const char *detail, const char *face) {
    DisplayGuard guard;
    if (want_sleep || !results_enabled) return;
    char summary[46];
    std::snprintf(summary, sizeof(summary), "%s%s%s", detail, *face ? " | " : "", face);
    if (showing_search || heading != last_heading || summary != last_body) {
        ESP_LOGI(TAG, "%s | %s", heading, summary);
        last_heading = heading;
        last_body = summary;
    }
    showing_search = false;
    if (!display) return;
    clear_result();
    // Clip each row to the 21 characters that fit at normal size.
    auto row = [&](int y, const char *text) {
        draw(screen.data() + 1, 1, y, std::string_view(text).substr(0, 21));
    };
    row(8, heading);
    row(*face ? 16 : 21, detail);
    if (*face) row(24, face);
    present();
}

// With no match, show a small camera view and a hint based on its brightness and contrast.
void show_search(const uint8_t *rgb, int width, int height) {
    DisplayGuard guard;
    if (want_sleep || !results_enabled || !rgb || width <= 0 || height <= 0) return;
    if (!showing_search) ESP_LOGI(TAG, "NO MATCH | Camera preview");
    showing_search = true;
    if (!display) return;

    constexpr int preview_w = 32, preview_h = 24;
    // The Bayer pattern varies the threshold across 4 × 4 pixels to suggest shades on a one-bit OLED.
    constexpr uint8_t bayer[4][4] = {
        {0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}
    };
    clear_result();
    uint8_t *pixels = screen.data() + 1;
    int center_sum = 0, center_count = 0, darkest = 255, brightest = 0;
    // Average four samples per preview pixel to preserve detail when shrinking the image.
    for (int y = 0; y < preview_h; ++y) {
        int y1 = (4 * y + 1) * height / (4 * preview_h),
            y2 = (4 * y + 3) * height / (4 * preview_h);
        for (int x = 0; x < preview_w; ++x) {
            int x1 = (4 * x + 1) * width / (4 * preview_w),
                x2 = (4 * x + 3) * width / (4 * preview_w);

            // Convert RGB to brightness using integer weights that sum to 256.
            auto luma = [&](int col, int row) {
                const auto *p = rgb + 3 * (row * width + col);
                return (77 * p[0] + 150 * p[1] + 29 * p[2]) >> 8;
            };
            int value = (luma(x1, y1) + luma(x2, y1) + luma(x1, y2) + luma(x2, y2)) / 4;
            if (value > 16 * bayer[y % 4][x % 4] + 7)
                pixels[128 * (1 + y / 8) + x] |= 1u << (y % 8);
            darkest = std::min(darkest, value);
            brightest = std::max(brightest, value);
            if (x >= preview_w / 4 && x < 3 * preview_w / 4 &&
                y >= preview_h / 4 && y < 3 * preview_h / 4) {
                center_sum += value;
                ++center_count;
            }
        }
    }
    // Check the centre for low light, then the whole image for poor contrast.
    const char *hint = "CENTER ITEM";
    if (center_sum < 32 * center_count) hint = "ADD LIGHT";
    else if (brightest - darkest < 14) hint = "CHECK LENS";

    draw(pixels, 37, 8, "NO OBJECT");
    draw(pixels, 37, 16, "OR FACE");
    draw(pixels, 37, 24, hint);
    present();
}

namespace {
// Five pixel columns per glyph, in ASCII order from space to underscore.
const uint8_t font[64][5] = {
    {0,0,0,0,0}, {0,0,0x5f,0,0}, {0,7,0,7,0}, {0x14,0x7f,0x14,0x7f,0x14},
    {0x24,0x2a,0x7f,0x2a,0x12}, {0x23,0x13,8,0x64,0x62}, {0x36,0x49,0x55,0x22,0x50}, {0,0,7,0,0},
    {0,0x1c,0x22,0x41,0}, {0,0x41,0x22,0x1c,0}, {0x14,8,0x3e,8,0x14}, {8,8,0x3e,8,8},
    {0,0x40,0x30,0,0}, {8,8,8,8,8}, {0,0x60,0x60,0,0}, {0x20,0x10,8,4,2},
    {0x3e,0x51,0x49,0x45,0x3e}, {0,0x42,0x7f,0x40,0}, {0x42,0x61,0x51,0x49,0x46},
    {0x21,0x41,0x45,0x4b,0x31}, {0x18,0x14,0x12,0x7f,0x10}, {0x27,0x45,0x45,0x45,0x39},
    {0x3c,0x4a,0x49,0x49,0x30}, {1,0x71,9,5,3}, {0x36,0x49,0x49,0x49,0x36}, {6,0x49,0x49,0x29,0x1e},
    {0,0x36,0x36,0,0}, {0,0x40,0x36,0,0}, {8,0x14,0x22,0x41,0}, {0x14,0x14,0x14,0x14,0x14},
    {0,0x41,0x22,0x14,8}, {2,1,0x51,9,6}, {0x32,0x49,0x79,0x41,0x3e},
    {0x7e,9,9,9,0x7e}, {0x7f,0x49,0x49,0x49,0x36}, {0x3e,0x41,0x41,0x41,0x22},
    {0x7f,0x41,0x41,0x22,0x1c}, {0x7f,0x49,0x49,0x49,0x41}, {0x7f,9,9,9,1},
    {0x3e,0x41,0x49,0x49,0x7a}, {0x7f,8,8,8,0x7f}, {0,0x41,0x7f,0x41,0},
    {0x20,0x40,0x41,0x3f,1}, {0x7f,8,0x14,0x22,0x41}, {0x7f,0x40,0x40,0x40,0x40},
    {0x7f,2,0x0c,2,0x7f}, {0x7f,4,8,0x10,0x7f}, {0x3e,0x41,0x41,0x41,0x3e},
    {0x7f,9,9,9,6}, {0x3e,0x41,0x51,0x21,0x5e}, {0x7f,9,0x19,0x29,0x46},
    {0x46,0x49,0x49,0x49,0x31}, {1,1,0x7f,1,1}, {0x3f,0x40,0x40,0x40,0x3f},
    {0x1f,0x20,0x40,0x20,0x1f}, {0x7f,0x20,0x18,0x20,0x7f}, {0x63,0x14,8,0x14,0x63},
    {3,4,0x78,4,3}, {0x61,0x51,0x49,0x45,0x43}, {0,0x7f,0x41,0x41,0}, {2,4,8,0x10,0x20},
    {0,0x41,0x41,0x7f,0}, {4,2,1,2,4}, {0x40,0x40,0x40,0x40,0x40},
};
} // namespace
