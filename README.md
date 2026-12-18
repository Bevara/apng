# apng
This filter decodes animated PNG (APNG) files using libpng: every frame is composited onto the canvas following its dispose and blend operations and output in turn, with the timing carried by the file. A still PNG gives one frame.

## What it outputs, and what it does not

- **RGB, alpha dropped.** The canvas is composited in RGBA, as the
  specification asks, but the output pid is RGB: this build has no adaptation
  path from RGBA to its image writer. A fully transparent pixel therefore
  shows the colour the file stores there (black where the canvas was cleared),
  as the PNG decoder of this player does for still images.
- **No gamma or colour management**: `gAMA`, `cHRM`, `sRGB`, `iCCP` and `cICP`
  are not applied, as in the PNG decoder of this player and in ffmpeg.
- **One pass.** The loop count (`num_plays`) is not applied.
- **Short delays.** A delay of 10 ms or less is shown for 100 ms, as browsers
  do; a zero denominator means 1/100 s, as the specification says.
- **Invalid animations** (wrong sequence numbers, frame count, missing or
  repeated chunks, frame data of the wrong size) fall back to the default
  image, as the specification recommends; a file without `acTL`, or with
  `acTL` after the image data, is a still PNG.

## How it works

libpng (1.6.50, unmodified) reads still pictures only: it keeps `acTL`,
`fcTL` and `fdAT` as unknown chunks. `apng_decode.c`, which does not include
GPAC and also builds natively, walks the chunks, checks their CRCs and the
sequence numbers, and gives libpng one PNG datastream per frame - the file's
`IHDR` with the frame's size, its `PLTE` and `tRNS`, the frame's data as one
`IDAT`. It then composites the frame on the canvas: dispose `NONE`,
`BACKGROUND` or `PREVIOUS` (`PREVIOUS` on the first frame acts as
`BACKGROUND`), blend `SOURCE` or `OVER`, the latter with the specification's
formula on 8-bit values, correctly rounded. `dec_apng.c` is the GPAC filter:
it reads the whole file, creates its output pid with the canvas size, frame
count and timescale (the least common multiple of the delay denominators),
then gives one frame per call.

## What was measured

- An ffmpeg-written APNG (testsrc, 50 frames, sub-rectangles): every frame
  identical, RGBA, to ffmpeg's and Pillow's decoders.
- A Pillow-written APNG using all six dispose/blend combinations over a
  partly transparent canvas (24 frames): every frame within 0.5 of a
  floating-point compositor written from the specification. ffmpeg's decoder
  differs on the four frames that blend `OVER` onto a partly transparent
  canvas (it truncates, and its 8-bit result wraps from 255 to 0 in places);
  Pillow's reader differs on all twelve `OVER` frames (it pastes with the
  source alpha as mask, which is not the `OVER` operator).
- Philip Taylor's APNG test suite (61 images, valid and invalid): every image
  gives what the suite expects, except the gamma case (`gAMA` 1/2200), not
  applied here.
- The decoding half built for WebAssembly with the `lib/libpng16.a` of this
  repository gives the native bytes on all of the above.

## Requirements

[CMake](https://cmake.org/) is used as a build system. To install it, follow
[Debian build instructions](developing_in_debian.md).

[Emscripten SDK](https://emscripten.org/) is required for building
WebAssembly artifacts. To install it, follow the
[Download and Install](https://emscripten.org/docs/getting_started/downloads.html)
guide:

```bash
cd $OPT

# Get the emsdk repo.
git clone https://github.com/emscripten-core/emsdk.git

# Enter that directory.
cd emsdk

# Download and install the latest SDK tools.
./emsdk install latest

# Make the "latest" SDK "active" for the current user. (writes ~/.emscripten file)
./emsdk activate latest
```

## Building the accessor

```bash
# Setup EMSDK and other environment variables. In practice EMSDK is set to be
# $OPT/emsdk.
source $OPT/emsdk/emsdk_env.sh

# Assuming you are in the root level of the cloned repo :
emcmake cmake .
emmake make
```

Once built, you can use and distribute apng_1.wasm with your universal tags.

## Documentation

For more details, please visit our documentation at https://bevara.com/documentation/develop/.
