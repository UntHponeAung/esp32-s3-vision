# What has been tested?

The main timing question was whether sending a JPEG to a laptop would hold up the next object scan. In the v14 emulator replay, **two more scans finished while one preview was being sent**. The same replay checked that a cup could wake the OLED and that recognition waited for a full-size picture.

## Does this version fit on the board?

The `human_camera` target built with PlatformIO Core 6.2.0 and ESP-IDF 5.5.3. The finished ESP32-S3 application image was **4,451,168 bytes**. It occupies **53.1%** of the 8 MiB factory app partition with all three models embedded. The ESP image checker verified the checksum and the image hash.

PlatformIO reported **60,748 bytes** of static RAM. The RGB frame and model workspaces are allocated at runtime, so that figure alone cannot tell you peak memory use during a scan. To reproduce the build, use the commands in the [README](../README.md).

## Follow the emulator replay

The ESP32-S3 emulator used 8 MB of Quad PSRAM. The physical N16R8 build uses Octal PSRAM. A fixture supplied JPEGs, modelled the camera mode changes and OLED transfers, and deliberately held a UART write for about 6.2 seconds. The firmware ran its motion comparison, object and face searches, caption code and USB handoff.

| Time in the replay | What happened |
| --- | --- |
| 3.095 s | The preview task started writing the first JPEG. |
| 5.149 s and 8.149 s | The vision worker started its next two full scans. |
| 9.293 s | The delayed transfer finished with both scans completed. The receiver verified the JPEG checksum. In the synchronous-sender control, zero scans finished during the transfer. |
| 17.148 s | The OLED turned off and the scheduler requested 320×240 standby frames. |
| 22.513 s | The fixture put a cup in the scene. |
| 22.563 s | Motion woke the OLED. The scheduler requested VGA. The camera still returned a trailing 320×240 JPEG. |
| 23.004 s | The worker received a fresh 640×480 picture. The OLED later showed `cup` and `orange center 29%`. The timestamp marks the handoff to inference. |
| 37.662 s | The scene had stayed still long enough for standby again. |

The 50 ms from the fixture changing to the OLED waking is one observation with the cup arriving at that point in the probe cycle. On hardware, an object can arrive just after a probe and wait for the next one. Display wake, submission to the worker and the first correct label are three separate events.

## What the other checks cover

| Check | Result recorded for v14 |
| --- | --- |
| Scheduling and capture | The logic passed 120 simulated timing and fault combinations. In a 63-second scenario, sharing the next scan’s frame reduced camera reads from 211 to 190. Both schedules completed 21 full scans. |
| Motion memory | Three 40-cell rows reduced the change flags from 1,200 to 120 bytes. Across 11,192 comparisons, the old and new code made the same motion decisions and retained the same reference images. |
| Slow USB sender | A sender-to-browser check overwrote the source JPEG and caption after handoff. The receiver still got the original pair. Further requests dropped while the slot was occupied. |
| Object recognition | Earlier trials with recorded images recognized an isolated banana, apple, orange, cup and pizza. In clutter, banana slices on toast and small scissors were missed. This sample is too small to estimate live accuracy. |

You can rerun the two browser parser tests from the project root with Node.js. They split headers and binary data across reads, check a known CRC, reject a damaged image and discard a caption belonging to a different image. The emulator and host figures above are historical results. Their fixtures are not packaged in this source release. [Checked-in parser tests](../tests/preview.test.cjs)

```sh
node --test tests/preview.test.cjs
```

## Check speed, accuracy and power on your board

1. **Measure recognition while awake.** Fix the camera facing a well-lit table. Move the same cup in from each of the four edges five times for 20 entries. Keep the OLED awake before each entry. Hold the cup until the first correct label or until two full scan slots have passed.
2. **Keep the misses in the count.** Film the cup and the OLED together. For each entry, record the edge, first label, time to first correct label and any miss. A wrong first label followed by a correct one is worth recording as both. Report how many of the 20 entries got the correct label within the window.
3. **Measure wake separately.** Repeat from standby. Record the time from entry to OLED wake and from entry to the first correct label. Repeat with USB preview connected to see whether the sender changes either result on the physical board.
4. **Measure current at the board input.** Compare equal-length windows in active mode and steady standby with the same supply, lighting and USB setup. Keep the board awake throughout the active window and verify the OLED stays off throughout the standby window. Record the supply voltage with the average current. The emulator did not measure physical current draw or battery life.
