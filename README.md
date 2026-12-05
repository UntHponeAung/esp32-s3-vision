# ESP32-S3 edge vision camera

I wanted to put a cup down in front of a camera and have the screen tell me more than just “cup”. What colour is it? Where is it in the frame? And if the camera was already looking at a table, can it show me the cup first?

The ESP32-S3 takes the picture, runs the object and face detectors, and writes the result to a 0.91-inch OLED. In one emulator test, the two result lines read `cup` and `orange center 29%`. That 29% is how much of the image the cup’s bounding box covered. The colour comes from sampling pixels inside that box. The laptop is optional once the board has power.

## How a cup gets on screen

Slide a cup into view while the screen is off. A change in a thumbnail can wake the display. If the cup is still in view for the next full scan, the board can name it and show its colour and position.

```mermaid
flowchart TD
    accTitle: How a cup gets on screen
    accDescr: The awake camera checks for motion and scans full frames on separate schedules. Stillness pauses recognition until movement wakes the display. Results go to the OLED and optionally to a USB viewer.
    awake["Camera awake"] -->|At startup and about every 3 s| frame["Capture a fresh<br/>640 × 480 picture"]
    frame --> infer["Find objects, select a subject<br/>and check for faces"]
    infer --> oled["Show the result on the OLED"]
    infer -.->|Preview requested| usb["Send the picture and caption<br/>to the USB viewer"]
    awake -->|Between scans| watch["Compare small images<br/>for motion"]
    watch -->|Still for 15 s| standby["Turn off the OLED and pause full scans<br/>while watching for movement"]
    standby -->|Scene changes| awake
```

Recognition runs on the ESP32-S3. A confident object can appear on the OLED while the face check is still running. [Follow one frame through the firmware](docs/HOW_IT_WORKS.md)

## What runs at the edge?

The useful part of AIoT here is deciding **when a picture is worth processing**. A small change in the scene can wake the display. Giving that change a name takes more memory and a full model run.

| When | What the board does |
| --- | --- |
| Awake | Aims for one full scan every 3 seconds. YOLO11n checks for 80 COCO object classes. A confident new object can get the screen before the face search finishes on the same picture. |
| Between scans | Checks an 80×60 thumbnail for movement. The top row shows `Scanning...` and time towards the next scan. A cup that crosses the frame entirely between scans can get missed. |
| Still for 15 seconds | Turns the OLED off, stops full recognition and normally requests 320×240 camera frames. The camera stays powered so it can see the next change. |
| Movement in standby | Wakes the display, requests 640×480 again and checks the size inside the JPEG before handing it to the vision worker. |

The board builds captions from class, colour, box size and position. Wi-Fi and a cloud service play no part in recognition. USB carries an optional JPEG and its caption to a browser for debugging.

## Wire the OLED

This build uses an **ESP32-S3-CAM N16R8** with an **OV3660**, 16 MB flash and 8 MB Octal PSRAM. The PlatformIO board profile selects the chip. If you have another S3-CAM board, compare its camera pinout with `start_camera()` before flashing. [Camera pin assignments](main/main.cpp)

| 0.91-inch SSD1306 OLED (128×32) | ESP32-S3-CAM |
| --- | --- |
| VCC | 3V3 |
| GND | GND |
| SDA (I²C data) | GPIO21 |
| SCL (I²C clock) | GPIO47 |

The driver tries addresses `0x3C` and `0x3D`. For upload and preview, plug a data cable into the board’s **USB-to-UART** port.

## Build and try it

With Python 3 and PlatformIO installed, open the folder that contains `platformio.ini`. Fetch the object model, build, then upload from a terminal. These commands also work in the PlatformIO terminal in VS Code.

```sh
python3 tools/fetch_model.py
pio run -e human_camera
pio run -e human_camera -t upload
```

The first build downloads the SDK and dependencies. The model script checks the ESP32-S3 weights against a pinned SHA-256 digest. If you already have `coco320.espdl` from the v14 project, copy it into `models/` first. The same script will check it locally. On a Mac with the VS Code extension, you can also run `~/.platformio/penv/bin/pio` directly if `pio` isn’t on your path.

1. **Give it a baseline.** Aim the camera at a well-lit table. Let it scan once, then keep the scene still until the OLED goes dark.
2. **Slide a cup in and leave it there.** Watch for two separate events. Movement wakes the OLED. A fresh VGA image and a confident detection put the cup on screen.
3. **Check what the camera actually saw.** When it kept missing my face, I opened the preview and found the image was upside down. To check your mount, open `preview.html` in desktop Chrome, click **Connect USB** and hold up a card with an arrow pointing up. For plain logs, disconnect the viewer and run `pio device monitor -b 115200`. Close either connection before uploading again. [USB viewer](preview.html) · [Board troubleshooting](docs/BOARD_GUIDE.md)

## Read the three firmware files in this order

| File | Start at | Question it answers |
| --- | --- | --- |
| [main.cpp](main/main.cpp) | `app_main()`, then `monitor_camera()` | Who owns the camera, and when does a motion check become a full scan? |
| [vision.cpp](main/vision.cpp) | `process_frame()`, then `ObjectHistory::select()` | How does the cup beat the table, where do the words come from, and what happens if a face is also visible? |
| [display.cpp](main/display.cpp) | `show_objects()`, then `set_scan_progress()` | How do the result and progress bar share 32 rows while two tasks want to draw? |

The walkthrough follows one cup from the camera sensor to the OLED and explains why the small motion grid, copied JPEG and separate USB sender are there. It also explains what the optional 1–10 portrait score measures. [Follow a frame through the firmware](docs/HOW_IT_WORKS.md)

## What I can back up with tests

A 30 KiB JPEG takes about **2.67 seconds** to send at 115200 baud with 8N1 framing. That’s close to a whole scan interval. In an ESP32-S3 emulator test, two more scans finished while a deliberately delayed USB transfer held the sender for **6.2 seconds**. The earlier version finished zero during the same hold.

Another test replayed 63 seconds of camera activity. Letting an imminent scan double as a motion check reduced camera reads from **211 to 190**. Both runs still completed **21 scans**. Those numbers describe the test fixture. Current draw, time to wake and recognition accuracy on the mounted board still need bench measurements. [Test results and a repeatable bench check](docs/VERIFICATION.md)

## Models and credits

I used AI coding assistance on this project. Espressif supplies the quantized YOLO export and inference runtime. The face detector uses the pico cascade. The starter portrait score estimates how a study panel rated synthetic faces. Its weights have noncommercial and share-alike terms. The build downloads the YOLO weights separately. [Model sources and license terms](THIRD_PARTY.md) · [Portrait model and evaluation](models/STARTER_MODEL.md)
