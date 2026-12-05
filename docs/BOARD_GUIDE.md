# Test the camera on the board

If the camera keeps missing a face, the first thing I want to see is the exact picture reaching the detector. The USB preview shows that JPEG with its face count and caption. Once you’ve checked the view, the camera can run from USB power with the laptop disconnected.

## Get one upright picture

1. With power off, wire the OLED. Use 3V3 for VCC, GND for GND, GPIO21 for SDA (data) and GPIO47 for SCL (clock). The firmware tries addresses `0x3C` and `0x3D`. Use the project’s OV3660 camera pin map and the N16R8 build. [Build and wiring](../README.md)
2. Attach a data cable to the board’s **USB-to-UART** port. Close the serial monitor, open the local `preview.html` in desktop Chrome and click **Connect USB**. If the OLED is asleep, move a hand across the scene and hold the subject there for a full scan. [USB viewer](../preview.html)
3. Hold up a card marked **↑ UP**. The arrow checks which way is up. Reading the word checks whether the picture is mirrored. This mount uses `set_vflip(sensor, 0)` and `set_hmirror(sensor, 1)` in `start_camera()`. If your mount needs a different orientation, change the sensor settings there, rebuild and upload, then check the card again. Both detectors will see the correction. [Camera setup](../main/main.cpp)
4. Put one front-lit face near the middle, hold it for two scan slots and check the reported count. Then point at a table and slide in a cup. These two checks isolate the face detector from the choice of which object gets the OLED.

## What did the board actually show?

| What you see | What to check |
| --- | --- |
| OLED showed a result and then went dark | After 15 seconds of stillness this is expected. Move a hand across the view in good light. Someone sitting still can let the OLED sleep. |
| OLED has been blank since power-on | Disconnect the USB viewer, run `pio device monitor -b 115200` and tap EN/RESET. Look for the OLED address or an I²C error. Recheck the data and clock pins. |
| `PSRAM ERROR` or `VISION ERROR` | Check the module marking and the Octal PSRAM settings for N16R8. Use a clean checkout/build directory if you previously built for a different board. The serial log distinguishes missing PSRAM from a failed vision allocation. |
| `CAMERA ERROR` | Check the camera pin map for the exact board and read the startup log. Disconnect power before reseating the camera ribbon. |
| `FRAME ERROR` | Read the capture or JPEG decode message on serial. If it repeats, check the ribbon and board pin map before trying detector settings. |
| `ADD LIGHT` or `CHECK LENS` | Look at the preview. A dark center triggers the light hint. A scene with very little contrast triggers the lens hint. |
| A person appears but the face count is zero | Check orientation with the card, then try a larger face in even light and hold still for two scans. The object detector can see a person whose face is too small for the separate face detector. |
| The table appears, or the cup colour looks wrong | Hold the cup through a full scan and check how many pixels it occupies. The colour estimate samples the middle of the box, including any visible background. The object model has 80 classes, so an unfamiliar item can get a similar known label or no box. |

## Try the optional face scorer

The OLED can show `UGLY` for 1–3, `AVERAGE` for 4–6 and `BEAUTIFUL` for 7–10 when one usable face is visible. The starter score estimates how a panel rated *synthetic portraits*. The bands are relative to that reference. Try the same face with side lighting and then front lighting to see how much the photograph matters. The model card gives the held-out results and the limits of that evaluation. [Starter rating model](../models/STARTER_MODEL.md)

To teach a label, wake the screen and keep one clear face in view. Disconnect the viewer, open `pio device monitor -b 115200`, send **U**, **A** or **B** and hold the pose for the next capture. The command needs a fresh picture from the same awake period. Look for `SAVED` and the label’s count. If you see `NEED ONE CLEAR FACE`, check the face count, light and framing first.

With the board already running, you can also use the **BOOT** button. Release it during the interval for the label you want.

| Hold BOOT | On release |
| --- | --- |
| 0.2 s to under 1.2 s | U |
| 1.2 s to under 2.4 s | A |
| 2.4 s to under 4.5 s | B |
| 4.5 s or more | Cancel |

Each accepted example saves a small numerical description of the crop in NVS flash. Give each label at least three distinct examples. Once all three groups meet that minimum, a sufficiently close match can use the personal labels. Other crops still use the starter model. A normal upload preserves these examples. Close the serial monitor before reconnecting the USB viewer.
