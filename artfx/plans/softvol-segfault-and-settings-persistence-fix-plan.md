# Fix Plan: Playback Speed Control Issues

This document outlines the plan to fix the segmentation fault and settings persistence issues.

## 1. Context & Root Cause Analysis

### 1.1 Segmentation Fault and Broken Scaling
**Root Cause**: In `player.c`, the `scale_samples` function is responsible for applying software volume (`softvol`) and ReplayGain. It uses two global variables, `scale_pos` and `consumer_pos`, to ensure scaling is synchronized with the track position.

When `playback_speed` is not 1.0, the audio is processed through the WSOLA stretcher. The stretcher consumes `X` bytes of input and produces `Y` bytes of output. 
- If `speed > 1.0`, then `X > Y`.
- The `consumer_pos` is incremented by `X` (input consumed).
- `scale_samples` is called on the output buffer, and it increments `scale_pos` by `Y` (output produced).
- This causes `scale_pos` to fall behind `consumer_pos`.

Inside `scale_samples`:
```c
unsigned int offs = scale_pos - consumer_pos;
```
When `scale_pos < consumer_pos`, this results in an **unsigned underflow**, producing a massive value for `offs`. The code then attempts to offset the buffer pointer: `buffer += offs`, which points to invalid memory, causing a **segfault**.

### 1.2 Speed Not Persisting
**Root Cause**: The variable `playback_speed` is defined in `player.c` but is not registered in the `simple_options` array in `options.c`. Therefore, cmus does not know it should save this value to the configuration file or load it on startup.

---

## 2. Proposed Changes

### 2.1 File: `player.c`
We need to decouple the scaling logic from the position tracking so that it can be safely applied to the stretched output buffer.

**Plan**:
1. Refactor the core scaling logic into a new function `do_scale_samples` that does not touch `scale_pos` or `consumer_pos`.
2. Update `scale_samples` to call `do_scale_samples`.
3. Update `consumer_loop` to use `do_scale_samples` when processing stretched audio.

### 2.2 File: `options.c`
We need to register `speed` as a formal option.

**Plan**:
1. Implement `get_playback_speed` and `set_playback_speed` functions.
2. Add `playback_speed` to the `simple_options` list.

---

## 3. Code Snippets

### 3.1 `player.c` Refactoring

```c
/* New core scaling function */
static void do_scale_samples(char *buffer, unsigned int count)
{
	int ch, bits, l, r;

	if (replaygain_scale == 1.0 && soft_vol_l == 100 && soft_vol_r == 100)
		return;

	ch = sf_get_channels(buffer_sf);
	bits = sf_get_bits(buffer_sf);
	if (ch != 2 || (bits != 16 && bits != 24 && bits != 32))
		return;

	l = SOFT_VOL_SCALE;
	r = SOFT_VOL_SCALE;
	if (soft_vol && soft_vol_l != 100)
		l = soft_vol_db[soft_vol_l];
	if (soft_vol && soft_vol_r != 100)
		r = soft_vol_db[soft_vol_r];

	l *= replaygain_scale;
	r *= replaygain_scale;

	switch (bits) {
	case 16:
		SCALE_SAMPLES(int16_t, buffer, count, l, r, sf_need_swap(buffer_sf));
		break;
	case 24:
		if (likely(!sf_get_bigendian(buffer_sf)))
			scale_samples_s24le(buffer, count, l, r);
		break;
	case 32:
		SCALE_SAMPLES(int32_t, buffer, count, l, r, sf_need_swap(buffer_sf));
		break;
	}
}

/* Updated scale_samples using the core function */
static void scale_samples(char *buffer, unsigned int *countp)
{
	unsigned int count = *countp;

	BUG_ON(scale_pos < consumer_pos);

	if (consumer_pos != scale_pos) {
		unsigned int offs = scale_pos - consumer_pos;

		if (offs >= count)
			return;
		buffer += offs;
		count -= offs;
	}
	scale_pos += count;

	do_scale_samples(buffer, count);
}
```

In `consumer_loop`, update the stretcher block:
```c
/* Inside consumer_loop, stretcher section */
if (produced > 0) {
    unsigned int produced_bytes = produced * frame_size;
    if (soft_vol || replaygain)
        do_scale_samples((char *)stretched_buf, produced_bytes); // Use do_scale_samples
    rc = op_write((char *)stretched_buf, produced_bytes);
    ...
}
```

### 3.2 `options.c` Registration

```c
/* Near other getter/setters */
static void get_playback_speed(void *data, char *buf, size_t size)
{
	snprintf(buf, size, "%g", playback_speed);
}

static void set_playback_speed(void *data, const char *buf)
{
	double val;
	if (parse_double(buf, &val)) {
		player_set_speed(val);
	}
}

/* Inside simple_options[] */
	DT(shuffle)
	DT(follow)
	DT(softvol)
	DN(playback_speed) // Add this
	DN(softvol_state)
```

---

## 4. Verification Plan
1. **Build**: Run `make` to ensure no syntax errors.
2. **Persistence**: 
   - Start cmus, set `:set playback_speed=1.5`.
   - Restart cmus, verify `:set playback_speed?` returns 1.5.
3. **Segfault Fix**:
   - Enable softvol: `:set softvol=true`.
   - Set speed: `:speed 1.5`.
   - Play a track and verify it doesn't crash and volume changes still work.
4. **ReplayGain**:
   - Verify ReplayGain is still applied correctly at non-1.0 speeds.

Since cmus is interactive ask the user for assistance