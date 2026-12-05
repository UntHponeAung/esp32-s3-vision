# What does the portrait score mean?

If the OLED shows **8/10**, the starter model placed that face crop in the eighth of ten bands. The reference is a panel’s ratings of synthetic portraits in the *One Million Impressions* (OMI) study. Change the lighting, expression or camera angle and the same person can get a different score.

## How one crop gets a number

1. The firmware takes one usable face crop. It measures brightness patterns, local gradients and texture, and averages features from the crop and its mirror.
2. A small ridge regression model combines those features to predict the panel’s mean `attractive` rating on a 0–100 scale.
3. Nine cut points turn the prediction into a number from 1 to 10. Those cut points come from predictions on the training portraits. Each calibration prediction came from a fit that excluded that portrait.
4. The firmware groups those numbers into three display labels. The original study supplies the continuous ratings. The labels and cutoffs for the OLED belong to this project.

## What data went into it?

The source data contain 1,004 synthetic faces. This adaptation uses the images and the panel’s mean `attractive` rating. Face detection and crop checks left **985 usable portraits**. A fixed, seeded split assigned 790 identities to training and 195 to a held-out test. All shifted crops of a given identity stayed on the same side of that split.

Training used small crop shifts and mirrored feature averaging to reduce sensitivity to framing. Validation within the training set selected the regularization strength. The weights are 32-bit IEEE-754 floats in `starter.bin`. The build embeds that file in flash.

## What was tested?

| On the 195 held-out portraits | Result |
| --- | --- |
| Mean absolute error on the study's 0–100 scale | 6.97 points for the model. Always predicting the training mean gave 10.35 points. |
| Agreement with the ordering of the panel’s ratings | Spearman rank correlation of 0.717 for raw predictions and 0.713 after conversion to ten bands. |
| C++ implementation check | The compiled scorer returned the same integer as the reference for all 195 portraits. |

These results cover the study’s synthetic portraits. There are no equivalent measurements here for live OV3660 images or agreement with an individual viewer’s taste. The optional labels stored on your board use a separate matching step. [Try personal labels](../docs/BOARD_GUIDE.md)

## Data credit and reuse

This project adapted the OMI images and ratings into fitted weights and nine cut points. The weights in `starter.bin` carry the **Creative Commons Attribution-NonCommercial-ShareAlike 4.0 International** license. The archive contains the weights, original notice and license. The portraits stay with the source dataset. The study authors did not endorse this adaptation. [Original notice](LICENSE-OMI.txt) · [Full license](CC-BY-NC-SA-4.0.txt)

Joshua C. Peterson, Stefan Uddenberg, Thomas L. Griffiths, Alexander Todorov and Jordan W. Suchow (2022). *Deep models of superficial face judgments*. Proceedings of the National Academy of Sciences, 119(17), e2115228119. [Paper](https://doi.org/10.1073/pnas.2115228119) · [Original dataset and terms](https://github.com/jcpeterson/omi)
