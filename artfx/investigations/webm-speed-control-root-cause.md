# Why playback speed control doesn't work for .webm

## The Problem
Playback speed control in `cmus` works for `.mp3` and `.wav` but fails for `.webm` files. 

## The Root Cause
The issue is caused by a mismatch between the audio format produced by the FFmpeg input plugin for `.webm` files and the format supported by the `speed_stretcher` (the component responsible for speed control).

1.  **FFmpeg Plugin Output**: `.webm` files typically contain audio encoded with the **Opus** or **Vorbis** codecs. When FFmpeg decodes these formats, it often produces **floating-point** or **32-bit integer** samples. In `ip/ffmpeg.c`, any input format that is floating-point (`AV_SAMPLE_FMT_FLT`) or 32-bit integer (`AV_SAMPLE_FMT_S32`) is mapped to a 32-bit signed integer output format.
2.  **Stretcher Limitation**: The WSOLA implementation in `speed.c` is hardcoded to work only with **16-bit signed integer** samples (`int16_t`).
3.  **Player Fallback**: In `player.c`, the `consumer_loop` explicitly checks if the audio format is **16-bit stereo** before applying speed control:
    ```c
    } else if (stretcher && sf_get_bits(buffer_sf) == 16 && sf_get_channels(buffer_sf) == 2) {
        // ... apply speed control ...
    } else {
        /* Fallback for unsupported formats or no stretcher */
        // ... play at normal speed ...
    }
    ```
    Since `.webm` audio is often 32-bit, this condition fails, and `cmus` falls back to normal playback, ignoring the `playback_speed` setting.

*Note: This issue also affects other high-bit-depth formats such as 24-bit or 32-bit FLAC, as they also exceed the 16-bit limitation of the current speed control implementation.*

## Suggested Fixes

To fix this, one of the following changes should be implemented:

### Option 1: Update `speed_stretcher` to support 32-bit samples (Recommended for Quality)
Modify `speed.c` to handle `int32_t` samples. This would involve either:
- Templating the `speed_stretcher_process` and `calc_diff` functions to handle both `int16_t` and `int32_t`.
- Converting all 32-bit samples to 16-bit internally within the stretcher (which might lose quality but simplifies the logic).

### Option 2: Force 16-bit output in the FFmpeg plugin (Easiest)
Modify `ip/ffmpeg.c` to always output 16-bit signed integers, even for codecs that decode to float or 32-bit. This can be done by changing the `switch` in `ffmpeg_set_sf_and_swr_opts` to always set `*out_sample_fmt = AV_SAMPLE_FMT_S16` and update `sf` accordingly.
*Note: This might slightly reduce audio quality for users with high-end audio setups.*

### Option 3: Implement Resampling in `player.c`
Update `player.c` to resample the audio to 16-bit stereo before passing it to the `speed_stretcher` if the current format is not supported. This is complex as it requires adding a resampling layer in the player loop.
