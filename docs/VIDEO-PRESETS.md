# Video presets, the recommendation and the render size

Code: `headless/video_presets.h` (table, rule, measurement file, session meter),
`headless/eglantineps5/pe/ui/video_presets.cpp` (the cards), `headless/graphics.cpp` (the meter),
checks in `headless/preferences_check.cpp` (`CheckVideoPresets`).

## The presets

A preset is a bundle of the four video values that decide most of a game's GPU load. Choosing one
sets those values (for every game in Settings > Video > Video preset, or for one game in its Game
settings > Video > Video preset). Nothing else is stored: the values are the truth, so when any of them
is changed by hand the preset shows as **Custom**, and Custom is offered as a card only then.

| Preset   | Resolution | Upscaling filter | Anti-aliasing | Texture filtering |
|----------|------------|------------------|---------------|-------------------|
| Low      | 1x         | Bilinear         | Off           | Auto              |
| Balanced | 1.5x       | AMD FSR          | FXAA          | 4x                |
| High     | 2x         | AMD FSR          | SMAA          | 8x                |
| Ultra    | 3x         | Bicubic          | SMAA          | 16x               |

Why these values:

- **Resolution** is the GPU cost: pixels grow with the square of the scale (1.5x = 2.25 times the
  pixels, 2x = 4, 3x = 9) and so do the render targets in graphics memory. Low is the game's own
  resolution, what a Switch draws and what a new install has (so a new install shows "Low").
- **Upscaling filter**: Bilinear costs nothing at 1x. AMD FSR (one pass, sharpening included) is
  for 1.5x and 2x, whose picture is usually scaled up or close to 1:1 to a 1440p/2160p output.
  At 3x the picture is larger than any output (3240p docked), so it is scaled *down*: Bicubic does
  that cleanly, where FSR's sharpening would add ringing.
- **Anti-aliasing**: FXAA is nearly free and helps where 1.5x still shows edges; SMAA costs a little
  more and keeps more detail, worth it once there is GPU to spare. Low leaves it off (no blur on a
  native picture).
- **Texture filtering** is cheap on this GPU; it rises with the preset. "Auto" already raises it
  with the scale for scales of 2x and up (Eden: `textures/texture.cpp`).
- **Not in the presets**: frame generation (it is about smoothness, has its own type and target,
  and turning it off behind the player's back would be a surprise), the output resolution and
  refresh rate (they belong to the TV), FSR sharpness.

A game's preset cards: **Same as Settings** (the four values follow Settings: none of them is the
game's own), Low, Balanced, High, Ultra and, while its values are no preset, Custom. Moving between
cards only highlights; Cross chooses and saves.

## The recommendation

For a game, the cards say which preset is recommended, and the text under them why.

1. **Tested** (`kKnown`): a small table of titles measured by hand at 1x (the GPU's busy share, ms a frame and the free
   graphics memory in the log). None was measured above 1x, so its entries are kept on the safe side. It does not grow:
   every other title uses the rule below.

2. **Measured** (any game not in the table): from the game's last session on this console.

   - The GPU's busy share s (0..1) at the session's scale k_m is taken to grow linearly with the
     scale factor (between the pixel count's k^2 and the per-frame work that does not scale), so the
     share at 1x is s / k_m and a preset at scale k would take s / k_m * k.
   - A preset fits when that stays under **70%** (room for busier scenes than the measured ones),
     and when the session's lowest largest-free-block, less the preset's extra render targets
     (256 MiB at 1x, times k^2 - k_m^2), stays over **1 GiB** (`performance.h`'s kShortMemory).
   - The highest preset that fits; Low always does. So High (2x) needs the game under 35% busy at
     1x, Ultra (3x) under 23%, Balanced (1.5x) under 47%.
   - A measurement shorter than 20 seconds of GPU timing says nothing ("No recommendation yet").

### What a session measures

`SessionMeter` (graphics.cpp, once a second on the Vulkan renderer's thread):

- The GPU's busy time comes from the scheduler's timestamp probe (`hud_gpu_time.h`), which is off
  in a normal session. The meter turns it on for **one window of 30 s, 90 s after the first
  picture** (past the title screen's first loads), then off again. Outside that window nothing is
  timed unless the overlay shows its GPU field.
- The pool's largest free block (`Performance::graphics_memory_free`) is read every second for the
  whole session; the lowest is kept.
- Only first-generation titles are measured: a second-generation title on the NVN direct renderer draws on queues
  the scheduler's timestamps do not see.
- At the end of the session (main.cpp, when the close begins) it is written to
  `config/video-measurements.json`, one small entry per game (GPU share, ms a frame, FPS, the
  resolution, the lowest free memory in MiB, the seconds, the time). The file is the console's (not
  a user's) and keeps at most 200 games; the oldest entry goes first. The log has a
  `video measurement:` line with the same numbers.

## 1.25x

`1.25x` is Eden's `Res5_4X` (up 5, shift 2: 900p handheld, 1350p docked). The settings file keeps
the key, so values saved before it was added keep their meaning. Eden's rescaler works from
`up_scale`/`down_shift` everywhere (`ScaleUp`, the shaders' `down_factor`, the pipeline cache key,
the NVN direct `scale_up`/`scale_shift`), so 5/4 is a real scale, not 1x: e.g. 1920x1080 is drawn
at 2400x1350. With texture filtering on Auto it adds no anisotropy (as 1.5x: the integer scale is 1).

## The render size in the overlay

Settings > Video > Overlay > **Render size** (bit 8 of `fps_overlay_fields`, off by default) shows
`R2400X1350`: the part of the presented image the game shows (its crop), at the size it was drawn
after the internal resolution's scale. The Vulkan present layer writes it for the game's own layer
each frame (`Eden::Hud::render_size`, one relaxed store); the overlay reads it once a second. On the
NVN direct path the same layer presents the replay's frame with its crop and render scale, so it
shows there too (the size the game presents, after its own dynamic resolution). Where it is not
known (OpenGL, before the first picture) the field is left out.
