# Camera verification

The recorded v14 build and emulator replay check firmware size, scheduling and USB transfers. The release includes browser parser tests. The emulator and host results below come from historical fixtures outside this release.

## Build and replay results

| Check | Recorded result |
| --- | --- |
| Firmware size | PlatformIO Core 6.2.0 and ESP-IDF 5.5.3 produced a 4,451,168-byte application with all three models, using 53.1% of the 8 MiB partition. The image checksum and hash passed. |
| Memory | The build reported 60,748 bytes of static RAM. Runtime allocations include the RGB frame and model workspaces. |
| Slow USB transfer | Two full scans finished during a 6.2-second delayed transfer. The earlier synchronous sender completed zero. The viewer received the original JPEG and caption after handoff. |
| Capture scheduling | In a 63-second replay, sharing a frame reduced camera reads from 211 to 190. Both schedules completed 21 scans. The scheduler passed 120 simulated timing and fault cases. |
| Motion memory | Three rows of change flags used 120 bytes, down from 1,200. All 11,192 comparisons matched the original decisions and reference images. |
| Recorded objects | The detector found an isolated banana, apple, orange, cup and pizza. It missed banana slices on toast and small scissors in clutter. |

The emulator used Quad PSRAM and fixture JPEGs. In one replay, a cup entered at 22.513 s, woke the OLED at 22.563 s and reached the recognition worker in a full-size frame at 23.004 s. The OLED later showed `cup` and `orange center 29%`. The physical board uses Octal PSRAM. Wake latency, live accuracy and power consumption still need hardware measurements.

## Run the available checks

From the repository root, run the [browser parser tests](../tests/preview.test.cjs) with Node.js.

```sh
node --test tests/preview.test.cjs
```

The tests cover split reads, JPEG checksums and matching captions to frames. See the [build instructions](../README.md) to compile the firmware.

## Measure on the board

1. Keep the camera facing a well-lit table. Move a cup in from each edge five times. Film the cup and OLED together. Record the first label and time to the first correct label, counting misses after two full scan slots.
2. Repeat from standby. Measure time to wake and time to recognition separately. Repeat with USB preview connected.
3. For current draw, compare equal intervals of active operation and steady standby at the same input voltage, lighting and USB setup.
