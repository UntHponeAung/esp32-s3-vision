#include <algorithm>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <vector>
#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_rom_crc.h"
#include "jpeg_decoder.h"
#include <atomic>
#include <cmath>
#include <cstdio>
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

// The display, scan scheduler and shared serial console live in the other two firmware files.
void show_vision(const char *heading, const char *body);
void show_search(const uint8_t *rgb, int width, int height);
void show_objects(const char *heading, const char *detail, const char *face);
bool scan_is_current();
void start_preview_console();
void preview_packet_begin();
void preview_packet_end();

namespace {
// Each change between active and standby advances this counter. Odd values mean standby.
std::atomic<unsigned> input_epoch{0};
}

namespace usb_preview {
enum class Slot { idle, requested, filling, ready, sending };
std::atomic<Slot> slot{Slot::idle};
TaskHandle_t sender = nullptr;
constexpr size_t capacity = 192 * 1024;  // Matches the VGA capture and viewer limit.
struct Packet {
    uint8_t *jpeg = nullptr;
    size_t length = 0;
    int faces = 0;
    unsigned epoch = 0;
    char caption[241]{};
};
Packet packet;

// Advance by the number of bytes UART accepted so a short write keeps its place in the JPEG.
bool write_all(const void *data, size_t size) {
    const auto *bytes = static_cast<const uint8_t *>(data);
    while (size) {
        int sent = uart_write_bytes(UART_NUM_0, bytes, size);
        if (sent <= 0 || size_t(sent) > size) return false;
        bytes += sent;
        size -= sent;
    }
    return true;
}

// Reserve the single preview slot. Further requests can wait for the viewer to ask again.
void request() {
    Slot expected = Slot::idle;
    if (!sender || !slot.compare_exchange_strong(expected, Slot::requested)) return;
    if (input_epoch.load() & 1u) xTaskNotifyGive(sender);
}

// Wake the sender if a pending picture request now needs a standby reply.
void standby_changed() {
    if (sender && slot.load() == Slot::requested) xTaskNotifyGive(sender);
}

// Copy a requested JPEG before the vision worker releases its scan snapshot.
void offer(const camera_fb_t &frame, int faces, const char *caption = nullptr) {
    if (slot.load() != Slot::requested || !frame.buf || frame.len < 4 || frame.len > capacity ||
        frame.buf[0] != 0xff || frame.buf[1] != 0xd8) return;
    const unsigned epoch = input_epoch.load();
    if ((epoch & 1u) || !scan_is_current()) return;
    Slot expected = Slot::requested;
    if (!slot.compare_exchange_strong(expected, Slot::filling)) return;
    // Allocate the preview buffer on the first request and reuse it for later pictures.
    if (!packet.jpeg) packet.jpeg = static_cast<uint8_t *>(
        heap_caps_malloc(capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!packet.jpeg) {
        slot.store(Slot::idle);
        ESP_LOGW("preview", "No PSRAM for the optional preview frame");
        return;
    }
    std::memcpy(packet.jpeg, frame.buf, frame.len);
    packet.length = frame.len;
    packet.faces = faces;
    packet.epoch = epoch;
    std::snprintf(packet.caption, sizeof(packet.caption), "%.240s", caption ? caption : "");
    // If the scan expired during the copy, keep the request open for a fresh frame.
    slot.store(scan_is_current() ? Slot::ready : Slot::requested);
    xTaskNotifyGive(sender);
}

// Claim the slot for one reply. A standby request can be answered without a picture.
void send_one() {
    Slot expected = slot.load();
    const bool has_frame = expected == Slot::ready;
    if (!has_frame && (expected != Slot::requested || !(input_epoch.load() & 1u))) return;
    if (!slot.compare_exchange_strong(expected, Slot::sending)) return;

    char caption[272], header[64];
    int caption_len = 0, header_len = 0;
    // The viewer uses the JPEG checksum to check the transfer and match the caption to the frame.
    if (has_frame) {
        const uint32_t crc = esp_rom_crc32_le(0, packet.jpeg, packet.length);
        header_len = std::snprintf(header, sizeof(header), "\nECAM1 %u %08x %d\n",
                                   unsigned(packet.length), unsigned(crc), packet.faces);
        if (packet.caption[0])
            caption_len = std::snprintf(caption, sizeof(caption), "\nECAP1 %08x %s\n", unsigned(crc), packet.caption);
    }
    // Recheck standby after taking the console lock. Once the header goes out, finish that packet.
    preview_packet_begin();
    const unsigned epoch = input_epoch.load();
    bool sent = true, needs_fresh_frame = false;
    if (epoch & 1u) {
        constexpr char notice[] = "\nESTANDBY\n";
        sent = write_all(notice, sizeof(notice) - 1);
    } else if (has_frame && packet.epoch == epoch) {
        sent = header_len > 0 && size_t(header_len) < sizeof(header) &&
               caption_len >= 0 && size_t(caption_len) < sizeof(caption) &&
               (!caption_len || write_all(caption, size_t(caption_len))) &&
               write_all(header, size_t(header_len)) && write_all(packet.jpeg, packet.length);
    } else {
        needs_fresh_frame = true;
    }
    preview_packet_end();
    slot.store(needs_fresh_frame ? Slot::requested : Slot::idle);
    if (needs_fresh_frame) standby_changed();
    if (!sent) ESP_LOGW("preview", "Incomplete USB preview packet");
}

// Sleep until the vision or input task has something for UART to send.
void run(void *) {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        send_one();
    }
}

// Start a low-priority sender so a slow serial link can run alongside inference.
void start() {
    if (xTaskCreate(run, "preview_tx", 3584, nullptr, 1, &sender) == pdPASS)
        start_preview_console();
    else {
        sender = nullptr;
        ESP_LOGW("preview", "USB preview unavailable; local detection and teaching continue");
    }
}
} // namespace usb_preview

namespace face_scan {
constexpr int w = 224, h = 168, pad = 74, stride = w + 2 * pad, rows = h + 2 * pad;
constexpr int depth = 6, trees = 468, leaves = 1 << depth, tree_bytes = leaves * 8;
constexpr int limit = 96;
constexpr float min_votes = 10.0f;
extern const uint8_t weights[] asm("_binary_facefinder_bin_start");
extern const uint8_t weights_end[] asm("_binary_facefinder_bin_end");

struct Vote {
    float x, y, size, q;
    int turn = 0;
};
struct Match {
    int x1, y1, x2, y2;
    float support;
    int turn;
};
static uint8_t *gray = nullptr;

// Check the embedded face cascade before reserving its padded grayscale buffer in PSRAM.
bool begin() {
    // Each tree contains 63 comparison pairs, 64 leaf scores and an exit threshold.
    if (reinterpret_cast<uintptr_t>(weights_end) - reinterpret_cast<uintptr_t>(weights) !=
            16 + trees * tree_bytes ||
        weights[0] != 3 || weights[8] != depth || weights[12] != (trees & 255) || weights[13] != (trees >> 8))
        return false;
    if (!gray)
        gray = static_cast<uint8_t *>(heap_caps_malloc(rows * stride, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (gray)
        std::memset(gray, 114, rows * stride);
    return gray != nullptr;
}

// Average four samples per thumbnail pixel. The gray border gives edge windows room to extend past the image.
void thumbnail(const uint8_t *p, int iw, int ih) {
    for (int y = 0; y < h; ++y) {
        auto *row = gray + (pad + y) * stride + pad;
        int y1 = (4 * y + 1) * ih / (4 * h), y2 = (4 * y + 3) * ih / (4 * h);
        for (int x = 0; x < w; ++x) {
            int x1 = (4 * x + 1) * iw / (4 * w), x2 = (4 * x + 3) * iw / (4 * w);
            // Weight green most heavily when converting a camera pixel to luminance.
            auto lum = [&](int px, int py) {
                const auto *rgb = p + 3 * (py * iw + px);
                return (77 * rgb[0] + 150 * rgb[1] + 29 * rgb[2]) >> 8;
            };
            row[x] = (lum(x1, y1) + lum(x2, y1) + lum(x1, y2) + lum(x2, y2)) / 4;
        }
    }
}

// Only the first twelve trees have an offset table. Most candidate windows fail early.
constexpr int cached_trees = 12;
static int offsets[cached_trees][leaves - 1][2];

// Rotate and scale each pair of sample points once for all windows in this pass.
void cache_offsets(int size, int sine, int cosine) {
    int sn = size * sine, cs = size * cosine;
    for (int t = 0; t < cached_trees; ++t) {
        auto *codes = reinterpret_cast<const int8_t *>(weights + 16 + t * tree_bytes);
        for (int j = 0; j < leaves - 1; ++j, codes += 4) {
            for (int k = 0; k < 2; ++k) {
                int dy = (cs * codes[k * 2] - sn * codes[k * 2 + 1]) >> 16;
                int dx = (sn * codes[k * 2] + cs * codes[k * 2 + 1]) >> 16;
                offsets[t][j][k] = dy * stride + dx;
            }
        }
    }
}

// Score one candidate window, stopping at the first tree whose running total misses its threshold.
inline float score_at(int y, int x, int s, int sine, int cosine) {
    const uint8_t *tree = weights + 16;
    float total = 0, threshold = 0;
    const uint8_t *center = gray + y * stride + x;
    int sn = s * sine, cs = s * cosine;
    for (int t = 0; t < trees; ++t, tree += tree_bytes) {
        int node = 1;
        // The first trees use offsets from the window centre. Later trees calculate just the nodes visited.
        if (t < cached_trees) {
            for (int d = 0; d < depth; ++d) {
                const int *at = offsets[t][node - 1];
                node = node * 2 + (center[at[0]] <= center[at[1]]);
            }
        } else
            for (int d = 0; d < depth; ++d) {
                const auto *v = reinterpret_cast<const int8_t *>(tree + 4 * (node - 1));
                int y1 = y + ((cs * v[0] - sn * v[1]) >> 16);
                int x1 = x + ((sn * v[0] + cs * v[1]) >> 16);
                int y2 = y + ((cs * v[2] - sn * v[3]) >> 16);
                int x2 = x + ((sn * v[2] + cs * v[3]) >> 16);
                node = node * 2 + (gray[y1 * stride + x1] <= gray[y2 * stride + x2]);
            }
        // The cascade stores its leaf scores and thresholds as packed floats.
        float leaf;
        std::memcpy(&leaf, tree + 4 * (leaves - 1) + 4 * (node - leaves), sizeof(leaf));
        std::memcpy(&threshold, tree + tree_bytes - 4, sizeof(threshold));
        total += leaf;
        if (total <= threshold)
            return 0;
    }
    return total - threshold;
}

// Measure the fraction of the two square windows covered by their intersection.
float iou(const Vote &a, const Vote &b) {
    const float width =
        std::min(a.x + a.size / 2, b.x + b.size / 2) - std::max(a.x - a.size / 2, b.x - b.size / 2);
    const float height =
        std::min(a.y + a.size / 2, b.y + b.size / 2) - std::max(a.y - a.size / 2, b.y - b.size / 2);
    if (width <= 0 || height <= 0)
        return 0;
    float area = width * height;
    return area / (a.size * a.size + b.size * b.size - area);
}

// Sweep the thumbnail at one angle and combine overlapping hits into face candidates.
int scan(int sine, int cosine, Vote (&clusters)[limit]) {
    Vote hits[limit];
    int count = 0;
    // Increase both the window size and its step so large faces take fewer positions to check.
    for (float scale = 16; scale <= 252; scale *= 1.12f) {
        int size = static_cast<int>(scale);
        cache_offsets(size, sine, cosine);
        int margin = sine && cosine ? (size * 182 + 255) / 256 : (size + 1) / 2; // enclosing rotated square
        float step = 0.10f * scale;
        for (float y = scale * 0.5f + 1; y <= rows - scale * 0.5f - 1; y += step) {
            int iy = static_cast<int>(y);
            if (iy < pad || iy >= pad + h || iy < margin || iy >= rows - margin)
                continue;
            for (float x = scale * 0.5f + 1; x <= stride - scale * 0.5f - 1; x += step) {
                int ix = static_cast<int>(x);
                if (ix < pad || ix >= pad + w || ix < margin || ix >= stride - margin)
                    continue;
                float q = score_at(iy, ix, size, sine, cosine);
                if (q > 0 && count < limit)
                    hits[count++] = {x, y, scale, q};
            }
        }
    }
    // Grow each group through neighbours above 0.30 overlap. Two hits and a total score of ten qualify.
    int output = 0;
    bool used[limit]{};
    for (int i = 0; i < count; ++i) {
        if (used[i])
            continue;
        int group[limit], n = 1;
        group[0] = i;
        used[i] = true;
        Vote sum{};
        for (int j = 0; j < n; ++j) {
            const Vote &v = hits[group[j]];
            sum.x += v.x;
            sum.y += v.y;
            sum.size += v.size;
            sum.q += v.q;
            for (int k = i + 1; k < count; ++k) {
                if (!used[k] && iou(v, hits[k]) > 0.3f) {
                    used[k] = true;
                    group[n++] = k;
                }
            }
        }
        if (n >= 2 && sum.q >= min_votes)
            clusters[output++] = {sum.x / n, sum.y / n, sum.size / n, sum.q};
    }
    return output;
}

// Keep the stronger box when different search angles find the same face.
void merge(const Vote &vote, std::vector<Vote> &out) {
    for (auto &old : out) {
        // A tilted search can also fire on the lower half of a strong upright
        // face. Merge a much weaker inner window only when most of it overlaps.
        const Vote &small = old.size < vote.size ? old : vote;
        const Vote &large = old.size < vote.size ? vote : old;
        float dx = std::min(old.x + old.size / 2, vote.x + vote.size / 2) -
                   std::max(old.x - old.size / 2, vote.x - vote.size / 2);
        float dy = std::min(old.y + old.size / 2, vote.y + vote.size / 2) -
                   std::max(old.y - old.size / 2, vote.y - vote.size / 2);
        bool inner = dx > 0 && dy > 0 && small.q < 18 && small.q < 0.5f * large.q &&
                     large.size > 1.35f * small.size && dx * dy > 0.60f * small.size * small.size;
        if (inner || iou(old, vote) > 0.30f) {
            if (vote.q > old.q)
                old = vote;
            return;
        }
    }
    if (out.size() < 10)
        out.push_back(vote);
}

// Search around a preferred orientation, then map the accepted boxes back to camera coordinates.
void run(const uint8_t *rgb, int iw, int ih, std::vector<Match> &out) {
    out.clear();
    thumbnail(rgb, iw, ih);
    Vote clusters[limit];
    std::vector<Vote> accepted;
    // Remember the last search orientation across frames. A miss advances it by a quarter turn.
    static int preferred = 0;
    // Rotate the sample offsets, then record the nearest quarter turn for reading the face crop.
    auto search = [&](int turn, int sine, int cosine, int nearest) {
        int sn = sine, cs = cosine;
        switch (turn) {
            case 1:
                sn = cosine;
                cs = -sine;
                break;
            case 2:
                sn = -sine;
                cs = -cosine;
                break;
            case 3:
                sn = -cosine;
                cs = sine;
                break;
        }
        int n = scan(sn, cs, clusters);
        for (int i = 0; i < n; ++i) {
            clusters[i].turn = (turn + nearest + 4) % 4;
            merge(clusters[i], accepted);
        }
    };
    // Try five angles around the preferred turn. If all miss, check upright before advancing.
    search(preferred, 0, 256, 0);
    search(preferred, 142, 212, 0);
    search(preferred, -142, 212, 0);
    search(preferred, 212, 142, 1);
    search(preferred, -212, 142, -1);
    if (accepted.empty() && preferred != 0) {
        search(0, 0, 256, 0);
        if (!accepted.empty()) preferred = 0;
    }
    if (accepted.empty()) preferred = (preferred + 1) % 4;
    for (const auto &v : accepted) {
        // Map the horizontal limits from the padded thumbnail back to camera pixels.
        auto x = [&](float a) { return std::clamp(int((a - pad) * iw / w), 0, iw - 1); };
        // Clip the vertical limits too, since an edge detection can extend into the padding.
        auto y = [&](float a) { return std::clamp(int((a - pad) * ih / h), 0, ih - 1); };
        out.push_back(
            {x(v.x - v.size / 2), y(v.y - v.size / 2), x(v.x + v.size / 2), y(v.y + v.size / 2), v.q, v.turn});
    }
}
} // namespace face_scan

// The crop borrows the decoded frame. Signed strides give it an upright view without copying pixels.
struct FaceCrop {
    const uint8_t *origin = nullptr;
    int width = 0, height = 0, x_stride = 0, y_stride = 0;

    // Use the signed strides to read an upright pixel directly from the shared RGB frame.
    const uint8_t *pixel(int x, int y) const {
        return origin + 3 * (x * x_stride + y * y_stride);
    }
};

// Choose the corner and strides that make the detected quarter turn read upright.
FaceCrop upright_crop(const uint8_t *rgb, int width, const face_scan::Match &f) {
    const int w = f.x2 - f.x1 + 1, h = f.y2 - f.y1 + 1;
    // Locate the starting corner in the original RGB frame.
    auto at = [&](int x, int y) { return rgb + 3 * (y * width + x); };
    switch (f.turn) {
        case 1: return {at(f.x1, f.y2), h, w, -width, 1};
        case 2: return {at(f.x2, f.y2), w, h, -1, -width};
        case 3: return {at(f.x2, f.y1), h, w, width, -1};
        default: return {at(f.x1, f.y1), w, h, 1, width};
    }
}

// The starter model expects the same grayscale features used to fit its weights.
namespace starter {
constexpr int side = 40, cells = 16, bins = 19, low = 8;
constexpr int dimensions = cells * bins + low * low;

// Build the 368 input features from one 40 × 40 view of the face.
static void describe(const FaceCrop &crop, bool mirror, float *out) {
    uint8_t p[side][side];
    float mean = 0, squared = 0;
    const float bw = crop.width - 1, bh = crop.height - 1;
    // Interpolate between four camera pixels so crops of different sizes share one sampling grid.
    for (int j = 0; j < side; ++j) {
        for (int i = 0; i < side; ++i) {
            const float u = ((mirror ? side - 1 - i : i) + 0.5f) / side;
            const float v = (j + 0.5f) / side;
            const float x = u * bw;
            const float y = v * bh;
            const int x0 = int(x), y0 = int(y);
            const int x1 = std::min(crop.width - 1, x0 + 1), y1 = std::min(crop.height - 1, y0 + 1);
            // Use the same integer luminance weights as the training code.
            auto lum = [&](int px, int py) {
                auto q = crop.pixel(px, py);
                return float((77 * q[0] + 150 * q[1] + 29 * q[2]) >> 8);
            };
            const float dx = x - x0, dy = y - y0;
            const float value = (1 - dy) * ((1 - dx) * lum(x0, y0) + dx * lum(x1, y0)) +
                              dy * ((1 - dx) * lum(x0, y1) + dx * lum(x1, y1));
            p[j][i] = uint8_t(value + 0.5f);
            mean += p[j][i];
            squared += p[j][i] * p[j][i];
        }
    }
    // The last 64 features record mean brightness in 5 × 5 tiles, relative to the whole crop.
    std::fill(out, out + dimensions, 0.0f);
    mean /= side * side;
    const float sd = std::sqrt(std::max(36.0f, squared / (side * side) - mean * mean));
    for (int j = 0; j < side; ++j)
        for (int i = 0; i < side; ++i) {
            const int tile = (j / 5) * low + i / 5;
            out[cells * bins + tile] += (p[j][i] - mean) / (25 * sd);
        }
    constexpr float co[] = {1.0f, .92388f, .70711f, .38268f, 0, -.38268f, -.70711f, -.92388f};
    constexpr float si[] = {0, .38268f, .70711f, .92388f, 1.0f, .92388f, .70711f, .38268f};
    constexpr int rx[] = {-1, 0, 1, 1, 1, 0, -1, -1}, ry[] = {-1, -1, -1, 0, 1, 1, 1, 0};
    // Each 10 × 10 cell records edge direction, local texture and contrast.
    for (int j = 1; j < side - 1; ++j)
        for (int i = 1; i < side - 1; ++i) {
            float *f = out + ((j / 10) * 4 + i / 10) * bins;
            int gx = int(p[j][i + 1]) - p[j][i - 1], gy = int(p[j + 1][i]) - p[j - 1][i];
            int best = 0;
            float maximum = 0;
            for (int k = 0; k < 8; ++k) {
                const float dot = std::fabs(gx * co[k] + gy * si[k]);
                if (dot > maximum) {
                    maximum = dot;
                    best = k;
                }
            }
            f[best] += maximum;
            int count = 0, changes = 0;
            // Walk the eight neighbours in order. More than two brightness transitions use the catch-all bin.
            bool previous = p[j + ry[7]][i + rx[7]] >= p[j][i];
            for (int k = 0; k < 8; ++k) {
                bool high = p[j + ry[k]][i + rx[k]] >= p[j][i];
                changes += high != previous;
                count += high;
                previous = high;
            }
            f[8 + (changes <= 2 ? count : 9)] += 1;
            f[18] += (std::abs(gx) + std::abs(gy)) / sd;
        }
    // Normalise the edge and texture counts in each cell separately, as in training.
    for (int c = 0; c < cells; ++c) {
        float *f = out + c * bins;
        float energy = 1, total = 1;
        for (int k = 0; k < 8; ++k) energy += f[k];
        for (int k = 8; k < 18; ++k) total += f[k];
        for (int k = 0; k < 8; ++k) f[k] /= energy;
        for (int k = 8; k < 18; ++k) f[k] /= total;
        f[18] /= total;
    }
}
} // namespace starter
namespace starter {
extern const uint8_t blob[] asm("_binary_starter_bin_start");
extern const uint8_t blob_end[] asm("_binary_starter_bin_end");

// Read one packed float from flash with memcpy so the address can be unaligned.
float parameter(size_t i) {
    float value;
    std::memcpy(&value, blob + 8 + 4 * i, sizeof(value));
    return value;
}

// Check the weight file layout, finite coefficients and increasing cutoffs for scores 1 to 10.
bool valid() {
    if (blob_end - blob != 8 + 4 * (10 + 3 * dimensions) || std::memcmp(blob, "OMI1", 4) ||
        blob[4] != (dimensions & 255) || blob[5] != (dimensions >> 8) || blob[6] != 1 || blob[7] != 0)
        return false;
    for (int i = 0; i < 10 + 3 * dimensions; ++i)
        if (!std::isfinite(parameter(i))) return false;
    for (int i = 2; i <= 9; ++i)
        if (parameter(i) <= parameter(i - 1)) return false;
    return true;
}
} // namespace starter

// Estimate this crop's rating from the OMI panel data. Zero means the model cannot score it.
int starter_score(const FaceCrop &crop) {
    using namespace starter;
    static const bool ready = valid();
    if (!ready || !crop.origin || crop.width < 39 || crop.height < 39) return 0;
    float direct[dimensions], mirrored[dimensions];
    describe(crop, false, direct);
    describe(crop, true, mirrored);
    // Average the original and mirrored features before applying the fitted linear weights.
    float rating = parameter(0);
    for (int i = 0; i < dimensions; ++i) {
        float f = (direct[i] + mirrored[i]) * 0.5f;
        float standardized = (f - parameter(10 + i)) * parameter(10 + dimensions + i);
        rating += std::clamp(standardized, -4.0f, 4.0f) * parameter(10 + 2 * dimensions + i);
    }
    // Nine cutoffs map the fitted value onto the ten display scores.
    int score = 1;
    while (score < 10 && rating > parameter(score)) ++score;
    return score;
}

// Teaching stores small contrast-normalised grids in flash, with up to eight examples per label.
namespace face_votes {
constexpr int side = 6, dims = side * side, capacity = 8, minimum = 3;
constexpr const char *names[] = {"UGLY", "AVERAGE", "BEAUTIFUL"};
constexpr char keys[] = "UAB";
constexpr uint32_t format = 0x46563031;  // FV01
using Feature = int8_t[dims];
struct Bank {
    uint32_t version = format;
    uint8_t count[3]{}, next[3]{};
    Feature sample[3][capacity]{};
};
Bank bank;
nvs_handle_t store;
bool storage_open = false, data_valid = false;
// A key released just after a scan must survive until the next 3 s capture.
constexpr int64_t fresh_ms = 4000;

// Use the same monotonic millisecond clock as the scan timestamps.
int64_t clock_ms() { return esp_timer_get_time() / 1000; }

// Check the flash record before trusting its circular-buffer indices or feature values.
bool valid(const Bank &b) {
    if (b.version != format) return false;
    for (int c = 0; c < 3; ++c) {
        if (b.count[c] > capacity || b.next[c] >= capacity) return false;
        if (b.count[c] < capacity && b.next[c] != b.count[c]) return false;
        for (int i = 0; i < b.count[c]; ++i)
            for (int v : b.sample[c][i])
                if (v < -100 || v > 100) return false;
    }
    return true;
}

// Update the RAM copy only after the replacement examples have been committed to flash.
bool save(const Bank &replacement) {
    if (!storage_open) return false;
    if (nvs_set_blob(store, "examples", &replacement, sizeof(replacement)) != ESP_OK ||
        nvs_commit(store) != ESP_OK) return false;
    bank = replacement;
    data_valid = true;
    return true;
}

// Take four brightness samples in each of 36 cells, inset from the edges of the face box.
bool feature(const FaceCrop &crop, Feature &out) {
    if (!crop.origin) return false;
    int bw = crop.width - 1, bh = crop.height - 1;
    if (bw < 38 || bh < 38) return false;
    float ox = 0.15f * bw, oy = 0.18f * bh;
    float ax = 0.70f * bw, by = 0.68f * bh;
    float grid[dims], sum = 0, sum2 = 0;
    int clipped = 0;
    for (int y = 0; y < side; ++y)
        for (int x = 0; x < side; ++x) {
            int cell = 0;
            for (int sy = 0; sy < 2; ++sy)
                for (int sx = 0; sx < 2; ++sx) {
                    float u = (x + 0.25f + 0.5f * sx) / side;
                    float v = (y + 0.25f + 0.5f * sy) / side;
                    int px = std::lround(ox + ax * u), py = std::lround(oy + by * v);
                    auto p = crop.pixel(px, py);
                    int lum = (77 * p[0] + 150 * p[1] + 29 * p[2]) >> 8;
                    cell += lum;
                    if (lum < 12 || lum > 244) ++clipped;
                }
            float v = cell * 0.25f;
            grid[y * side + x] = v;
            sum += v;
            sum2 += v * v;
        }
    // Reject poor exposure, low contrast or more than a quarter of samples near black or white.
    float mean = sum / dims, variance = sum2 / dims - mean * mean;
    if (mean < 28 || mean > 227 || variance < 64 || clipped > dims) return false;
    float scale = 40 / std::sqrt(variance);
    for (int i = 0; i < dims; ++i)
        out[i] = static_cast<int8_t>(std::clamp(std::lround((grid[i] - mean) * scale), -100L, 100L));
    return true;
}

// Use the smaller mean squared distance from the direct and mirrored grids.
int distance2(const Feature &a, const Feature &b) {
    int direct = 0, mirrored = 0;
    for (int i = 0; i < dims; ++i) {
        int diff = a[i] - b[i];
        int flip = a[i] - b[(i / side) * side + side - 1 - i % side];
        direct += diff * diff;
        mirrored += flip * flip;
    }
    return std::min(direct, mirrored) / dims;
}

// Require at least three examples of every label before using personal scores.
bool trained() {
    return bank.count[0] >= minimum && bank.count[1] >= minimum && bank.count[2] >= minimum;
}

// Average the two closest examples per label so filling one label bank gives it no extra votes.
int personal_score(const Feature &f) {
    constexpr int anchors[] = {1, 5, 10};
    constexpr int floor[] = {1, 4, 7}, ceiling[] = {3, 6, 10};
    int best = 100000, runner_up = 100000, group = 0;
    float sum = 0, weights = 0;
    for (int c = 0; c < 3; ++c) {
        int first = 100000, second = 100000;
        for (int i = 0; i < bank.count[c]; ++i) {
            int d = distance2(f, bank.sample[c][i]);
            if (d < first) {
                second = first;
                first = d;
            } else if (d < second) second = d;
        }
        int d = (first + second) / 2;
        if (d < best) {
            runner_up = best;
            best = d;
            group = c;
        } else if (d < runner_up) runner_up = d;
        float weight = 1.0f / (d + 25.0f);
        sum += weight * anchors[c];
        weights += weight;
    }
    // Defer to the starter score when even the nearest label is distant or two labels almost tie.
    if (best > 24 * 24 || runner_up <= best * 1.35f + 25) return 0;
    int score = static_cast<int>(std::lround(sum / weights));
    // Preserve the matched category when the other two groups pull in opposite directions.
    return std::clamp(score, floor[group], ceiling[group]);
}

struct Command {
    char key = 0;
    int64_t at = 0;
    unsigned epoch = 0;
};
QueueHandle_t commands = nullptr;
TaskHandle_t input_task = nullptr;
Command pending, deferred;
std::atomic<int> held_class{-1};  // -2 = held too long
bool use_uart = false, use_button = false;

// Map a BOOT hold to a label. Short taps and holds of 4.5 seconds or more save nothing.
int button_class(int64_t held) {
    if (held < 200) return -1;
    if (held < 1200) return 0;
    if (held < 2400) return 1;
    return held < 4500 ? 2 : -2;
}

// Keep only the newest teaching key, tagged with its time and standby generation.
void post(char key, unsigned epoch) {
    Command cmd{key, clock_ms(), epoch};
    xQueueOverwrite(commands, &cmd);
}

// Read one batch of serial commands. A preview request can still be serviced during standby.
void poll_uart(unsigned epoch, bool allow_teaching) {
    uint8_t bytes[32];
    size_t n = 0;
    if (uart_get_buffered_data_len(UART_NUM_0, &n) != ESP_OK || n == 0) return;
    if (n > sizeof(bytes)) {
        uart_flush_input(UART_NUM_0);
        return;
    }
    int read = uart_read_bytes(UART_NUM_0, bytes, n, 0);
    char key = 0;
    bool request_picture = false;
    // Allow a preview and one teaching key in the batch. Reject ambiguous teaching input.
    for (int i = 0; i < read; ++i) {
        char k = static_cast<char>(bytes[i]);
        if (k == ' ' || k == '\r' || k == '\n' || k == '\t') continue;
        if (k >= 'a' && k <= 'z') k -= ('a' - 'A');
        if (k == 'P') {
            request_picture = true;
            continue;
        }
        if (!allow_teaching) continue;
        if (key || (k != 'U' && k != 'A' && k != 'B' && k != 'X')) return;
        key = k;
    }
    if (request_picture) usb_preview::request();
    if (key && storage_open) post(key, epoch);
}

// Poll BOOT and UART while active and wait for a motion-probe notification in standby.
void inputs(void *) {
    if (use_uart) usb_preview::start();
    unsigned previous = ~0u;
    bool stable = false, raw = false, armed = false;
    int64_t changed = 0, pressed = 0;
    for (;;) {
        const unsigned epoch = input_epoch.load();
        const bool transitioned = epoch != previous;
        previous = epoch;
        if (epoch & 1u) {
            if (transitioned) usb_preview::standby_changed();
            if (use_uart) poll_uart(epoch, false);
            // Park until a mode change or a motion check finds waiting serial input.
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        if (transitioned) {
            // A BOOT press already held at wake must be released before it can teach a label.
            stable = raw = use_button && gpio_get_level(GPIO_NUM_0) == 0;
            armed = !stable;
            changed = pressed = clock_ms();
            held_class.store(-1);
        }
        // On wake, accept a preview request but discard teaching keys received in standby.
        if (use_uart) poll_uart(epoch, !transitioned || epoch == 0);
        if (use_button) {
            int64_t now = clock_ms();
            bool down = gpio_get_level(GPIO_NUM_0) == 0;
            if (raw != down) {
                raw = down;
                changed = now;
            }
            // Debounce both edges for 35 ms. A stable release submits the label for that hold time.
            if (raw != stable && now - changed >= 35) {
                stable = raw;
                if (stable) pressed = changed;
                else {
                    int label = button_class(changed - pressed);
                    if (armed && label >= 0) post(keys[label], epoch);
                    armed = true;  // Ignore a button already down when this task starts.
                }
            }
            held_class.store(stable && armed ? button_class(now - pressed) : -1);
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
    }
}

char message[40]{};
int64_t message_until = 0, clear_until = -1;

// Keep a teaching message on screen briefly and log the three example counts.
const char *notify(const char *text) {
    std::snprintf(message, sizeof(message), "%s", text);
    message_until = clock_ms() + 1500;
    ESP_LOGI("face-teach", "%s; examples U/A/B %u/%u/%u", message,
             unsigned(bank.count[0]), unsigned(bank.count[1]), unsigned(bank.count[2]));
    return message;
}

// Reject near-duplicates across all labels before saving a teaching example.
const char *teach(int c, const Feature &f) {
    for (int j = 0; j < 3; ++j)
        for (int i = 0; i < bank.count[j]; ++i) {
            if (distance2(f, bank.sample[j][i]) <= 4 * 4)
                return notify(j == c ? "VARY THE VIEW" : "CONFLICTING LABEL");
        }
    // Replace the oldest example once this label has filled its eight slots.
    Bank next = bank;
    std::memcpy(next.sample[c][next.next[c]], f, sizeof(f));
    next.next[c] = (next.next[c] + 1) % capacity;
    if (next.count[c] < capacity) ++next.count[c];
    if (!save(next)) return notify("SAVE ERROR");
    char status[32];
    std::snprintf(status, sizeof(status), "SAVED %s %u", names[c], unsigned(bank.count[c]));
    return notify(status);
}
} // namespace face_votes

// Load saved examples, then start the available BOOT and serial controls.
void start_ratings() {
    using namespace face_votes;
    if (nvs_flash_init() == ESP_OK && nvs_open("facevotes", NVS_READWRITE, &store) == ESP_OK) {
        storage_open = true;
        Bank loaded;
        size_t n = sizeof(loaded);
        esp_err_t result = nvs_get_blob(store, "examples", &loaded, &n);
        // A missing record means the bank is empty. A malformed record needs an explicit reset.
        data_valid = result == ESP_ERR_NVS_NOT_FOUND || (result == ESP_OK && n == sizeof(loaded) && valid(loaded));
        if (data_valid && result == ESP_OK) bank = loaded;
    }
    if (!storage_open) ESP_LOGW("face-teach", "NVS unavailable; using the starter rating model");
    else if (!data_valid) ESP_LOGW("face-teach", "Unreadable examples; X then X resets this feature");
    gpio_config_t gpio{};
    gpio.pin_bit_mask = 1ULL << GPIO_NUM_0;
    gpio.mode = GPIO_MODE_INPUT;
    gpio.pull_up_en = GPIO_PULLUP_ENABLE;
    use_button = storage_open && gpio_config(&gpio) == ESP_OK;
    use_uart = uart_is_driver_installed(UART_NUM_0) ||
               uart_driver_install(UART_NUM_0, 512, 0, 0, nullptr, 0) == ESP_OK;
    if (use_uart) uart_flush_input(UART_NUM_0);
    if (!use_uart && !use_button) return;
    // A length-one queue links the input task to the next eligible frame.
    commands = xQueueCreate(1, sizeof(Command));
    if (!commands || xTaskCreate(inputs, "face_keys", 2560, nullptr, 2, &input_task) != pdPASS) {
        if (commands) vQueueDelete(commands);
        commands = nullptr;
        input_task = nullptr;
        ESP_LOGW("face-teach", "Serial preview and training inputs unavailable");
    }
}

// Advance the generation so a key press or queued JPEG cannot carry over to a new active period.
void set_input_standby(bool standby) {
    using namespace face_votes;
    if (bool(input_epoch.load() & 1u) == standby) return;
    input_epoch.fetch_add(1);
    held_class.store(-1);
    if (input_task) xTaskNotifyGive(input_task);
}

// Let a standby motion probe wake the input task only when serial bytes are waiting.
void poll_standby_preview() {
    using namespace face_votes;
    size_t bytes = 0;
    if (input_task && use_uart && (input_epoch.load() & 1u) &&
        uart_get_buffered_data_len(UART_NUM_0, &bytes) == ESP_OK && bytes)
        xTaskNotifyGive(input_task);
}

// Attach a command to the first usable frame captured at or after the key press.
void begin_rating_frame(int64_t captured_ms) {
    using namespace face_votes;
    const unsigned epoch = input_epoch.load();
    static unsigned last_frame_epoch = 0;
    if (epoch != last_frame_epoch) {
        deferred = {};
        clear_until = -1;
        message_until = 0;
        last_frame_epoch = epoch;
    }
    pending = {};
    Command next;
    if (commands && xQueueReceive(commands, &next, 0) == pdTRUE) deferred = next;
    // Discard commands after a capture failure, a standby change or four seconds without a matching frame.
    if (captured_ms < 0 || (epoch & 1u) || deferred.epoch != epoch ||
        captured_ms - deferred.at > fresh_ms) deferred = {};
    if (deferred.key && captured_ms >= deferred.at) {
        pending = deferred;
        deferred = {};
    }
}

// Show what releasing BOOT now would teach, including when a long hold cancels.
const char *rating_button_hint() {
    int held = face_votes::held_class.load();
    static const char *hints[] = {"RELEASE: UGLY", "RELEASE: AVERAGE", "RELEASE: BEAUTIFUL"};
    if (held == -2) return "RELEASE TO CANCEL";
    return held >= 0 ? hints[held] : nullptr;
}

// Handle teaching first, then score a single face that passes the crop checks.
const char *rate_face(const FaceCrop &crop, int face_count) {
    using namespace face_votes;
    Command cmd = pending;
    pending = {};
    int64_t now = clock_ms();

    if (!scan_is_current()) return nullptr;
    if (cmd.epoch != input_epoch.load()) cmd.key = 0;
    // Require a second X within five seconds before replacing the saved examples with an empty bank.
    if (cmd.key == 'X') {
        if (now > clear_until) {
            clear_until = now + 5000;
            return notify("PRESS X TO CLEAR");
        }
        clear_until = -1;
        return notify(save(Bank{}) ? "RATINGS CLEARED" : "SAVE ERROR");
    }
    if (cmd.key) clear_until = -1;
    if (cmd.key && !data_valid) return notify("RESET LABELS X X");
    Feature f{};
    bool eligible = face_count == 1 && feature(crop, f);
    if (cmd.key && !eligible) return notify("NEED ONE CLEAR FACE");
    if (cmd.key) {
        const char *p = std::strchr(keys, cmd.key);
        if (p) return teach(static_cast<int>(p - keys), f);
    }
    if (!eligible) return nullptr;
    if (const char *hint = rating_button_hint()) return hint;
    if (now < message_until) return message;
    // Try the taught examples first. An untrained or uncertain match falls back to the starter weights.
    int score = data_valid && trained() ? personal_score(f) : 0;
    if (!score) score = starter_score(crop);
    if (!score) return "RATING UNAVAILABLE";
    int category = score <= 3 ? 0 : (score <= 6 ? 1 : 2);
    static char result[22];
    std::snprintf(result, sizeof(result), "%s %d/10", names[category], score);
    return result;
}

#include "dl_detect_yolo11_postprocessor.hpp"
#include "dl_image_preprocessor.hpp"
#include "dl_model_base.hpp"

struct ObjectBox {
    const char *label;
    float confidence;
    int x1, y1, x2, y2;  // Inclusive bounds in the original camera frame.
};

namespace objects {
// Align the INT8 model in flash so ESP-DL can read its weights there and leave PSRAM for frames and activations.
asm(".pushsection .rodata.object_model,\"a\"\n"
    ".balign 16\n"
    ".global camera_object_model\n"
    "camera_object_model:\n"
    ".incbin \"coco320.espdl\"\n"
    ".popsection\n");
extern const char weights[] asm("camera_object_model");
dl::Model *net = nullptr;
dl::image::ImagePreprocessor *input = nullptr;
dl::detect::yolo11PostProcessor *output = nullptr;
constexpr const char *labels[] = {
    "person", "bicycle", "car", "motorcycle", "airplane", "bus", "train", "truck", "boat", "traffic light",
    "fire hydrant", "stop sign", "parking meter", "bench", "bird", "cat", "dog", "horse", "sheep", "cow",
    "elephant", "bear", "zebra", "giraffe", "backpack", "umbrella", "handbag", "tie", "suitcase", "frisbee",
    "skis", "snowboard", "sports ball", "kite", "baseball bat", "baseball glove", "skateboard", "surfboard",
    "tennis racket", "bottle", "wine glass", "cup", "fork", "knife", "spoon", "bowl", "banana", "apple",
    "sandwich", "orange", "broccoli", "carrot", "hot dog", "pizza", "donut", "cake", "chair", "couch",
    "potted plant", "bed", "dining table", "toilet", "tv", "laptop", "mouse", "remote", "keyboard",
    "cell phone", "microwave", "oven", "toaster", "sink", "refrigerator", "book", "clock", "vase", "scissors",
    "teddy bear", "hair drier", "toothbrush"
};
static_assert(sizeof(labels) / sizeof(labels[0]) == 80, "Expected 80 COCO categories");
}

// Load the detector once and check its tensor layout before exposing it to the scan task.
bool start_objects() {
    using namespace objects;
    static dl::Model model(weights, fbs::MODEL_LOCATION_IN_FLASH_RODATA, 0,
                           dl::MEMORY_MANAGER_GREEDY, nullptr, false);
    if (model.get_inputs().size() != 1 || model.get_outputs().size() != 6) return false;
    const auto *tensor = model.get_inputs().begin()->second;
    if (!tensor || !tensor->data || tensor->shape != std::vector<int>({1, 320, 320, 3})) return false;
    for (const auto &item : model.get_outputs())
        if (!item.second || !item.second->data) return false;
    model.minimize();
    // Letterbox the frame to 320 × 320. Filter at 0.35 confidence and suppress overlapping boxes at 0.65 IoU.
    static dl::image::ImagePreprocessor preprocess(&model, {0, 0, 0}, {255, 255, 255});
    preprocess.enable_letterbox({114, 114, 114});
    static dl::detect::yolo11PostProcessor postprocess(&model, &preprocess, 0.35f, 0.65f, 10,
        {{8, 8, 4, 4}, {16, 16, 8, 8}, {32, 32, 16, 16}});
    net = &model;
    input = &preprocess;
    output = &postprocess;
    return true;
}

// Run one RGB frame through the detector and return up to ten boxes in camera coordinates.
size_t detect_objects(uint8_t *rgb, int width, int height, ObjectBox (&boxes)[10]) {
    using namespace objects;
    if (!net || !rgb || width < 1 || height < 1 || width > 65535 || height > 65535) return 0;
    dl::image::img_t image = {rgb, static_cast<uint16_t>(width), static_cast<uint16_t>(height),
                              dl::image::DL_IMAGE_PIX_TYPE_RGB888};
    input->preprocess(image);
    net->run();
    output->clear_result();
    output->postprocess();
    size_t count = 0;
    // The postprocessor maps boxes back through the letterbox padding. Ignore malformed detections.
    for (const auto &hit : output->get_result(width, height)) {
        if (hit.category < 0 || hit.category >= 80 || hit.box.size() != 4) continue;
        if (hit.box[2] <= hit.box[0] || hit.box[3] <= hit.box[1]) continue;
        boxes[count++] = {labels[hit.category], hit.score, hit.box[0], hit.box[1], hit.box[2], hit.box[3]};
        if (count == 10) break;
    }
    return count;
}

// The caption describes the current detection boxes and samples their pixels for colour.
namespace scene_words {
struct Description {
    char heading[22]{}, detail[22]{}, text[241]{};
    float confidence = 0;
};

enum Color { black, white, gray, red, orange, yellow, green, teal, blue, purple, pink, brown, color_count };
constexpr const char *colors[] = {"black", "white", "gray", "red", "orange", "yellow",
    "green", "teal", "blue", "purple", "pink", "brown"};

// Classify dark and near-neutral pixels first, then use hue to separate the remaining colours.
Color pixel_color(const uint8_t *p) {
    const int r = p[0], g = p[1], b = p[2];
    const int hi = std::max({r, g, b}), lo = std::min({r, g, b}), range = hi - lo;
    if (hi < 40) return black;
    if (range < std::max(18, hi / 5)) return lo > 195 ? white : gray;
    int hue;
    if (hi == r) hue = 60 * (g - b) / range;
    else if (hi == g) hue = 120 + 60 * (b - r) / range;
    else hue = 240 + 60 * (r - g) / range;
    if (hue < 0) hue += 360;
    if (hue < 15 || hue >= 340) return hi > 180 && lo > 84 ? pink : red;
    if (hue < 46) return hi < 155 ? brown : orange;
    if (hue < 70) return yellow;
    if (hue < 165) return green;
    if (hue < 196) return teal;
    if (hue < 255) return blue;
    return hue >= 311 ? pink : purple;
}

struct Palette {
    const char *first = nullptr, *second = nullptr;
    const char *short_name = "";
};

// Estimate the colours near the box centre from a 7 × 7 grid.
Palette center_colors(const uint8_t *rgb, int stride, const ObjectBox &b) {
    if (!rgb || b.x2 - b.x1 < 7 || b.y2 - b.y1 < 7) return {};
    int votes[color_count]{};
    // Sample the middle half of a box. Edge pixels often belong to the background.
    for (int row = 0; row < 7; ++row)
        for (int col = 0; col < 7; ++col) {
            int x = b.x1 + (7 + 2 * col) * (b.x2 - b.x1) / 26;
            int y = b.y1 + (7 + 2 * row) * (b.y2 - b.y1) / 26;
            ++votes[pixel_color(rgb + 3 * (size_t(y) * stride + x))];
        }
    int first = 0, second = 1;
    if (votes[second] > votes[first]) std::swap(first, second);
    for (int i = 2; i < color_count; ++i) {
        if (votes[i] > votes[first]) {
            second = first;
            first = i;
        } else if (votes[i] > votes[second]) second = i;
    }
    // Name one colour at 29 votes. Name a pair if the runner-up has 12 and together they have 38.
    if (votes[first] >= 29) return {colors[first], nullptr, colors[first]};
    if (votes[second] >= 12 && votes[first] + votes[second] >= 38)
        return {colors[first], colors[second], "mixed"};
    return {nullptr, nullptr, "mixed"};
}

// Pick the words before a COCO label, including labels normally counted in pairs.
const char *article(const char *label) {
    if (std::strcmp(label, "scissors") == 0 || std::strcmp(label, "skis") == 0)
        return "a pair of";
    if (std::strcmp(label, "broccoli") == 0) return "some";
    return std::strchr("aeiou", label[0]) ? "an" : "a";
}

// Format repeated detections for the caption, including irregular plurals such as people and mice.
void counted_label(char (&out)[40], const char *label, int quantity, bool more) {
    const char *prefix = article(label);
    if (quantity == 1) {
        if (more) {
            if (std::strcmp(prefix, "some") == 0) prefix = "more";
            else if (std::strcmp(prefix, "a pair of") == 0) prefix = "another pair of";
            else prefix = "another";
        }
        std::snprintf(out, sizeof(out), "%s %s", prefix, label);
        return;
    }
    const char *suffix = "s";
    if (std::strcmp(prefix, "a pair of") == 0) suffix = "";
    if (std::strcmp(label, "person") == 0) { label = "people"; suffix = ""; }
    else if (std::strcmp(label, "knife") == 0) { label = "knives"; suffix = ""; }
    else if (std::strcmp(label, "mouse") == 0) { label = "mice"; suffix = ""; }
    else if (std::strcmp(label, "sheep") == 0) suffix = "";
    else if (std::strcmp(label, "broccoli") == 0) { label = "pieces of broccoli"; suffix = ""; }
    else if (std::strcmp(label, "bus") == 0 || std::strcmp(label, "wine glass") == 0 ||
             std::strcmp(label, "sandwich") == 0 || std::strcmp(label, "toothbrush") == 0 ||
             std::strcmp(label, "couch") == 0 || std::strcmp(label, "bench") == 0) suffix = "es";
    std::snprintf(out, sizeof(out), "%d%s %s%s%s", quantity, more ? " more" : "",
        std::strcmp(prefix, "a pair of") == 0 ? "pairs of " : "", label, suffix);
}

// Count both end pixels because camera box coordinates are inclusive.
int area(const ObjectBox &b) {
    return (b.x2 - b.x1 + 1) * (b.y2 - b.y1 + 1);
}

struct Position { const char *where, *horizontal, *prep; };

// Use the box centre to choose one of nine frame regions and a shorter horizontal label for the OLED.
Position position(const ObjectBox &b, int w, int h) {
    const int xthird = std::min(2, 3 * (b.x1 + b.x2 + 1) / (2 * w));
    const int ythird = std::min(2, 3 * (b.y1 + b.y2 + 1) / (2 * h));
    static constexpr const char *positions[3][3] = {
        {"upper left", "upper center", "upper right"},
        {"left", "center", "right"},
        {"lower left", "lower center", "lower right"}
    };
    return {positions[ythird][xthird], positions[1][xthird],
            ythird == 1 && xthird != 1 ? "on the" : "in the"};
}

// Treat these large support surfaces as background when choosing a subject.
bool is_furniture_backdrop(const char *label) {
    return std::strcmp(label, "dining table") == 0 || std::strcmp(label, "bed") == 0 ||
           std::strcmp(label, "couch") == 0;
}

constexpr float confident = 0.60f;

// Track class and position together so a second cup can replace a cup already in view.
struct Track {
    ObjectBox last{};
    int missed = 0;
    bool awaiting_confidence = false;
};

struct ObjectHistory {
    Track tracks[20]{}; // Ten current detections and ten from the preceding scan.
    bool have_baseline = false;
    int focus = -1;

    // Only boxes of the same class can match. Score their overlap as intersection divided by union.
    static float overlap(const ObjectBox &a, const ObjectBox &b) {
        if (std::strcmp(a.label, b.label) != 0) return 0;
        const int width = std::max(0, std::min(a.x2, b.x2) - std::max(a.x1, b.x1) + 1);
        const int height = std::max(0, std::min(a.y2, b.y2) - std::max(a.y1, b.y1) + 1);
        const int common = width * height;
        return float(common) / (area(a) + area(b) - common);
    }

    // Match boxes across scans and decide whether a new arrival should take the display.
    int select(const ObjectBox *boxes, int n) {
        int slot[10];
        std::fill_n(slot, n, -1);
        bool claimed[20]{};
        // Pair boxes from the largest overlap down, stopping when no match exceeds 0.20.
        for (;;) {
            float best = 0.20f;
            int hit = -1, track = -1;
            for (int i = 0; i < n; ++i) {
                if (slot[i] >= 0) continue;
                for (int j = 0; j < 20; ++j) {
                    if (claimed[j] || !tracks[j].last.label) continue;
                    const float match = overlap(tracks[j].last, boxes[i]);
                    if (match > best) {
                        best = match;
                        hit = i;
                        track = j;
                    }
                }
            }
            if (hit < 0) break;
            slot[hit] = track;
            claimed[track] = true;
        }
        // Allow one missed scan before forgetting an object and releasing its slot.
        for (int j = 0; j < 20; ++j) {
            if (!tracks[j].last.label || claimed[j]) continue;
            if (++tracks[j].missed >= 2) {
                tracks[j] = {};
                if (focus == j) focus = -1;
            }
        }

        int newcomer = -1, current = -1;
        for (int i = 0; i < n; ++i) {
            // The first scan sets the baseline. Only boxes first seen later can take priority as newcomers.
            if (slot[i] < 0) {
                int j = 0;
                while (j < 20 && tracks[j].last.label) ++j;
                if (j == 20) continue;
                slot[i] = j;
                tracks[j].awaiting_confidence = have_baseline;
            }
            Track &t = tracks[slot[i]];
            t.last = boxes[i];
            t.missed = 0;
            if (slot[i] == focus) current = i;
            if (t.awaiting_confidence && boxes[i].confidence >= confident) {
                // Prefer other classes over a person, and a person over a table, bed or couch.
                auto priority = [](const ObjectBox &b) {
                    if (is_furniture_backdrop(b.label)) return 0;
                    return std::strcmp(b.label, "person") == 0 ? 1 : 2;
                };
                if (newcomer < 0 || priority(boxes[i]) > priority(boxes[newcomer]) ||
                    (priority(boxes[i]) == priority(boxes[newcomer]) &&
                     boxes[i].confidence > boxes[newcomer].confidence)) newcomer = i;
                t.awaiting_confidence = false;
            }
        }
        // A newcomer needs 0.60 confidence to take focus. An existing subject can keep it down to 0.50.
        have_baseline = true;
        if (newcomer >= 0) {
            focus = slot[newcomer];
            return newcomer;
        }
        return current >= 0 && boxes[current].confidence >= 0.50f ? current : -1;
    }
};

// For the default subject, prefer a confident box, then a non-person class, then area times confidence.
bool prefer_primary(const ObjectBox &candidate, const ObjectBox &current) {
    const bool strong = candidate.confidence >= confident, current_strong = current.confidence >= confident;
    if (strong != current_strong) return strong;
    const bool person = std::strcmp(candidate.label, "person") == 0;
    const bool current_person = std::strcmp(current.label, "person") == 0;
    if (person != current_person) return !person;
    return area(candidate) * candidate.confidence > area(current) * current.confidence;
}

// Choose a subject and build both the two OLED lines and the longer USB caption.
Description describe(const uint8_t *rgb, int w, int h, const ObjectBox *boxes, int count,
                     ObjectHistory *history = nullptr) {
    Description d;
    ObjectBox visible[10]{};
    int n = 0, main = 0;
    // Clip boxes before using them as pixel addresses or counting their area.
    for (int i = 0; boxes && w > 0 && h > 0 && i < std::min(count, 10); ++i) {
        ObjectBox b = boxes[i];
        if (!b.label || !*b.label) continue;
        b.x1 = std::max(0, b.x1);
        b.y1 = std::max(0, b.y1);
        b.x2 = std::min(w - 1, b.x2);
        b.y2 = std::min(h - 1, b.y2);
        if (b.x1 > b.x2 || b.y1 > b.y2) continue;
        visible[n] = b;
        if (prefer_primary(b, visible[main])) main = n;
        ++n;
    }
    const int selected = history ? history->select(visible, n) : -1;
    if (!n) {
        std::snprintf(d.text, sizeof(d.text), "No recognized object in this frame.");
        return d;
    }

    // If a table, bed or couch covers over half the image, look for a confident object covering at least 1%.
    if (selected >= 0) main = selected;
    else if (is_furniture_backdrop(visible[main].label) && area(visible[main]) > w * h / 2) {
        int foreground = -1;
        for (int i = 0; i < n; ++i) {
            const ObjectBox &candidate = visible[i];
            if (candidate.confidence < confident || area(candidate) * 100 < w * h ||
                is_furniture_backdrop(candidate.label) || std::strcmp(candidate.label, "person") == 0) continue;
            if (foreground < 0 || area(candidate) * candidate.confidence >
                               area(visible[foreground]) * visible[foreground].confidence) foreground = i;
        }
        if (foreground >= 0) main = foreground;
    }
    const ObjectBox &b = visible[main];
    d.confidence = b.confidence;
    const Position place = position(b, w, h);
    const int pct = static_cast<int>(std::lround(100.0 * area(b) / (double(w) * h)));
    char fraction[8];
    if (!pct) std::snprintf(fraction, sizeof(fraction), "<1%%");
    else std::snprintf(fraction, sizeof(fraction), "%d%%", pct);
    const Palette color = center_colors(rgb, w, b);

    // The OLED gets the label, extra box count, colour, horizontal position and share of the frame.
    if (n > 1) std::snprintf(d.heading, sizeof(d.heading), "%.16s +%c", b.label, char('0' + n - 1));
    else std::snprintf(d.heading, sizeof(d.heading), "%.21s", b.label);
    std::snprintf(d.detail, sizeof(d.detail), "%s%s%s %s", color.short_name,
        *color.short_name ? " " : "", place.horizontal, fraction);
    const int bw = b.x2 - b.x1 + 1, bh = b.y2 - b.y1 + 1;
    const char *aspect = "";
    if (bw >= 3 * bh) aspect = "wide ";
    if (bh >= 3 * bw) aspect = "tall ";
    std::snprintf(d.text, sizeof(d.text), "I see %s %s %s %s. Its %sbox covers %s of the frame.",
        article(b.label), b.label, place.prep, place.where, aspect, fraction);
    // Leave room for the terminating byte when adding text to the fixed-size USB caption.
    auto append = [&](const char *s) {
        const size_t used = std::strlen(d.text);
        std::snprintf(d.text + used, sizeof(d.text) - used, "%s", s);
    };
    if (color.second) {
        append(" The box center looks mostly ");
        append(color.first);
        append(" and ");
        append(color.second);
        append(".");
    } else if (color.first) {
        append(" The box center looks mostly ");
        append(color.first);
        append(".");
    } else if (*color.short_name) append(" The box center looks multicolored.");

    // Group the other boxes by class and leave room to finish the caption.
    bool used[10]{};
    used[main] = true;
    int kinds = 0, shown = 0;
    char items[3][40]{};
    size_t list_bytes = 0;
    for (int i = 0; i < n && kinds < 3; ++i) {
        if (used[i]) continue;
        const char *label = visible[i].label;
        int quantity = 0;
        for (int j = i; j < n; ++j) {
            if (!used[j] && std::strcmp(visible[j].label, label) == 0) {
                ++quantity;
                used[j] = true;
            }
        }
        counted_label(items[kinds], label, quantity, std::strcmp(b.label, label) == 0);
        list_bytes += std::strlen(items[kinds]) + 5;
        if (std::strlen(d.text) + list_bytes + 24 >= sizeof(d.text)) break;
        ++kinds;
        shown += quantity;
    }
    if (kinds) {
        append(" I also spot ");
        for (int i = 0; i < kinds; ++i) {
            if (i) append(i == kinds - 1 && shown == n - 1 ? " and " : ", ");
            append(items[i]);
        }
        if (shown < n - 1) append(" and more");
        // With just one other box, include its location if the sentence still fits.
        if (n == 2) {
            const Position other = position(visible[1 - main], w, h);
            const size_t extra = std::strlen(other.prep) + std::strlen(other.where) + 4;
            if (std::strlen(d.text) + extra < sizeof(d.text)) {
                append(" ");
                append(other.prep);
                append(" ");
                append(other.where);
            }
        }
        append(".");
    }
    return d;
}
} // namespace scene_words

namespace {
bool objects_ready = false;
scene_words::ObjectHistory object_history;
constexpr size_t rgb_capacity = 640 * 480 * 3;
uint8_t *pixels = nullptr;
// TJpgDec's default 3100-byte workspace is too small for some VGA JPEG tables.
alignas(4) uint8_t jpeg_scratch[16 * 1024];
std::vector<face_scan::Match> faces;
}

// Reserve the full RGB frame once. Face detection can still run if the object model fails to load.
bool start_vision() {
    if (!face_scan::begin()) return false;
    pixels = static_cast<uint8_t *>(heap_caps_malloc(rgb_capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!pixels) return false;
    objects_ready = start_objects();
    if (!objects_ready) ESP_LOGE("objects", "Object detector unavailable; face detection active");
    start_ratings();
    return true;
}

// Drop any teaching command tied to an interrupted capture.
void skip_rating_frame() { begin_rating_frame(-1); }

// Forget the old scene so the next full scan establishes a fresh baseline.
void reset_object_history() { object_history = {}; }

// Decode one borrowed camera frame and use those pixels for the object pass, face pass and captions.
bool process_frame(const camera_fb_t &frame) {
    static bool logged_failure = false;
    if (!scan_is_current()) return true;
    if (!pixels || !frame.buf || !frame.len || frame.format != PIXFORMAT_JPEG) {
        if (!logged_failure) ESP_LOGW("vision", "Invalid frame: format=%d, bytes=%u", int(frame.format), unsigned(frame.len));
        logged_failure = true;
        return false;
    }
    // Prefer the capture timestamp over decode time when matching a teaching key to this image.
    int64_t now = esp_timer_get_time() / 1000;
    int64_t captured = static_cast<int64_t>(frame.timestamp.tv_sec) * 1000 + frame.timestamp.tv_usec / 1000;
    begin_rating_frame(captured > 0 && captured <= now ? captured : now);

    // Decode once into the reusable VGA buffer in PSRAM. Both detectors read the same RGB pixels.
    esp_jpeg_image_cfg_t cfg{};
    cfg.indata = frame.buf;
    cfg.indata_size = frame.len;
    cfg.outbuf = pixels;
    cfg.outbuf_size = rgb_capacity;
    cfg.out_format = JPEG_IMAGE_FORMAT_RGB888;
    cfg.out_scale = JPEG_IMAGE_SCALE_0;
    cfg.advanced.working_buffer = jpeg_scratch;
    cfg.advanced.working_buffer_size = sizeof(jpeg_scratch);
    esp_jpeg_image_output_t image{};
    esp_err_t decoded = esp_jpeg_decode(&cfg, &image);
    if (decoded != ESP_OK || !image.width || !image.height ||
        image.output_len != size_t(image.width) * image.height * 3 || image.output_len > rgb_capacity) {
        if (!logged_failure) ESP_LOGW("vision", "JPEG decode: %s, input=%u bytes, output=%ux%u (%u bytes)",
            esp_err_to_name(decoded), unsigned(frame.len), unsigned(image.width), unsigned(image.height), unsigned(image.output_len));
        logged_failure = true;
        // Even a JPEG the chip could not decode may help diagnose the camera in the laptop viewer.
        if (scan_is_current()) usb_preview::offer(frame, -1);
        return false;
    }
    logged_failure = false;

    // A scan can expire during inference. Recheck between stages and before publishing the result.
    if (!scan_is_current()) return true;
    ObjectBox objects[10]{};
    const int n = objects_ready ? detect_objects(pixels, image.width, image.height, objects) : 0;
    if (!scan_is_current()) return true;
    const auto scene = scene_words::describe(pixels, image.width, image.height, objects, n, &object_history);
    if (!scan_is_current()) return true;
    // Put a confident object on the OLED before the slower face search finishes.
    if (scene.confidence >= scene_words::confident) show_objects(scene.heading, scene.detail, "");

    if (!scan_is_current()) return true;
    face_scan::run(pixels, image.width, image.height, faces);
    if (!scan_is_current()) return true;
    const int count = static_cast<int>(faces.size());
    // Only a single face supplies an upright crop for rating.
    FaceCrop crop;
    if (count == 1) crop = upright_crop(pixels, image.width, faces.front());
    const char *rating = rate_face(crop, count);
    if (const char *holding = rating_button_hint()) rating = holding;
    const char *caption = objects_ready ? scene.text : "Object detector unavailable.";
    if (n == 0 && count > 0 && objects_ready) caption = "Face visible. No other object confidently identified.";

    // Teaching feedback gets the screen. A face gets the larger layout when there are no other objects.
    bool only_people = n > 0;
    for (int i = 0; i < n; ++i) {
        if (std::strcmp(objects[i].label, "person") != 0) only_people = false;
    }
    const bool teaching = rating && !std::strstr(rating, "/10");
    if (!scan_is_current()) return true;
    if (n > 0 && !teaching && !(only_people && count > 0)) {
        char face_line[22]{};
        if (count == 1) std::snprintf(face_line, sizeof(face_line), "FACE %s", rating ? rating : "DETECTED");
        if (count > 1) std::snprintf(face_line, sizeof(face_line), "%d FACES", count);
        show_objects(scene.heading, scene.detail, face_line);
    } else if (!objects_ready && count == 0 && !rating) show_vision("OBJECT MODEL ERROR", "Check serial monitor");
    else if (count == 0 && !rating) show_search(pixels, image.width, image.height);
    else if (count == 0) show_vision("NO FACE DETECTED", rating);
    else if (count > 1) show_vision("FACES DETECTED", rating ? rating : "ONE AT A TIME");
    else show_vision("FACE DETECTED", rating ? rating : "LOOK AT CAMERA");
    // The sender gets its own JPEG copy only when the viewer has requested one.
    if (scan_is_current()) usb_preview::offer(frame, count, caption);
    return true;
}
