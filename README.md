# ESP32-S3 edge vision camera

This camera recognises objects and faces on an ESP32-S3 and shows a short description on a 128×32 OLED. In an emulator replay, a cup appeared as `cup` and `orange center 29%`. The percentage is the area of the image covered by the detection box. The camera can run from power alone.

## How a cup gets on screen

Slide a cup onto a still table. Motion wakes the screen. Leave the cup in view for the next full scan so the camera can identify it.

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

## Hardware and wiring

The build uses an ESP32-S3-CAM N16R8 with an OV3660 camera, 16 MB flash and 8 MB Octal PSRAM. Connect the SSD1306 OLED at 3.3 V with a common ground, **SDA on GPIO21** and **SCL on GPIO47**. For other boards, check the [camera pin map](main/main.cpp) before flashing.

## Build and run

With Python 3 and PlatformIO installed, connect a data cable to the board’s **USB-to-UART** port and run these commands from the repository root.

```sh
python3 tools/fetch_model.py
pio run -e human_camera
pio run -e human_camera -t upload
```

The fetch script verifies the YOLO weights against a pinned checksum. Aim the camera at a well-lit table, let the OLED go dark, then slide a cup into view. To see the exact frame and caption, open the [USB viewer](preview.html) in desktop Chrome and click **Connect USB**. Close the viewer or serial monitor before uploading again.

## Project guides

- [Firmware walkthrough](docs/HOW_IT_WORKS.md) — how the camera chooses a subject and writes a caption.
- [Board guide](docs/BOARD_GUIDE.md) — orientation, serial controls and troubleshooting.
- [Verification](docs/VERIFICATION.md) — build size, emulator results and measurements to make on hardware.

## Credits

I used AI coding assistance on this project. Object detection uses Espressif’s YOLO11n export, and face detection uses pico. The optional portrait score estimates a study panel’s ratings of synthetic faces. [Model card](models/STARTER_MODEL.md) · [Third-party credits and licences](THIRD_PARTY.md)
