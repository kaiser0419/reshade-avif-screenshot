# AVIF Screenshot add-on for ReShade

Saves ReShade screenshots as AVIF, including real HDR ones (BT.2020 with PQ or HLG, 10 or 12 bit).

## Install

1. You need ReShade **6.7 or newer**, installed with the **"with full add-on support"** installer. The normal build does not load add-ons.
2. Download the latest `avif_screenshot-*-x64.zip` from the Releases page and copy the `avif_screenshot.addon64` in it next to the game executable, where ReShade's DLL (e.g. `dxgi.dll`) is. This is for 64-bit games.
3. Start the game, open the ReShade overlay and go to the **Add-ons** tab. "AVIF Screenshot" is listed there with its settings.

ReShade's anti-cheat advice applies: do not use the full add-on build in online games.

## Use

There are two ways to take a screenshot:

* **ReShade's screenshot key** (on by default). ReShade saves its own PNG or JPEG XL as usual, and an `.avif` with the same name appears next to it a few seconds later. Enable "Delete the original file afterwards" to only keep the AVIF.
* **AVIF only hotkey** (off by default). Saves just the AVIF to ReShade's screenshot path, named after the game and the current time. Choose a different key than ReShade's.

The hotkey is the smoother option. An add-on cannot stop ReShade from writing its own file, and ReShade does that on the game's rendering thread while an add-on listens for screenshots, so the game may freeze briefly. If you prefer ReShade's key, setting its screenshot format to JPEG XL makes that shorter than PNG.

The hotkey captures before the ReShade overlay is drawn, provided at least one effect is enabled. Otherwise anything ReShade draws on top (e.g. its FPS counter) is part of the image.

### Clipboard

Set "Copy to clipboard" to have the AVIF file ready to paste into a folder, chat or website after it was saved:

* **Latest screenshot** replaces whatever is on the clipboard.
* **Collect screenshots** adds to the screenshots already on there, so that they can all be pasted at once. Copying anything else starts over.

Windows can only hold a single item on the clipboard, so collecting works by copying a list of files. This also means that screenshots do not show up in the clipboard history (<kbd>Win</kbd>+<kbd>V</kbd>), which does not support files.

## Settings

| Setting | Default | Notes |
| --- | --- | --- |
| Quality | 90 | |
| Lossless | off | Exact for 8-bit SDR, and for HDR10 if the bit depth is set to 12 (with 10 it can be off by one step out of 1023). scRGB (floating point) is rounded to the chosen bit depth. |
| Chroma | 4:4:4 | Try 4:2:0 if a viewer or website does not accept the file. |
| HDR bit depth | 10 | 12 bit is supported by fewer viewers. |
| Speed | 7 | Lower is slower with slightly smaller files. |
| Color space | Automatic | Override this if a game does not report HDR correctly and the colors look wrong. |

They are stored in the `[AVIF_SCREENSHOT]` section of `ReShade.ini`. `Threads` can only be changed there (0 = half of the logical processors).

## What is stored

| Game output | AVIF |
| --- | --- |
| scRGB (16-bit float) | BT.2020 PQ, converted with 1.0 = 80 nits. Colors outside of BT.2020 are clipped. |
| HDR10 (10-bit PQ) | BT.2020 PQ, values are not converted |
| HLG | BT.2020 HLG, values are not converted |
| SDR | sRGB, 8 bit (10 bit if the game outputs that) |

PQ images include MaxCLL and MaxFALL. MaxCLL is the 99.99th percentile rather than the absolute peak, since a few very bright pixels otherwise make some viewers darken the whole image.

## Build

Requires Visual Studio 2022 (C++ workload), CMake, Git, [NASM](https://www.nasm.us) and Perl in `PATH`. Dependencies are downloaded automatically. In a "x64 Native Tools Command Prompt":

```
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --target avif_screenshot
```

This creates `build/avif_screenshot.addon64`.

## License

MIT, see [LICENSE](LICENSE). The add-on contains code from libavif, libaom, ReShade and Dear ImGui, see [THIRD_PARTY_LICENSES.txt](THIRD_PARTY_LICENSES.txt). Include that file when redistributing the add-on.
