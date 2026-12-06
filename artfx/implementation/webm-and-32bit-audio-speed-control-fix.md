# Playback Speed Control Fix for .webm and 32-bit Audio

## Issue
Playback speed control was not working for `.webm` files and other high-bit-depth formats (like 24-bit or 32-bit FLAC) in `cmus`.

## Root Cause
The issue was a format mismatch between the input plugins and the playback engine:
1.  **Decoder Output**: `.webm` files (via FFmpeg) and high-quality FLAC files are often decoded into **32-bit signed integer** PCM data.
2.  **Stretcher Limitation**: The `speed_stretcher` (WSOLA algorithm in `speed.c`) was hardcoded to only handle **16-bit signed integer** samples.
3.  **Player Fallback**: In `player.c`, the `consumer_loop` would explicitly check for 16-bit audio. If the audio was 32-bit, it would skip the speed stretching logic and play at normal speed (1.0x), regardless of the user's setting.

## Implementation of the Fix (Option 1)
The `speed_stretcher` has been upgraded to natively support both 16-bit and 32-bit audio across any number of channels.

### Changes:
- **`speed.h`**:
    - Updated `speed_stretcher_new` to accept a `bits` parameter.
    - Changed `speed_stretcher_process` to use `void *` for input/output buffers.
- **`speed.c`**:
    - Added `bits` and `sample_size` to the stretcher state.
    - Updated `calc_diff` to handle both `int16_t` and `int32_t` using a switch/if block.
    - Updated `speed_stretcher_process` to perform overlap-add operations using the appropriate bit depth (16 or 32).
    - Generalized internal buffer management and memory copies to use `frame_size` (channels * sample_size).
- **`player.c`**:
    - Updated `set_buffer_sf` to pass the track's bit depth to the stretcher.
    - Updated `consumer_loop` to enable speed control if the bit depth is either 16 or 32.
    - Increased the internal `stretched_buf` to 256KB to accommodate 32-bit multi-channel audio (up to 8 channels).

## Verification
- **Compilation**: The project compiles successfully with `make`.
- **Logic**: The player now correctly routes 32-bit audio through the `speed_stretcher` when `playback_speed != 1.0`.
