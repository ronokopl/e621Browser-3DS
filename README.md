# e621 Browser for 3DS

An unofficial e621.net browser for the Nintendo 3DS family, installed as a CIA. **18+ only.**

[**Download the latest release**](../../releases/latest)

## Features

- Search tags with "Did you mean…" suggestions. Save favourite tags as **My Tags** filters (must have / hide).
- Thumbnails load in parallel, and the next picture is prefetched while you look at the current one.
- Full pictures with zoom and pan. Animated GIFs play.
- MP4 videos stream with sound on a New 3DS / New 2DS, using the hardware H.264 decoder.
- Nothing is cached on the SD card. Pictures and videos live in memory only.
- **Updates itself:** tap the arrow icon at the top right of the bottom screen.

## Installing

Install `e621browser.cia` with FBI. Later versions can be installed from inside the app.

## Controls

| Key | Grid | Viewer |
|---|---|---|
| D-pad | Move | Previous / next post |
| Circle pad | — | Pan |
| A | Open | Play / pause video |
| B | My Tags | Back |
| Y | Search | Search |
| L / R | Page | Zoom |
| START | Quit | Quit |

## Building

You need devkitPro with `3ds-curl 3ds-mbedtls 3ds-jansson 3ds-libjpeg-turbo 3ds-libpng 3ds-zlib`, plus `makerom` and `bannertool`. Then run `bash build.sh`. The version comes from `VERSION`, and each release is tagged `v<VERSION>`.
