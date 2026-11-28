# Playback Speed Control: Implementation Breakdown

This document provides a detailed technical overview of how playback speed control (pitch-invariant time-stretching) is implemented in cmus.

## 1. Architecture Overview

The feature is integrated into the core playback engine (`player.c`) and utilizes a standalone utility module (`speed.c/h`) for the digital signal processing (DSP) logic.

### Components:
- **`speed.c/h`**: Implements the WSOLA (Waveform Similarity Overlap-Add) algorithm.
- **`player.c`**: Manages the global speed state, handles audio data flow, and feeds the stretcher.
- **`command_mode.c` / `ui_curses.c`**: Provide the user interface, command handling, and status line updates.

---

## 2. The DSP Algorithm (WSOLA)

The implementation uses **WSOLA (Waveform Similarity Overlap-Add)** to change the playback speed without affecting the pitch.

### Key Parameters (`speed.c`):
- **Window Size (`WINDOW_MS`)**: 40ms. The fundamental unit of audio processed.
- **Overlap Size (`OVERLAP_MS`)**: 10ms. The region where two windows are blended to ensure smoothness.
- **Search Range (`SEARCH_MS`)**: 15ms. The range within which the algorithm looks for the best periodic match to minimize phase discontinuities.

### The Process:
1. **Accumulation**: cmus provides audio in small chunks (often ~23ms). WSOLA requires at least 65ms (Window + Search + Step) to find a match. An internal `in_buf` in the stretcher accumulates these chunks until a threshold is met.
2. **Template Matching**: The algorithm takes the tail end of the last processed window (the "overlap buffer") and compares it against the input stream within the `search_range` using **Sum of Absolute Differences (SAD)** via `calc_diff`.
3. **Time Shifting**: 
   - To speed up, the algorithm skips a calculated number of samples (`step`) in the input.
   - To slow down, it repeats or overlaps more of the input.
4. **Linear Cross-Fading**: The transition between the previous window and the new match is smoothed using a linear ramp to prevent "clicks."

---

## 3. Integration in `player.c`

### State Management:
- **`playback_speed`**: A global double (0.25 to 2.0).
- **`stretcher`**: A pointer to `struct speed_stretcher` initialized in `set_buffer_sf()`.

### The `consumer_loop`:
The core integration happens inside the `while(1)` loop of the consumer thread:
- If `playback_speed` is ~1.0, it bypasses the stretcher for zero CPU overhead.
- If speed is modified, it ensures the audio is **16-bit Stereo** (the only format currently supported by the custom DSP).
- **Position Tracking**: `consumer_pos` is updated based on the number of *consumed* samples from the original buffer, ensuring the track progress bar remains accurate regardless of playback speed.

---

## 4. UI and Control

### Command: `:speed <val>`
Implemented in `command_mode.c`. It supports:
- Absolute values: `:speed 1.5`
- Relative adjustments: `:speed +0.25` or `:speed -0.1`

### Bindings (`data/rc`):
- `[`: `speed -0.25`
- `]`: `speed +0.25`

### Status Line (`ui_curses.c`):
A new format option `%{speed}` was added. 
- The logic in `ui_curses.c` sets this value to `NULL` if the speed is 1.0, effectively hiding the "speed: 1.0x" text to keep the UI clean during normal playback.
- It dynamically updates when the `status_changed` flag is set in the player info.

---

## 5. Current Constraints
- **Format**: Limited to 16-bit Signed Integer, Stereo audio.
- **Pitch Fallback**: For unsupported formats (e.g., 24-bit), the code currently falls back to normal speed to avoid artifacts, though logic for pitch-shifting (resampling) is noted as a future fallback.
- **Buffer Starvation**: The `in_buf` accumulation prevents the audio from stopping when cmus provides small chunks, but introduces a tiny latency (~100-200ms) when changing speed mid-play.
