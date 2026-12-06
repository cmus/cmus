# artfx

Notes and design documents for the playback-speed-control fork of cmus.

## Plans

- [`streaming-support-plan.md`](plans/streaming-support-plan.md) — implementation plan for modular streaming support (HTTPS/FFmpeg playback foundation, external provider protocol, unified `SOURCE_VIEW`, and reference `mp3quran` + `youtube` providers).
- [`playback-speed-control-plan.md`](plans/playback-speed-control-plan.md) — original implementation plan for real-time, pitch-preserving playback speed control.
- [`softvol-segfault-and-settings-persistence-fix-plan.md`](plans/softvol-segfault-and-settings-persistence-fix-plan.md) — early fix plan for the softvol/ReplayGain crash and the missing speed setting persistence. See the investigation below for the corrected root cause.

## Implementation

- [`playback-speed-control-implementation.md`](implementation/playback-speed-control-implementation.md) — comprehensive breakdown of the WSOLA time-stretching implementation and its integration with the cmus audio pipeline.
- [`time-stretching-optimization-study.md`](implementation/time-stretching-optimization-study.md) — study of quality/CPU trade-offs in time-scale modification algorithms.
- [`webm-and-32bit-audio-speed-control-fix.md`](implementation/webm-and-32bit-audio-speed-control-fix.md) — fix that enables speed control for WebM and other 32-bit audio.

## Investigations

- [streaming-support](investigations/streaming-support.md) — assess the feasiblity of support streaming from mp3quran.net and Youtube
- [`speed-softvol-replaygain-conflict.md`](investigations/speed-softvol-replaygain-conflict.md) — analysis of the softvol/ReplayGain versus WSOLA counter conflict, including the corrected root cause and applied fix.
- [`webm-speed-control-root-cause.md`](investigations/webm-speed-control-root-cause.md) — historical analysis of why speed control did not work for WebM audio.

## Reference

- [`build-dependencies-and-package-cleanup.md`](reference/build-dependencies-and-package-cleanup.md) — notes on build dependencies and safely removing development packages after installing cmus.

## Archive

- [`playback-speed-control-early-notes.md`](archive/playback-speed-control-early-notes.md) — early implementation notes, superseded by the implementation breakdown.
