# SimpliFX
<img src="logo.svg" align="center" width="200" alt="SimpliFX Logo">
A simple video editor that you can use to create IHTXes, custom effects, effect compilations all under one editor that works on PC and mobile. It's mainly based off on VEGAS Pro (partially) and VideoPad (GUI)

## Walkthrough

On launch, You will be greeted on a screen where you can select between 4 options: a New Effect button (icon: Overlapping circles), New Effect Compilation button (icon: Film icon), New IHTX button (icon: Sequence icon), New Preview Button (icon:Film icon) and Credits button (icon: person) and a button that says open project (takes in whatever effect, effect compilation, ihtx or preview project file to open.)
### Effect button
On click, it takes you to the visual editor, where you can make an effect using a gui of that similar to any kind of video editor, choose filters for video and audio, adjust values, etc. You have to upload a video sample to see how the effect looks like.
### Effect compilation button
On click, you can choose to choose your own effects or make your custom own effects in it on a list based editor. (Effect files you import will also be added embbeded in the project file too.)

### IHTX Button
On click, you will be greeted by a popup to choose a fixed export length and exports amount, dont worry, you can change it in the project settings. Then, you can choose an effect file, choose the path filename where the video is gonna go and then once you finished, hit the render button and watch the progressbar go finishing your video. then check the folder to see the result.

## What's an IHTX?
A IHTX (I Hate the X) is a chaotic, multi-layered video and audio editing trend where an effect is repeatedly applied every export, usually for N times, where N is usually a number divisible by 10. (the process goes like this: export 1 applies the effect, export 2 uses the source of export 1 and applies the effect again and so on and so forth.) and each has a constant export length. (usually 0.46). Despite the trend name, it is not meant to actually hate on an effect.
The original trend originated from a video titled "I Hate the G Major 74". The video was originally made by TheFlippyEffects999 in 2017 but the video was only reuploaded by Dark55 on September 14, 2018.
The trend would be revived in 2021. Some newer additions to the trend include using another source instead of Klasky Csupo, or adding a new source when the original source becomes inaudible.
When people add more sources to a video, they usually add sources in a grid-like pattern like 3x3, 4x4, 5x5 or more or custom grid layouts.

## What's a Effect Compilation?
A effect compilation is where people use a source and apply an effect, wait until it finishes and repeat the source again but wtih a different effect until the effect list eventually ends.

Example: Preview 2 Effects:
The effect list is from Normal (unchanged video&audio) then after the effect finishes the original source repeats and applies G-Major 4, etc.

## File format
- Effects are be saved as <pre>.ef</pre>
- Effect Compilations are saved as <pre>.efcomp</pre>
- IHTXes are saved as <pre>.ihtx</pre>
All formats saved as a properitary binary format. Make sure formats can be backwards compatible if a new schema version is changed.

# Prerequisites
- Clang/GCC
- CMake
- Install FFmpeg to get access to libav* on GCC/Clang
- Qt6
- Signalsmith Stretch (already in /libs/)

## Filters
- HSL Adjust: Args: Add to hue: (slider range of 0 to 1) (default: 0) Saturation: (slider range of 0 to 2) (default: 1) Luminance (slider range of 0 to 2) (default: 1)
- Invert: Args: Blend amount: (slider range of 0 to 1) (default: 1)
- Swirl: Args: Amount: (slider range of -1 to 1) (default: 1) Scaling Horizontal: (slider range of 0 to 1) (default: 0.500) Scaling Vertical: (slider range of 0 to 1) (default: 0.500) Proportional: (checkmark boolean) (default: true) (makes the horizontal the only scaling option and vertical disabled)
- add more here.
