# Camera setup and troubleshooting

Use the USB preview to check the same picture that reaches the detectors.

## Check the view

1. With power off, connect the 128×32 OLED to 3V3, GND, GPIO21 (SDA) and GPIO47 (SCL). The firmware tries I²C addresses `0x3C` and `0x3D`. [Board and build instructions](../README.md)
2. Connect the board’s USB-to-UART port with a data cable. Close the serial monitor, open the [local viewer](../preview.html) in desktop Chrome and select **Connect USB**.
3. Hold up a card marked **↑ UP**. Check both the arrow and the word. This mount uses `set_vflip(sensor, 0)` and `set_hmirror(sensor, 1)`. For another orientation, change the settings in [start_camera()](../main/main.cpp), rebuild and check again.
4. Hold a front-lit face near the centre for two scans. Then try a cup on a table and leave it in view until the next scan.

## Troubleshooting

| Symptom | Check |
| --- | --- |
| OLED went dark | After 15 seconds of stillness the screen sleeps. Move a hand in good light. |
| OLED blank since startup | Disconnect the viewer, run `pio device monitor -b 115200` and press EN/RESET. Check the OLED address, SDA and SCL. |
| `PSRAM ERROR` or `VISION ERROR` | Check the N16R8 module marking, Octal PSRAM settings and startup log. Use a clean build after changing boards. |
| `CAMERA ERROR` or repeated `FRAME ERROR` | Check the board pin map and serial capture or JPEG errors. Disconnect power before reseating the ribbon. |
| `ADD LIGHT` or `CHECK LENS` | Inspect the preview for a dark centre or low contrast. |
| Person detected, zero faces | Check orientation and try a larger, evenly lit face. Object and face detection run separately. |
| Cup missing or wrong colour | Hold through a full scan. Check the size of the cup and the background inside its detection box. |

## Optional face labels

The starter score reflects a panel’s ratings of synthetic portraits. The firmware maps scores 1–3 to `UGLY`, 4–6 to `AVERAGE` and 7–10 to `BEAUTIFUL`. Light and camera angle affect the result. [Model and evaluation](../models/STARTER_MODEL.md)

To store a personal example, keep one clear face in view with the OLED awake. Close the viewer, open `pio device monitor -b 115200` and send **U**, **A** or **B**. Hold the pose until `SAVED` appears. With the board already running, you can also release **BOOT** after the following interval.

| Hold | Result |
| --- | --- |
| 0.2 to under 1.2 s | U |
| 1.2 to under 2.4 s | A |
| 2.4 to under 4.5 s | B |
| 4.5 s or longer | Cancel |

Examples persist in flash. Once each label has at least three distinct examples, a sufficiently close match can use them. Other crops use the starter model. Close the serial monitor before reconnecting the viewer.
