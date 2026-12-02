# Native lossless video export (source files for AI upscaling)

How the `native-lossless` cutscene files of this project were made (`tools/export_cutscenes.py`), written so
it can be reused in another project. The last section is a prompt to paste into a new session.

## What the format is

| Property      | Value                                                                                  |
|---------------|----------------------------------------------------------------------------------------|
| Container     | MP4, `-movflags +faststart`                                                            |
| Video codec   | H.264 lossless, encoder `libx264rgb`, `-qp 0`, `-preset veryslow`                      |
| Pixel format  | `gbrp` (planar RGB, 8 bit): no conversion to YUV, no chroma subsampling                |
| Profile       | High 4:4:4 Predictive (ffmpeg picks it for lossless RGB)                               |
| Resolution    | the source's own, untouched (here 320x200); no scaling, no aspect correction           |
| Pixel aspect  | square pixels as stored; the 4:3 stretch (height x 1.2 here) is done after upscaling   |
| Frame rate    | the exact rate as a fraction (here `35/2` = 17.5 fps, intro frames `35/4`)             |
| Frames        | one video frame for each source frame, in order, none added, dropped or blended        |
| Sound         | none, or AAC 320 kbit/s (`-c:a aac -b:a 320k -shortest`) when there is a sound track   |

The result is pixel-exact: decoding the file gives back the same RGB values that went in.

## The command

Frames are decoded by the project's own code to RGB24 (palette already applied) and piped to ffmpeg:

```
ffmpeg -hide_banner -loglevel error -y \
  -f rawvideo -pix_fmt rgb24 -s 320x200 -r 35/2 -i - \
  -c:v libx264rgb -preset veryslow -qp 0 -pix_fmt gbrp \
  -movflags +faststart NAME.mp4
```

With sound, add `-i sound.wav` after the first input and `-c:a aac -b:a 320k -shortest` before the output.

From numbered pictures instead of a pipe: replace the input part with `-framerate 35/2 -i frame_%05d.png`.

## Rules that matter

- Give the frame rate as a fraction (`35/2`), not a rounded decimal, so the duration stays exact.
- Do not scale, crop, pad, denoise or correct the aspect ratio in this file. The upscaler should see the
  original pixels; every other step comes after it.
- Palette pictures: turn them into RGB with the real palette first. VGA palettes hold 6-bit values (0-63);
  widen them to 8 bit with `(v << 2) | (v >> 4)`, not with `v * 4`, so that 63 becomes 255.
- If an upscaler refuses very short clips (Topaz Video AI's diffusion models want at least 10 frames),
  write every frame N times and multiply the frame rate by N (`70/2` for N = 2). The clip plays as before
  and each source frame is still found at `frame * N`.
- Some players and editors cannot open RGB H.264 (High 4:4:4 Predictive). For those, write a second file
  as well: each pixel enlarged 4x4 with nearest neighbour, `libx264 -crf 1 -profile:v high`, `yuv420p`,
  BT.709, limited range:

  ```
  -vf scale=1280:800:flags=neighbor:out_color_matrix=bt709:out_range=tv,format=yuv420p
  -c:v libx264 -preset veryslow -crf 1 -profile:v high
  -colorspace bt709 -color_primaries bt709 -color_trc bt709 -color_range tv
  ```

  The 4x4 blocks keep the colour of single pixels through the 4:2:0 subsampling.

## How to check a file

```
ffprobe -v error -select_streams v:0 -count_frames \
  -show_entries stream=codec_name,profile,pix_fmt,width,height,r_frame_rate,nb_read_frames NAME.mp4
```

Expected: `h264`, `High 4:4:4 Predictive`, `gbrp`, the source size, the exact rate, the source frame count.

Pixel-exact check: decode with `ffmpeg -i NAME.mp4 -f rawvideo -pix_fmt rgb24 -` and compare the bytes with
the frames that were piped in.

## Prompt for another project

```
Export this project's videos/animations as "native lossless" MP4 files, as sources for AI upscaling.

Requirements:
- Decode every frame with the project's own decoder to RGB24 (apply the real palette; widen 6-bit VGA
  palette values with (v << 2) | (v >> 4)).
- Pipe the frames to ffmpeg as rawvideo rgb24 and encode with:
    -c:v libx264rgb -preset veryslow -qp 0 -pix_fmt gbrp -movflags +faststart
- Keep the native resolution and square pixels: no scaling, cropping, filtering or aspect correction.
- One video frame for each source frame, in order. Give the true frame rate as a fraction (for example
  35/2), measured from how the original program plays the animation, not guessed.
- Sound, if there is any: AAC 320 kbit/s, -shortest. Otherwise no audio stream.
- If a clip has fewer than 10 frames, write each frame N times at N times the frame rate so that it has
  at least 10, and say so in the output.
- Write the files to out/<what>/native-lossless/NAME.mp4, named after the source files.
- Also write a compatible copy to out/<what>/4x-yuv420/NAME.mp4: 4x nearest-neighbour, libx264 CRF 1,
  High profile, yuv420p, BT.709 limited range.
- Verify: ffprobe must report h264 / High 4:4:4 Predictive / gbrp / native size / exact rate / the source
  frame count, and decoding one file back to rgb24 must give exactly the bytes that were encoded.
- Tell me the pixel aspect ratio of the original display (for example 320x200 shown as 4:3 means the
  height must be stretched by 1.2 after upscaling).
```
