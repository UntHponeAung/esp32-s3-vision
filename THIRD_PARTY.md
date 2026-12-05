# Model credits and third-party notices

YOLO gives the camera an object label and a box. The pico cascade looks for faces. The portrait model scores a usable face crop. The code in this repo decides when to run each model and which result gets the OLED.

| Model | Origin and role | Terms and source |
| --- | --- | --- |
| `coco320.espdl` | Espressif's INT8 export of Ultralytics YOLO11n, from `espressif/coco_detect` 0.4.3. It predicts boxes and labels for 80 COCO categories. The build uses the unmodified ESP32-S3 320 × 320 weights, downloaded separately. | The upstream YOLO export identifies AGPL-3.0. Espressif's MIT terms cover its runtime and integration code. [YOLO license text](models/LICENSE-YOLO-AGPL-3.0.txt) · [Ultralytics licensing](https://www.ultralytics.com/license) · [Espressif model package](https://components-file.espressif.com/components/espressif/coco_detect/0.4.3/espressif__coco_detect-v0.4.3.zip) |
| `facefinder.bin` | Nenad Markuš and collaborators' pretrained **pico** cascade locates faces. The firmware evaluates its pixel-comparison trees at several scales and orientations. | MIT. [License and copyright notice](models/LICENSE-pico.txt) · [Upstream detector](https://github.com/nenadmarkus/pico) · [Method paper](https://arxiv.org/abs/1305.4537) |
| `starter.bin` | A compact regressor fitted to synthetic portraits and the mean `attractive` rating from *One Million Impressions*. It estimates the study panel's subjective rating. The OLED's three labels are a project design choice. | CC BY-NC-SA 4.0. Preserve attribution, identify changes and apply the license's noncommercial and share-alike conditions. [Model card and adaptation details](models/STARTER_MODEL.md) · [Original notice](models/LICENSE-OMI.txt) · [Full license](models/CC-BY-NC-SA-4.0.txt) |

The OMI data and study are by Joshua C. Peterson, Stefan Uddenberg, Thomas L. Griffiths, Alexander Todorov and Jordan W. Suchow (2022). The repository includes the fitted weights. Training portraits and panel responses stay with the original dataset. [Original dataset](https://github.com/jcpeterson/omi) · [Study](https://doi.org/10.1073/pnas.2115228119)

## Runtime

PlatformIO resolves ESP-IDF, ESP-DL, the camera driver and the JPEG decoder at build time. The lockfile records the versions used here. Individual components carry their own terms, including Apache-2.0, MIT and the Espressif-device terms on the transitive `esp_new_jpeg` dependency. [Version lock](dependencies.lock) · [Full runtime notices and pinned upstream sources](licenses/THIRD_PARTY_NOTICES.txt)

## Distributing a firmware image

A local build embeds all three models into one application. Publishing a compiled image requires a licensing decision about that combination. Ultralytics describes its AGPL option in terms of releasing the project under AGPL, while the OMI-derived weights retain their noncommercial and share-alike conditions. Check how the applicable terms will be met before distributing a combined image. The notices here identify component rights. The repository owner has not selected a blanket license for the original application code. [Ultralytics license guidance](https://www.ultralytics.com/license) · [CC BY-NC-SA 4.0](https://creativecommons.org/licenses/by-nc-sa/4.0/) · [GitHub's licensing guide](https://docs.github.com/en/repositories/managing-your-repositorys-settings-and-features/customizing-your-repository/licensing-a-repository)
