# How a cup reaches the OLED

I wanted to slide a cup onto a table and see the cup come up first. That takes two decisions on the ESP32-S3. A change in the picture is enough to wake the screen. Putting a name on that change takes a full object scan.

Try it with the camera fixed in place. Let it scan the table once. After the display goes dark, slide the cup in from the left and leave it there. Here’s what happens to that frame.

The firmware has two ways to show a result. The OLED can update partway through the scan. The optional preview needs a finished result and its own copy of the JPEG.

```mermaid
flowchart TD
    scan["Scheduler copies a VGA JPEG"] --> objects["Vision worker runs YOLO and picks a subject"]
    objects -->|Confident subject| oled["Update OLED"]
    objects --> faces["Check the same frame for faces"]
    faces --> oled
    faces -->|Preview requested and sender free| slot["Copy JPEG, face count and caption"]
    slot --> uart["USB task sends the saved result"]
```

## 1. Start the camera and record the table

ESP-IDF calls `app_main()`. It starts the OLED, checks for external RAM (PSRAM), configures the CPU clock and sets up the OV3660 to capture 640×480 JPEGs. The sensor applies the mount’s vertical-flip and mirror settings here, so the laptop and both detectors see the same orientation.

The first full scan is due immediately. `monitor_camera()` owns the camera. `start_scan()` gives a copy of the JPEG to `run_vision()` on core 1. If the first scan recognizes the table, its box becomes part of the scene history. That history usually survives standby. [Camera and scheduler](../main/main.cpp)

## 2. Go to standby when the table stays still

While awake, the scheduler aims for one full scan every **3 seconds**. Between scans it checks for movement, normally waiting **300 ms after one check finishes** before the next. If a routine check falls within **100 ms** of an available scan and the quiet deadline allows it, the scheduler waits for that scan. Both jobs then use the same capture. A busy worker skips elapsed scan slots, so the next result comes from a fresh picture.

After **15 seconds** without an accepted change, a valid still frame sends the system into standby. The OLED receives its display-off command, normal input polling pauses, and full scans stop. The models stay loaded. The camera keeps capturing for motion checks, usually at 320×240 (QVGA). The CPU can scale down to 80 MHz. A full scan requests 240 MHz. The camera and its clock still need power for the next wake check. [Timing and power settings](../main/main.cpp)

## 3. Spot the change when the cup enters

`check_motion()` decodes an **80×60** RGB thumbnail in either mode. It scales a 640×480 (VGA) JPEG by ⅛ or a standby QVGA JPEG by ¼. `motion::compare()` averages each 2×2 patch into one cell. The cup now occupies roughly the same place on a **40×30** grid in either mode.

The code estimates the average shift in red, green and blue since the last accepted picture. It subtracts that shift before looking for a group of three neighboring changed cells. This helps a small exposure adjustment pass without waking the screen. A large brightness change can still wake it. Keeping the last accepted picture also lets a slowly moving cup build up enough difference over several checks.

The comparison needs 1,200 RGB reference cells. To look for neighbors, it only needs change flags from the current row and the two above. Those three rows take **3 × 40 = 120 bytes**, saving **1,080 bytes** over a full grid of flags.

## 4. Wake up and get the right frame

Movement wakes the OLED and requests a VGA scan as soon as the worker is available. A JPEG already on its way from the sensor can still be QVGA. `jpeg_framesize()` reads the dimensions encoded in the JPEG. The scheduler retries until it has a genuine VGA frame for recognition. If switching down to QVGA fails during standby, motion checks can carry on at VGA.

There is one camera-driver buffer. Holding it between probes keeps the camera from filling it continuously. When a scan starts, the worker gets its own JPEG bytes and capture timestamp. Now the driver can reuse its buffer while the worker reads its copy. A semaphore signals when the worker has finished. Each scan also records which awake period it belongs to. If the OLED has since gone to sleep, the old result can be dropped. [Frame handoff](../main/main.cpp)

## 5. Find the cup and decide what gets the screen

`process_frame()` decodes the VGA JPEG into a reusable RGB buffer in PSRAM. That’s **640 × 480 × 3 = 921,600 bytes** before inference. `detect_objects()` scales and pads the image into a 320×320 square. ESP-DL runs the INT8 YOLO11n model and maps its detections back to the original picture. Each detection has a label from 80 COCO classes, a confidence score and a rectangle around the object.

| Setting | What it does |
| --- | --- |
| 0.35 confidence | Filters weak candidates before the application sees them. |
| 0.65 overlap | Suppresses duplicate boxes in the same frame. Up to ten detections reach the application. |
| Greater than 0.20 overlap | Matches a box to a previous box of the same class. Overlap is the area shared by the two boxes divided by the area they cover together. |
| At least 0.60 confidence | Lets a newly seen object take priority. A selected object at this level can appear on the OLED before face detection starts. |
| At least 0.50 confidence | Lets the current subject keep priority on a later scan. Two consecutive missed scans retire its track. |

Suppose the table scores 0.90 and the new cup scores 0.72. The table matches the previous scan. The cup is new and clears 0.60, so `ObjectHistory::select()` gives it priority. On the first scan after boot there’s no earlier scene to compare. The code chooses a subject using confidence, class and box size.

`scene_words::describe()` builds the description from the label and box. It splits the frame into thirds for position and samples 49 points inside the box for colour. A 160×120 box in a VGA frame covers 6.25% of the image. For a red cup on the left, the OLED could say `red left 6%`. **6% is the box area.** A handle with background showing through it can affect the colour estimate. The longer USB caption can name other visible objects too. All of these words come from templates on the chip. [Object selection and captions](../main/vision.cpp)

## 6. Check the same picture for faces

`face_scan::run()` makes a padded 224×168 grayscale view. The pico detector compares pairs of pixels across windows of different sizes and orientations, discards unlikely windows early and groups overlapping hits. YOLO can find a person across the room while pico misses their face because it covers too few pixels.

For exactly one face, `upright_crop()` finds the corresponding region in the original RGB image. `rate_face()` checks whether the crop is usable. The starter scorer takes a 40×40 view, measures brightness patterns, gradients and texture, and combines direct and mirrored measurements with fitted weights. Nine cut points map the prediction to a score from 1 to 10. The scale comes from a panel’s ratings of synthetic study portraits. Angle and light can change the result for the same person. [How the starter score was fitted](../models/STARTER_MODEL.md)

You can also teach the board your own labels. It saves a normalized 6×6 brightness pattern for each accepted example in nonvolatile flash. Once it has at least three distinct examples in each group, it can use them for a clear match. Otherwise it uses the starter score. With both a cup and a face in view, the OLED can add the face result under the cup. With several faces, it can show a count alongside the object. [Try the face scorer on the board](BOARD_GUIDE.md)

## 7. Update the screen and optional USB preview

The 128×32 OLED uses one bit per pixel, so the picture takes **512 bytes**. `show_objects()` draws the result in the lower 24 rows. The top eight hold `Scanning...` and a bar that shows time towards the next scan slot. It advances roughly every 150 ms, including time when the worker has already finished. A mutex protects the screen buffer when the two tasks update it. For a bar-only change, the driver sends just the changed top-row columns over I²C. [OLED drawing](../main/display.cpp)

The laptop is optional. The viewer sends `P` to request a still. `usb_preview::offer()` copies that frame, its face count and its caption into a single sender-owned slot, reserving a 192 KiB JPEG buffer on first use. While the sender is busy, further requests drop. A 30 KiB JPEG needs about **2.67 seconds** on a 115200-baud serial link (30 × 1024 bytes × 10 bits ÷ 115200). The copy lets recognition carry on during the transfer.

On the wire, `ECAP1` carries the caption when available, then `ECAM1` gives the JPEG length, checksum and face count. The viewer receives that many bytes, checks the CRC and pairs the caption with its image. In standby, `ESTANDBY` tells it to clear the old still. Inference, subject selection and the decision to go to sleep all run on the board with the laptop disconnected. [USB viewer](../preview.html)

## Three things to look for on the bench

- **A quick pass can wake the screen without showing “cup”.** A motion probe saw a change. To name it, a full scan has to capture the cup before it leaves.
- **Wake time and label time are separate.** A changed thumbnail can wake the OLED. The label has to wait for the worker, a fresh VGA image, the RGB decode and YOLO.
- **The laptop can be one picture behind the OLED.** The saved caption belongs to the saved USB picture, even if another scan finishes while it’s being sent.

For the three-file build, the declarations at the top of `main.cpp` let it call functions implemented in the other two files. The component’s CMake file lists all three, and the linker connects the calls when PlatformIO builds the firmware. [Application build configuration](../main/CMakeLists.txt)
