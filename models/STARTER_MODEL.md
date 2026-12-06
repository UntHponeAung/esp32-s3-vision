# Starter portrait model

This optional model maps a single face crop to one of ten bands based on a study panel’s ratings of synthetic portraits. Lighting, framing and expression can change the score for the same person.

## Training

The *One Million Impressions* dataset contains 1,004 synthetic portraits. After face and crop checks, 985 remained. A fixed split kept 790 identities for training and 195 for testing, with all versions of each identity in the same group.

A ridge regression model predicts the panel’s mean `attractive` rating on a 0–100 scale using brightness, gradients and texture. Training used small crop shifts, mirrored features and validation to select the regularisation strength. Nine cut points from out-of-fold training predictions convert the result to bands. The OLED’s three label groups are a project choice.

## Evaluation

| On 195 held-out synthetic portraits | Result |
| --- | --- |
| Mean absolute error | 6.97 points, compared with 10.35 for predicting the training mean |
| Spearman rank correlation | 0.717 for raw predictions and 0.713 for the ten bands |
| C++ scorer | Matched the reference band for all 195 portraits |

These measurements cover the study dataset. Performance with a live OV3660 camera has yet to be measured. The board also supports [personal labels](../docs/BOARD_GUIDE.md) through a separate matching step.

## Data and licence

This project adapted the study images and ratings into the fitted weights in `starter.bin` and the nine cut points. These weights use **Creative Commons Attribution-NonCommercial-ShareAlike 4.0 International**. The portraits remain with the source dataset. The study authors did not endorse the adaptation. [Original notice](LICENSE-OMI.txt) · [Full licence](CC-BY-NC-SA-4.0.txt)

Joshua C. Peterson, Stefan Uddenberg, Thomas L. Griffiths, Alexander Todorov and Jordan W. Suchow (2022). *Deep models of superficial face judgments*. [Paper](https://doi.org/10.1073/pnas.2115228119) · [Original dataset and terms](https://github.com/jcpeterson/omi)
