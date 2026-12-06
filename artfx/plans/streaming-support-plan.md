# Streaming Support Implementation Plan

This plan defines the architecture and phased implementation for streaming audio in cmus (initially targeting **mp3quran.net** and **YouTube via `yt-dlp`**, while remaining extensible to future tools and catalogs).

It supersedes the draft notes in [`../investigations/streaming-support.md`](../investigations/streaming-support.md) by adopting a **thin C core + strictly standardized external provider plugins** model and addressing the concurrency, FFmpeg, ABI, caching, and UI consistency gaps identified during code review.

---

## 1. Design Principles

1. **Thin, source-agnostic C core:** cmus handles playback, caching, one generic async subprocess runner, and one generic UI view. Zero `libcurl`, zero C JSON parser, and zero site-specific logic inside cmus.
2. **Strict, uniform provider abstraction:** Every provider plugin—whether Python, Bash, Go, or a wrapper around `yt-dlp`—implements the **exact same 4-verb CLI contract** and **single tab-delimited record format (Protocol v1)**.
3. **cmus enforces a consistent UI (`SOURCE_VIEW`, key `8`):** Providers supply structured data (`dir`, `track`, `more`) and declare capabilities (`browse`, `search`, `resolve`). cmus strictly owns layout, colors, column alignment, breadcrumbs, keybindings, pagination, loading states, and error formatting—so every provider feels native and plugin authors never write UI logic.
4. **Separate "remote URL" from "live stream":** Seekable remote files (MP3/M4A/Opus over HTTPS) support duration, seeking, pausing, tags, and playback speed control without breaking existing `http://` ICY live radio streams.
5. **Never freeze the UI thread:** Provider calls, `yt-dlp` URL resolution, and FFmpeg network cancellation must never block the ncurses event loop or deadlock `player_lock()`.

---

## 2. Architecture Overview

```text
┌────────────────────────────────────────────────────────────────────────┐
│                              cmus (C)                                  │
│                                                                        │
│  Enforced Generic UI: SOURCE_VIEW (`8`) + :source-* commands           │
│   • Fixed layout: Breadcrumb header + 3 row types (dir / track / more) │
│   • Fixed keys: Enter, Backspace, /, S, e (queue), y (pl), a (lib)     │
│       │                                                                │
│       ▼                                                                │
│  stream/ (async worker thread + pipe wakeup to main_loop())            │
│   ├─ provider.c  : discover plugins, validate Protocol v1 `info`       │
│   ├─ runner.c    : fork/execvp + timeout + process-group cancel        │
│   ├─ resolve.c   : async URL resolve + TTL cache + 403 retry           │
│   └─ adapter.c   : track record -> track_info -> cache_put_ti()        │
│       │                                                                │
│       ▼  canonical URL + metadata (saved in cache.c / playlists)       │
│  Playback Engine (player.c + input.c)                                  │
│   ├─ http:// live stream ──────────────────► existing http.c (ICY)     │
│   └─ https:// or HTTP->HTTPS redirect                                  │
│        └─ (if url_match: async resolve) ───► ip/ffmpeg.c (HTTPS/seek)  │
└─────────────────────────────────┬──────────────────────────────────────┘
                                  │  Protocol v1 (fork/execvp + TSV)
        ┌─────────────────────────┼─────────────────────────┐
        ▼                         ▼                         ▼
┌───────────────────┐     ┌───────────────────┐     ┌───────────────────┐
│ providers/mp3quran│     │ providers/youtube │     │  future plugins   │
│ (Python 3 stdlib) │     │ (Python 3 + yt-dlp│     │ (any executable)  │
│                   │     │                   │     │                   │
│ caps: browse,     │     │ caps: search,     │     │ caps: any subset  │
│       search      │     │       resolve     │     │ of browse/search/ │
│ • local JSON cache│     │ • search (--flat) │     │    resolve        │
│ • direct .mp3 URLs│     │ • resolve (JSON)  │     │ • zero C changes  │
└───────────────────┘     └───────────────────┘     └───────────────────┘
```

---

## 3. Standardized Provider Plugin Contract (Protocol v1)

Every provider plugin is a single executable file placed in:
1. `$XDG_CONFIG_HOME/cmus/providers/` (or `~/.config/cmus/providers/`) — user plugins / overrides
2. `<datadir>/cmus/providers/` — bundled plugins

*(Dotfiles, files starting with `_`, and subdirectories are ignored during discovery.)*

### 3.1 Uniform 4-Verb Interface

All verbs use **one consistent format**: UTF-8 lines delimited by a single tab (`\t`), with fixed columns per record type.

| Verb | Required? | Purpose | Output format |
|---|---|---|---|
| `info` | **Always** | Declare protocol version, display name, capabilities, URL matchers | `key\tvalue` lines |
| `browse [node_id]` | If `browse` in `capabilities` | List children of `node_id` (omitted = root) | Item rows (`dir` / `track` / `more`) |
| `search <query>` | If `search` in `capabilities` | List items matching `<query>` | Item rows (`dir` / `track` / `more`) |
| `resolve <url>` | If `resolve` in `capabilities` | Resolve canonical URL to direct playable stream | `key\tvalue` lines |

#### 1. `info` (`key\tvalue`)
```text
protocol	1
name	youtube
title	YouTube
capabilities	search,resolve
match	https://www.youtube.com/
match	https://youtu.be/
match	https://music.youtube.com/
```
* `protocol`: must be `1` (cmus rejects incompatible versions cleanly with a log message).
* `name`: unique lowercase identifier (`[a-z0-9_-]+`), used in commands like `:source-open mp3quran`.
* `title`: human-readable label shown in `SOURCE_VIEW`.
* `capabilities`: comma-separated subset of `browse`, `search`, `resolve`.
* `match`: repeatable URL prefix for `resolve`-capable plugins so cmus matches URLs in memory without spawning a process.

#### 2. `browse [node_id]` and `search <query>` (unified item stream)
Both verbs return the **exact same 3 record types**, so cmus renders browse results and search results identically:

```text
dir	<opaque_id>	<title>	<info>
track	<canonical_url>	<title>	<artist>	<album>	<duration_sec>	<kind>
more	<cursor_id>	<label>
```

* **`dir`** (4 columns): navigable container/group.
  * `<opaque_id>`: provider-defined token passed back to `browse <id>`.
  * `<title>`: primary label (e.g. `Saad Al-Ghamdi`).
  * `<info>`: optional right-aligned detail (e.g. `114 surahs`, `Hafs`, or empty).
* **`track`** (7 columns): playable audio item.
  * `<canonical_url>`: stable URL stored in playlists/cache (direct HTTPS `.mp3`, YouTube page URL, etc.).
  * `<title>`, `<artist>`, `<album>`: plain UTF-8 metadata (may be empty).
  * `<duration_sec>`: non-negative integer seconds, or `-1` if unknown/live.
  * `<kind>`: `file` (finite, seekable) or `live` (live stream).
* **`more`** (3 columns, optional, last row): standardized pagination hook.
  * `<cursor_id>`: opaque token passed back to `browse <cursor_id>` or `search <query> --cursor <cursor_id>` to append the next page in-place.
  * `<label>`: optional label (defaults to `Load more...`).

#### 3. `resolve <canonical_url>` (`key\tvalue`)
```text
url	https://rr1---sn-....googlevideo.com/videoplayback?...
header	User-Agent: Mozilla/5.0 ...
header	Referer: https://www.youtube.com/
expires	1735689600
kind	file
title	Adele - Hello
artist	Adele
album	
duration	367
```
* `url` (required): direct playable HTTPS/HTTP URL.
* `header` (optional, repeatable): `Name: Value` headers forwarded to FFmpeg.
* `expires` (optional): Unix timestamp when the direct URL expires (falls back to `stream_resolve_cache_ttl`).
* `kind`, `title`, `artist`, `album`, `duration` (optional): metadata used when `:add <url>` probes an uncached URL.

### 3.2 Strict Division of Responsibilities (Making Plugins Easy)

| Responsibility | Owned by **cmus** (enforced once) | Owned by **Provider Plugin** |
|---|---|---|
| Screen layout, colors, truncation, UTF-8/Arabic width | Yes | Never |
| Keybindings, navigation stack, cursor restore on `Backspace` | Yes | Never |
| Local `/` filtering & `Loading...` / error display | Yes | Never |
| Track metadata persistence (`cache.c`) & resolve TTL cache + 403 retry | Yes | Never |
| Process timeouts, cancellation, stderr capture | Yes | Never |
| Fetching API / wrapping CLI tool (`yt-dlp`, etc.) | Never | Yes |
| Defining browse hierarchy (`dir` → `dir` → `track`) & search logic | Never | Yes |
| Caching provider-specific catalog API responses on disk (optional) | Never | Yes (under `$XDG_CACHE_HOME/cmus/providers/<name>/`) |

#### Provider Author Rules
* **MUST** output only Protocol v1 lines on `stdout` and diagnostics/errors on `stderr`.
* **MUST** sanitize `\t`, `\r`, `\n` out of all field values (replace with spaces).
* **MUST NOT** emit ANSI escape codes, terminal formatting, or interactive prompts on `stdin`.
* **Exit codes:** `0` = success; non-zero = error (cmus displays the last non-empty `stderr` line in `error_msg()`).

#### Minimal Provider Example (~25 lines of Python)
```python
#!/usr/bin/env python3
import sys

def emit(*cols):
    print("\t".join(str(c).replace("\t", " ").replace("\n", " ") for c in cols))

cmd = sys.argv[1] if len(sys.argv) > 1 else ""
if cmd == "info":
    emit("protocol", 1)
    emit("name", "demo")
    emit("title", "Demo Radio")
    emit("capabilities", "browse")
elif cmd == "browse":
    node = sys.argv[2] if len(sys.argv) > 2 else ""
    if not node:
        emit("dir", "chill", "Chill Stations", "2 stations")
    elif node == "chill":
        emit("track", "https://example.com/lofi.mp3", "Lofi Beats", "Demo", "Radio", -1, "live")
else:
    sys.exit("unsupported command")
```

To further simplify development, Phase 4 also includes a tiny **`scripts/check_provider.sh`** validator that exercises `info`, validates `protocol=1`, checks TSV column counts, verifies clean stdout/stderr separation, and catches formatting mistakes before loading a plugin into cmus.

---

## 4. Enforced Generic UI (`SOURCE_VIEW`, Key `8`)

Every provider renders inside the **exact same view** modeled on cmus's File Browser (`5` / `browser.c`):

```text
┌─ Sources / MP3Quran / Saad Al-Ghamdi / Hafs A'n Assem ─────────── [114 items] ─┐
│  001  Al-Fatihah              Saad Al-Ghamdi                            00:48  │
│  002  Al-Baqarah              Saad Al-Ghamdi                         02:14:03  │
│ >018  Al-Kahf                 Saad Al-Ghamdi                            29:18  │
│  ...                                                                           │
│  [ Load more... ]                                                              │
└────────────────────────────────────────────────────────────────────────────────┘
```

### Enforced UI Rules
1. **Header bar:** Always `Sources` at root, or `Sources / <Provider> / <Breadcrumb...>`, with right-aligned state (`[loading...]`, `[search: "<query>"]`, or `[N items]`).
2. **Uniform row rendering (3 types only):**
   * `dir` → `COLOR_WIN_DIR`, `<title>/` left-aligned, `<info>` right-aligned.
   * `track` → formatted with a dedicated cmus format option `format_source_track` (default e.g. `%-25%a %t%= %d`, displaying `LIVE` when `kind == live` and `--:--` when `duration < 0`).
   * `more` → standardized `[ <label> ]` row; pressing `Enter` fetches the next page and appends items in-place.
3. **Uniform capability-driven keybindings (`CTX_SOURCE`):**
   * `Enter` on provider root: opens `browse` if supported; if search-only (`CAP_SEARCH` without `CAP_BROWSE`, e.g. YouTube), automatically opens `:source-search <provider> ` in command mode.
   * `Enter` on `dir`: pushes breadcrumb (saving cursor index) and triggers async `browse <id>`.
   * `Enter` on `track`: plays track (resolving asynchronously if URL matches a `CAP_RESOLVE` provider).
   * `Enter` on `more`: fetches next page and appends to current list.
   * `Backspace`: pops breadcrumb and restores previous list and cursor position.
   * `/`: local vim-style jump/filter within the current list (`source_searchable`).
   * `S`: remote search prompt (`:source-search <provider> `); shows `"Provider '<name>' does not support search"` if `CAP_SEARCH` is absent.
   * `e` / `y` / `a`: add selected `track` to **Queue** / marked **Playlist** / **Library**. On a `dir`, fetches its direct `track` children asynchronously and adds them in order.
   * `r`: refresh current view (or re-scan providers when at root).

---

## 5. Phased Implementation Plan

### Phase 1: Playback Foundation, Media Semantics & Cache Fixes (C core)

**Goal:** Direct HTTPS URLs play, seek, pause/resume, support playback speed control, abort immediately on stop/quit, and persist metadata in cmus's cache without breaking `http://` live radio streams.

#### 1.1 Media & URL Semantics
* **`utils.h`:**
  * Keep `is_http_url()` (`http://`) for native HTTP and CDDB.
  * Add `is_https_url()` (`https://`) and `is_remote_url()` (`is_http_url(s) || is_https_url(s)`).
  * Update `is_url()` to include `is_https_url()`.
* **`track_info.h`:**
  * Add `enum media_kind { MEDIA_FILE = 0, MEDIA_URL_FILE = 1, MEDIA_LIVE_STREAM = 2 };` and `uint8_t media_kind;` on `struct track_info`.
  * Default `MEDIA_FILE` for local/cue/cdda, `MEDIA_LIVE_STREAM` for native `http://` ICY streams, `MEDIA_URL_FILE` for finite seekable URLs.
* **`ip.h`:**
  * Bump `IP_ABI_VERSION` (`2` → `3`) because `struct input_plugin_data` changes layout.
  * Add to `struct input_plugin_data`:
    * `unsigned int seekable_remote : 1;`
    * `char *resolved_url;` (optional direct media URL; `filename` stays canonical)
    * `struct keyval *http_headers;` (optional headers for URL plugins)
    * `_Atomic int *abort_flag;` (checked by FFmpeg interrupt callback)
  * Support optional plugin symbol `extern const char * const ip_url_schemes[];` loaded via `dlsym()` in `input.c` (no error if absent on existing plugins).

#### 1.2 Input Layer (`input.c`)
* **Fix `ip_read()` `fd == -1` UB:** Guard `FD_ZERO`/`FD_SET`/`select()` at `input.c:685-699` with `if (ip->data.fd >= 0)`.
* **Plugin dispatch in `ip_open()`:**
  * Add `get_ops_by_url_scheme(const char *scheme)` scanning loaded plugins exporting `ip_url_schemes`.
  * For `https://` (or when `ip->data.resolved_url` is set): bypass `open_remote()`, pick the URL-capable plugin (FFmpeg), call `ops->open(&ip->data)` with `fd = -1`.
  * For `http://`: keep `open_remote()` for ICY/PLS streams, **except** if `do_http_get()` receives a `301`/`302`/`303`/`307` `Location:` starting with `https://`, close the socket, set `resolved_url` to the HTTPS target, and hand off to the URL-capable plugin instead of failing with `-IP_ERROR_INVALID_URI`.
* **Gate capabilities on seekability, not just `remote`:**
  * Introduce `ip_is_seekable_remote(ip)` and `ip_is_live_stream(ip)` (`ip->data.remote && !ip->data.seekable_remote`).
  * Allow `ip_seek()`, `ip_duration()`, `ip_bitrate()`, `ip_codec()`, `ip_codec_profile()`, and normal `ip_read_comments()` when `!ip->data.remote || ip->data.seekable_remote`.
* **Abort hook & cleanup:** Add `ip_request_abort(ip)` setting `abort_flag = 1`, and free `resolved_url` / `http_headers` in `ip_close()` / `ip_reset()` / `ip_delete()`.

#### 1.3 FFmpeg Input Plugin (`ip/ffmpeg.c`)
* Export `const char * const ip_url_schemes[] = { "http", "https", NULL };`.
* Open `const char *target = ip_data->resolved_url ? ip_data->resolved_url : ip_data->filename;`.
* **Interrupt callback (`AVIOInterruptCB`):**
  * Allocate `AVFormatContext *ic = avformat_alloc_context();` before `avformat_open_input(&ic, ...)`.
  * Wire `ic->interrupt_callback.callback` to check `ip_data->abort_flag` so `avformat_open_input()`, `avformat_find_stream_info()`, `av_read_frame()`, and `avformat_seek_file()` unblock immediately on stop/quit/track change.
* **Network resilience & headers (`AVDictionary *opts`):**
  * When `is_remote_url(target)`: set `rw_timeout` (10s), `reconnect=1`, `reconnect_streamed=1`, `reconnect_delay_max=5`, plus formatted `headers` (and `user_agent`) from `ip_data->http_headers` when present.
* **Fix `ffmpeg_duration()` overflow:** Return `-1` when `ic->duration == AV_NOPTS_VALUE || ic->duration < 0`.
* **Dynamic seekability detection:**
  ```c
  ip_data->seekable_remote = (ic->pb && (ic->pb->seekable & AVIO_SEEKABLE_NORMAL) &&
          ic->duration != AV_NOPTS_VALUE && ic->duration > 0);
  ```
* **Propagate HTTP 403/401:** Map `AVERROR_HTTP_FORBIDDEN` / `AVERROR_HTTP_UNAUTHORIZED` to `-IP_ERROR_HTTP_STATUS` with `http_code = 403`/`401` so Phase 2 can re-resolve an expired direct URL once.

#### 1.4 Player Engine (`player.c`)
* Replace `ip_is_remote(ip)` checks with `ip_is_live_stream(ip)` in `_consumer_handle_eof()`, `player_play()`, and `player_pause()`.
* **`_prebuffer()`:** Keep full `buffer_nr_chunks` for `ip_is_live_stream(ip)`, but use a smaller target (1–2s) for `ip_is_seekable_remote(ip)` to keep start latency snappy.
* **Non-deadlocking abort:** Signal the active `ip`'s atomic abort flag **before** acquiring `player_lock()` in `player_stop()`, `player_play_file()`, `player_set_file()`, and `player_exit()` so a blocked `ip_read()` in `producer_loop()` exits immediately and releases `producer_lock()`.

#### 1.5 Audit of `is_http_url()` Call Sites
| Location | Current check | New behavior |
|---|---|---|
| `cmus.c:157` (`cmus_detect_ft`) | `is_http_url(name)` | `is_remote_url(name)` |
| `job.c:387` (`handle_line`) | `is_http_url(line)` | `is_remote_url(line)` |
| `job.c:487` (`do_update_job`) | `!is_http_url(ti->filename)` | Skip `stat()` / mtime update for `is_remote_url(ti->filename)` |
| `cache.c:440, 466` | `ip_is_remote` / `is_http_url` | `is_remote_url()` (and don't force reload for remote URLs with known tags) |
| `cache.c:515` (`cache_refresh`) | `!is_url(ti->filename)` | If `is_remote_url(ti->filename)` and `!force`, keep cached entry unchanged (do **not** re-open over network) |
| `ui_curses.c:579` (`TF_FILE`) | `is_http_url(info->filename)` | `is_remote_url(info->filename)` |
| `ui_curses.c:1392, 1803` (ICY title) | `is_http_url(...)` | `ti->media_kind == MEDIA_LIVE_STREAM` |
| `ui_curses.c:1812` (`status_display`) | `is_http_url(ti->filename)` | `is_remote_url(ti->filename)` (`"url"` vs `"file"`) |
| `tree.c:951` (`<Stream>` bucket) | `is_http_url(ti->filename)` | `ti->media_kind == MEDIA_LIVE_STREAM` |
| `expr.c:915, 1032` (`duration`/`stream`) | `is_http_url(ti->filename)` | `ti->media_kind == MEDIA_LIVE_STREAM` |
| `format_print.c:308` (`%?stream`) | `is_http_url(fo->fo_str)` | Add a `TF_STREAM` / `"stream"` boolean fopt populated from `ti->media_kind == MEDIA_LIVE_STREAM` in `ui_curses.c` |
| `server.c:105` (`cmus-remote -Q`) | `is_http_url(...)` | `ti->media_kind == MEDIA_LIVE_STREAM` |
| `mpris.c:414` (`mpris_track_uri`) | `is_http_url(filename)` | `is_remote_url(filename)` |
| `mpris.c:503` (`cmus:stream_title`) | `is_http_url(ti->filename)` | `ti->media_kind == MEDIA_LIVE_STREAM` |
| `ip/cdio.c:297` (CDDB) | `is_http_url(url)` | **Keep unchanged** (CDDB is HTTP-only) |

#### 1.6 Cache Persistence (`cache.c`)
* Bump `CACHE_VERSION` (`0x0d` → `0x0e`).
* Carve 1 byte from `struct cache_entry._reserved[52]` → `uint8_t media_kind;` (preserving `CACHE_ENTRY_TOTAL_SIZE` and `STATIC_ASSERT`).
* Add `cache_put_ti(struct track_info *ti)` so provider-created tracks persist in `~/.config/cmus/cache`; plain saved playlists then reload tags, duration, and `media_kind` locally with zero network traffic.

**Phase 1 Done Criterion:**
`:add https://cdn.mp3quran.net/.../018.mp3` plays via FFmpeg, shows ID3 title/artist and `29:18` duration, seeks accurately, pauses for 3+ minutes and resumes cleanly, works with playback speed (`[`/`]`), stops immediately on `:player-stop`, and reloads from cache on restart. Existing `http://` ICY radio streams remain unchanged.

---

### Phase 2: Async Provider Runner & Lazy URL Resolver (`stream/`)

**Goal:** cmus discovers Protocol v1 plugins, executes `browse`/`search`/`resolve` off the UI thread, and lazily resolves canonical URLs at playback time.

* `stream/provider.h` / `stream/provider.c`:
  * Unified item and provider structs (`SOURCE_DIR`, `SOURCE_TRACK`, `SOURCE_MORE`; `CAP_BROWSE | CAP_SEARCH | CAP_RESOLVE`).
  * Scans provider directories, runs `info`, validates `protocol == 1`, registers capabilities and `match` prefixes.
  * Strict TSV parser rejecting malformed lines with `d_print()` warnings without crashing.
* `stream/runner.c`:
  * Dedicated background pthread (`stream_worker`, independent of `worker.c`).
  * Safe `fork()` + `setpgid(0, 0)` + `execvp()` (never a shell), separate stdout/stderr pipes, timeout + 8 MiB stdout cap, process-group kill (`SIGTERM` → `SIGKILL`) on cancellation.
  * Two request lanes:
    1. Interactive `browse`/`search` (generation counter discards stale results; new request cancels previous child).
    2. Playback `resolve`.
  * Wakes `ui_curses.c:main_loop()` via a non-blocking pipe (`stream_fd` added to `SELECT_ADD_FD`, mirroring `job_fd`).
* `stream/resolve.c`:
  * In-memory TTL cache (`canonical_url` → `direct_url`, `http_headers`, `expires_at`).
  * **UI-initiated play:** If uncached/expired, displays `"Resolving..."` and resolves asynchronously on `stream_worker`, invoking `player_play_file_resolved()` on pipe wakeup (ignoring stale completions if user switched/stopped).
  * **Auto-advance (`_consumer_handle_eof()`):** Resolves on the consumer thread *before* acquiring `player_lock()` for `_producer_play()` (or via next-track prefetch), avoiding UI freezes.
  * **403/401 retry:** Evicts stale direct URL and re-resolves once.
  * **Uncached `:add <url>`:** When `ip_get_ti()` probes a `match`ed URL on `worker.c`, populates `track_info` tags/duration from `resolve` output.
* `stream/adapter.c`:
  * Converts `SOURCE_TRACK` → `struct track_info *`, stores in `cache_put_ti(ti)`, and balances `track_info_unref(ti)` after handing off to `play_queue_append()`, `pl_add_track_to_marked_pl()`, or `lib_add_track()`.

**Phase 2 Done Criterion:**
`:add https://www.youtube.com/watch?v=...` populates real title/artist/duration, playing resolves asynchronously without freezing ncurses, plays & seeks via FFmpeg, and survives restart in a saved playlist.

---

### Phase 3: Unified `SOURCE_VIEW` (Key `8`) & Commands

**Goal:** Deliver the enforced generic UI described in Section 4.

* Register `SOURCE_VIEW` (`options.h`, `options.c`, `CTX_SOURCE` in `keys.c`, `ui_curses.c`, `command_mode.c`, default key `8` in `data/rc`).
* Implement `source_view.c` (modeled on `browser.c`): `source_win`, `source_searchable`, breadcrumb stack with saved cursor positions, `dir` / `track` / `more` rendering via `format_source_track`, capability-gated `Enter`/`S`/`e`/`y`/`a`/`Backspace`/`r`.
* Commands in `command_mode.c`:
  * `:source-open <provider> [node_id]`
  * `:source-search <provider> <query>`
  * `:source-reload`
* Options in `options.c`:
  * `format_source_track` (default `%-25%a %t%= %d`)
  * `stream_provider_dir` (optional extra provider directory)
  * `stream_timeout` (default `15`)
  * `stream_resolve_cache_ttl` (default `3600`)

---

### Phase 4: Reference Providers & Plugin Validator

#### 4.1 `providers/mp3quran` (Python 3 stdlib)
* `capabilities`: `browse,search`
* Local JSON cache under `$XDG_CACHE_HOME/cmus/providers/mp3quran/` for `/api/v3/reciters?language=eng`, `/api/v3/suwar`, `/api/v3/riwayat` (7-day TTL).
* Hierarchy:
  * Root → reciters (`dir`, `reciter:<id>`, `<info>` = moshaf count).
  * `reciter:<id>` → moshafs (`dir`, `moshaf:<reciter_id>:<moshaf_id>`, `<info>` = `<N> surahs`); auto-skips directly to surahs when a reciter has only 1 moshaf.
  * `moshaf:<reciter_id>:<moshaf_id>` → surahs strictly filtered by `surah_list` (never assuming 114), URL `{server}{surah_id:03d}.mp3`, bundled English surah transliteration table, `kind=file`.
* `search <query>`: client-side case-insensitive match across cached reciters and surahs (returns matching `dir` and `track` rows).

#### 4.2 `providers/youtube` (Python 3 stdlib + runtime `yt-dlp`)
* `capabilities`: `search,resolve`
* `match`: `https://www.youtube.com/`, `https://youtu.be/`, `https://music.youtube.com/`
* Runtime check via `shutil.which("yt-dlp")` (or `$CMUS_YTDLP`); clean stderr message if absent.
* `search <query>`: `yt-dlp --no-warnings --flat-playlist --playlist-end 20 -J "ytsearch20:<query>"` → emits `track` rows with canonical page URL, title, uploader, duration, `live` vs `file`.
* `resolve <url>`: `yt-dlp --no-playlist --no-warnings -f "bestaudio[protocol^=http]/bestaudio/best" -J <url>` → extracts single direct URL, `http_headers`, `expire=` timestamp, and metadata (`title`, `artist`, `duration`, `kind`).

#### 4.3 Developer Tooling
* `providers/_template.py`: copy-paste starter template implementing Protocol v1 cleanly.
* `scripts/check_provider.sh <path>`: smoke-tests any provider executable (`info` schema, `protocol=1`, valid capabilities, column counts on `browse`/`search`/`resolve`, no ANSI escapes, clean exit codes).

---

### Phase 5: Build, Packaging & Verification

* **Build & packaging:**
  * Add `stream/*.o` and `source_view.o` to `cmus-y` in `Makefile` (zero new C library dependencies).
  * Update `scripts/install`, `scripts/uninstall`, and `scripts/package_speed_control.sh` to install `providers/mp3quran` and `providers/youtube` into `<datadir>/cmus/providers/` with `+x`.
  * Verify builds via `scripts/configure.sh` and `scripts/package_speed_control.sh`.
* **Verification checklist:**
  1. `scripts/check_provider.sh providers/mp3quran` and `scripts/check_provider.sh providers/youtube` pass.
  2. Direct HTTPS playback (`:add https://cdn.mp3quran.net/.../018.mp3`): duration, tags, seeking, speed control (`0.75x`/`1.5x`), pause >3 min & resume.
  3. HTTP→HTTPS 301 redirect playback.
  4. Existing `http://` ICY live radio stream regression check (`<Stream>`, ICY title updates, non-seekable).
  5. HTTPS live stream (duration `-1`, treated as live, no overflow).
  6. Network stall + immediate `:player-stop` / `:quit` (confirms `AVIOInterruptCB` prevents UI hang).
  7. `SOURCE_VIEW` (`8`): uniform UI across both `mp3quran` (drill-down, `Backspace`, `/`, `e`, `y`, `S`) and `youtube` (search-only auto-prompt on `Enter`, async resolve, auto-advance).
  8. Persistence: save playlist with mp3quran & YouTube URLs → restart cmus → metadata loads from disk cache without network fetches → playback works; simulated 403 triggers one re-resolve.
  9. `:update-cache` and `:update-lib` do not re-fetch cached remote URLs.
