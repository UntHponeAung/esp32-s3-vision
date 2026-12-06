# Model credits and licences

The firmware uses three models. Their source files and licence notices are listed below.

## Object and face detection

- **YOLO11n** (`coco320.espdl`). The build downloads Espressif’s unmodified ESP32-S3 INT8 export from `espressif/coco_detect` 0.4.3. It recognises 80 COCO classes. The export identifies AGPL-3.0 for the weights, and Espressif identifies MIT for its runtime and integration code. [Espressif package](https://components-file.espressif.com/components/espressif/coco_detect/0.4.3/espressif__coco_detect-v0.4.3.zip) · [YOLO licence](models/LICENSE-YOLO-AGPL-3.0.txt) · [Ultralytics licensing](https://www.ultralytics.com/license)
- **pico** (`facefinder.bin`). Nenad Markuš and collaborators trained the MIT-licensed face detection cascade. [Copyright and licence](models/LICENSE-pico.txt) · [Upstream detector](https://github.com/nenadmarkus/pico) · [Method paper](https://arxiv.org/abs/1305.4537)

## Portrait score

The fitted weights in `starter.bin` are an adaptation of *One Million Impressions* by Joshua C. Peterson, Stefan Uddenberg, Thomas L. Griffiths, Alexander Todorov and Jordan W. Suchow (2022). The application estimates the panel’s subjective rating and groups it into three display labels. The repository distributes the weights. The original images and ratings remain with the dataset. [Model card and changes](models/STARTER_MODEL.md) · [Dataset](https://github.com/jcpeterson/omi) · [Study](https://doi.org/10.1073/pnas.2115228119)

The adapted weights carry CC BY-NC-SA 4.0. Retain attribution, identify changes and observe the noncommercial and share-alike conditions. [Original notice](models/LICENSE-OMI.txt) · [Full licence](models/CC-BY-NC-SA-4.0.txt)

## Runtime and distribution

PlatformIO resolves ESP-IDF, ESP-DL, the camera driver and JPEG components. Their terms include Apache-2.0, MIT and Espressif-device restrictions on `esp_new_jpeg`. [Pinned dependencies](dependencies.lock) · [Runtime notices](licenses/THIRD_PARTY_NOTICES.txt)

A compiled firmware image includes all three models. Review the YOLO and portrait-model terms together before distributing that image. The repository owner has not selected a blanket licence for the original application code. [Ultralytics licensing](https://www.ultralytics.com/license) · [CC BY-NC-SA 4.0](https://creativecommons.org/licenses/by-nc-sa/4.0/) · [GitHub licensing guide](https://docs.github.com/en/repositories/managing-your-repositorys-settings-and-features/customizing-your-repository/licensing-a-repository)
