# How the camera processes a frame

Slide a cup onto a still table. A small change in the image wakes the OLED. The next full scan can identify the cup and show its colour and position.

```mermaid
flowchart TD
    scan["Scheduler copies a VGA JPEG"] --> objects["Vision worker runs YOLO and picks a subject"]
    objects -->|Confident subject| oled["Update OLED"]
    objects --> faces["Check the same frame for faces"]
    faces --> oled
    faces -->|Preview requested and sender free| slot["Copy JPEG, face count and caption"]
    slot --> uart["USB task sends the saved result"]
```

## Capture and wake

The [camera scheduler](../main/main.cpp) takes a 640×480 JPEG at startup and aims for one full scan every three seconds while awake. Between scans it compares 80×60 thumbnails on a 40×30 grid. Three neighbouring changed cells can flag movement. Adjusting for changes in average brightness helps avoid false wakes.

After 15 seconds of stillness the OLED turns off and full scans pause. The camera usually switches to 320×240 to keep checking for motion. When something moves, the scheduler requests a full frame and checks the dimensions in the JPEG before sending a copy to the vision worker. A cup that leaves before that frame can wake the display without appearing in a result.

## Choose a subject

The [vision worker](../main/vision.cpp) runs YOLO11n on a 320×320 version of the frame. It compares detections with previous scans so that a newly arrived cup can take priority over a table already in view. A new object needs at least 0.60 confidence for that priority. Two missed scans retire its track.

The caption combines the class, colour sampled at 49 points, position and box area. For example, `red left 6%` means the box around a red object on the left covers about 6% of the frame. Background visible inside the box can affect the colour.

## Display and USB preview

A confident object can appear on the [OLED](../main/display.cpp) while the pico face detector checks the same frame. The display can add a face count or, for one usable crop, an optional [portrait score](../models/STARTER_MODEL.md). The top row shows time until the next scan.

The optional [USB viewer](../preview.html) requests a still. A dedicated sender copies the JPEG, face count and caption so the next scan can run during a slow transfer. The viewer checks the JPEG checksum and displays the matching caption. A busy sender drops extra requests. [Try it on the board](BOARD_GUIDE.md)
