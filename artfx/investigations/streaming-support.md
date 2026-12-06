> Q: I would like to implement /home/moises/Documents/Notes/current-files/inbox/mp3quran-guide.md, assess feasiblity and give me high level of how it can/should be done. Note, prioritize modular DRY approach (since we might integrate streaming from other sources with varient interfaces)

## Verdict

**Feasible and mostly a good fit** — but the guide's "just point cmus at the URL" assumption is not quite true for cmus. Two core gaps need fixing first, and one architectural cleanup is strongly recommended:

1. **cmus only recognizes `http://`, not `https://`.** `utils.h:is_http_url()` checks `strncmp(name, "http://", 7)`, and the native `http.c` has **no TLS**. The mp3quran CDN 301s plain HTTP to HTTPS, so native streaming cannot play it as-is.
2. **cmus conflates “URL” with “live non-seekable stream.”** `ip_is_remote()` disables seek, duration, pause, bitrate and codec in `input.c`/`player.c`, and `is_http_url()` makes duration infinite in `expr.c`, labels tracks `<Stream>` in `tree.c`, etc. mp3quran serves **finite, seekable MP3 files** with ID3 tags and Range support — treating them as live radio would be wrong UX.
3. **The good news:** `ip/ffmpeg.c` calls `avformat_open_input(ip_data->filename, ...)` directly, so it can fetch HTTPS itself and already supports seek, duration and tags. Verified locally:

```
duration=1758.09
bit_rate=96000
TAG:title=Al-Kahf
TAG:artist=Sa'ad Al-Gamidi
```

So the lowest-risk playback path is: **let ffmpeg handle HTTPS files**, keep the existing native `http.c` path for `http://`/ICY streams. No need for yt-dlp.

---

## Recommended architecture

Keep the provider layer independent of cmus internals. Three layers:

```
UI / commands
  :source-open, :source-search, :source-add ...
        │
Source framework (new stream/ directory)
  source registry → provider vtable → nodes/items → resolved track
  shared: HTTP + JSON, catalog cache, background jobs
        │
cmus playback adapter
  source_track → track_info (URL + tags + duration + media kind)
        │
Existing cmus core: playlist/queue/library/player/input plugins
```

### 1. Playback foundation (do this first)

Introduce a clearer media model instead of overloading `remote`:

- `input_plugin_data`: keep `remote`/URL flag, add `seekable_remote`.
- `track_info`: add `is_url` and `is_stream` flags, or an enum:
  `MEDIA_FILE`, `MEDIA_URL_FILE`, `MEDIA_LIVE_STREAM`.
- Use `is_stream` for infinite duration, `<Stream>` labels, ICY title handling.
- Use `is_url` for filename display, cache/mtime handling, URL detection.

Then add HTTPS support to `input.c`:

- Add `https://` to URL detection in `utils.h`, plus helpers:
  `is_http_url()` (native http), `is_https_url()`, `is_remote_url()`.
- Audit call sites currently using `is_http_url`: `cmus.c`, `job.c`, `cache.c`, `expr.c`, `tree.c`, `ui_curses.c`, `format_print.c`, `mpris.c`, `server.c`.
- In `ip_open()`: keep `open_remote()` for `http://`; for `https://`, select an **URL-capable input plugin** (ffmpeg) and call its `open()` with `fd = -1`, bypassing native HTTP.
- Add an optional exported plugin symbol, e.g. `ip_url_schemes[] = {"http","https",NULL}`, so this is not hard-coded to ffmpeg.
- Fix `ip_read()`: it currently `select()`s on `ip->data.fd` before `ops->read()`. With `fd == -1` that returns `EAGAIN` forever. Bypass the select when no fd.
- Adjust gating:
  - `ip_seek`, `ip_duration`, `ip_bitrate`, `ip_codec`, `ip_read_comments`: allowed when `seekable_remote`.
  - `player.c`: `_prebuffer`, `player_play`, `player_pause`, `player_seek`, `_consumer_handle_eof` must distinguish live stream vs seekable URL file.
- Optionally set ffmpeg network timeouts (`rw_timeout`) via `av_dict`.

**Done criterion:** `:add https://cdn.mp3quran.net/.../018.mp3` plays, reports ~29:18 duration, seeks, pauses and shows ID3 tags.

This is roughly 200–400 LOC plus audit/testing.

### 2. Generic source framework (the DRY part)

New `stream/` module, compiled into cmus:

- `stream/http.c`: shared HTTP/JSON helper using **libcurl** (available here, 8.5.0) + a tiny vendored JSON parser such as **jsmn**. Handles redirects, TLS, headers, proxy, ETag/TTL disk cache under `$XDG_CACHE_HOME/cmus/stream/`.
- `stream/source.h`: provider interface and neutral data model.
- `stream/source.c`: registry, in-memory catalog cache, resolve dispatch.
- `stream/provider_mp3quran.c`: only endpoint/JSON mapping and URL construction.
- `stream/adapter.c`: `source_track` → `track_info` and add to playlist/queue/library.

Suggested uniform provider interface, designed to cover flat lists, hierarchies, search and live streams:

```c
struct source_provider_ops {
    const char *name;
    int  (*open)(struct source_provider *, const struct source_config *);
    void (*close)(struct source_provider *);
    /* NULL parent = root. Returns groups and/or playable tracks. */
    int  (*browse)(struct source_provider *, const char *parent_id,
                   struct source_node_list *out);
    /* Optional; if NULL, generic UI filters browse results. */
    int  (*search)(struct source_provider *, const char *query,
                   struct source_node_list *out);
    /* Resolve a playable node to a stream URL + metadata. */
    int  (*resolve)(struct source_provider *, const char *node_id,
                    struct source_track_list *out);
};
```

Node/track model:

```c
enum source_node_kind { SOURCE_GROUP, SOURCE_TRACK };

struct source_node {
    char *id;
    char *title;
    char *subtitle;
    enum source_node_kind kind;
    struct source_track_hint hint;  /* duration, artist, ... */
};

struct source_track {
    char *url;
    char *title, *artist, *album, *genre, *comment;
    int duration;                   /* -1 unknown */
    enum source_media_kind kind;    /* FILE or LIVE_STREAM */
    struct keyval *http_headers;    /* optional, future providers */
};
```

This lets a flat radio provider return a list of `SOURCE_TRACK` nodes at root, a hierarchical provider return reciters → moshaf → surahs, and a search-only provider implement just `search()`.

**Important:** source network calls must not run on the UI thread. The existing `worker.c` is a **single serial thread** shared with library scans; use a separate `stream/worker.c` request queue (or add a second thread) so catalog fetches don’t stall library operations. Results should be posted to the ncurses main loop similarly to `job_push_result()`.

### 3. mp3quran provider specifics

- Fetch and cache:
  - `/api/v3/reciters?language=eng` — reciter → moshaf list
  - `/api/v3/suwar` — Arabic names, pages
  - `/api/v3/riwayat` — rewaya names
  - Cache aggressively; audio is immutable.
- Browse tree: **reciter → moshaf/rewaya → surah**.
- Filter surahs by parsing `surah_list`; **do not assume 114**.
- Build URL: `{server}{surah_id:03d}.mp3`.
- `/suwar` has **no English names**, only Arabic. Either display Arabic, use the MP3 ID3 `title`, or include a small static transliteration table.
- Provider can inject `track_info` directly with known metadata, avoiding one HTTPS open per surah when adding a whole reciter. Use `track_info_new()` + `track_info_set_comments()` rather than `cmus_add()`/`cache_get_ti()` for catalog insertion.
- Persistence: adding resolved URLs to normal/extended playlists works, but on restart cmus will reopen each URL for metadata. For many tracks, consider saving extended playlists (tags + duration) or a future `mp3quran://...` virtual URI resolved lazily by the source layer.

### 4. UI

Two viable stages:

- **MVP:** commands that populate playlists/queue, e.g.
  `:source-open mp3quran`, `:source-search kahf`, `:source-add ...`.
  Reuses all existing playlist/queue navigation — minimal UI code.
- **Proper source view:** a generic drill-down list (`SOURCE_VIEW`) backed by `source_node_list`; Enter opens group / plays track, Backspace goes up, `/` searches, mark/add operators mirror playlist bindings. Provider-agnostic, so new sources need no UI work.

Register commands in `command_mode.c`, optionally default bindings in `keys.c` / `data/rc`.

---

## Suggested implementation order

| Phase | Work | Risk |
|---|---|---|
| 0 | Verified: ffprobe/ffplay/HTTPS/Range/tags | done |
| 1 | URL/stream semantics refactor + HTTPS via ffmpeg URL plugin | medium, core-touching |
| 2 | Shared `stream/http.c`, provider vtable, async worker | medium |
| 3 | `provider_mp3quran.c` + adapter + commands | low |
| 4 | Generic source view (optional) | medium |
| 5 | Persistence/favorites, caching polish | low |

Rough effort: Phase 1 ~1–2 days; source framework + provider ~4–6 days; full UI ~3–5 days.

---

## Main risks / tradeoffs

- **HTTPS backend choice:** ffmpeg is available here (`CONFIG_FFMPEG=y`), but it is optional upstream. If cmus must work without ffmpeg, add a libcurl audio backend later. I’d avoid hand-adding TLS to `http.c` for now — the fd-based streaming/ICY code makes it invasive.
- **Semantics refactor touches many files.** It is the main regression risk, but doing it now prevents hacks like “mp3quran is treated as infinite radio.”
- **`is_http_url()` is used in ~15 places.** Split it carefully rather than globally replacing it.
- **API has no `/search`.** Filter client-side.
- **Respect caching/rate limits**; audio is immutable, catalog data is not.
- **Arabic names** need UTF-8 display handling; cmus already handles Unicode, but consider width/alignment.

**Recommendation:** land Phase 1 first as a small, testable change (HTTPS + seekable-URL semantics), then build the provider framework around the neutral `source_*` model. That gives you mp3quran quickly while keeping future sources as one-file provider implementations rather than new playback paths.

I can write this up as a design doc in the repo or start implementing Phase 1.


===

## Youtube
Yes — that’s the right shape, and it fits the earlier design well. The split is:

- **yt-dlp** = search backend + URL resolver.
- **ffmpeg/libavformat** = decoder/player. No ffplay needed.
- **cmus** = search view, result list, selection, queue/playlist integration.

I verified the search path works locally:

```bash
yt-dlp --flat-playlist --playlist-end 2 -J "ytsearch2:adele hello"
# entries contain: id, title, duration, uploader/channel, url
# url is already the full https://www.youtube.com/watch?v=... page URL
```

And direct playback resolution works:

```bash
yt-dlp -f "bestaudio[ext=m4a]/bestaudio" -g "https://www.youtube.com/watch?v=YQHsXMglC9A"
ffprobe <direct-url>   # duration=366.9, bit_rate=129488
ffmpeg -ss 120 ...     # seek works
```

## UX flow

```
:yt-search adele hello
        │
        ▼
Search view:  "Adele - Hello (Official Music Video)  Adele  6:07"
              "Adele - Hello (Lyrics)               Rare Vibes  4:50"
        │
   Enter plays selected, `a` queues, `p` adds to playlist, `/` searches again
```

Results are transient; users can queue them or add them to a playlist. Persisted playlist entries store the **YouTube page URL**, not the expiring `googlevideo.com` URL.

## Architecture

Same layered approach as before, with search added as a provider capability:

```
str_search view (new SEARCH_VIEW, or transient playlist MVP)
        │
source/provider abstraction
   provider_ytdlp: search(query, limit) -> source_track[]
                   resolve(page_url)    -> direct media URL
        │
async worker + yt-dlp process runner + JSON parser
        │
cmus adapter: source_track -> track_info (page URL + title/artist/duration)
        │
existing cmus playlist/queue/player
        │
input-layer URL resolver: page URL -> direct URL -> ffmpeg HTTPS path
```

The key point for DRY: **the search view should not know about yt-dlp or YouTube.** It should consume `source_track` results from a backend. Later, mp3quran, podcasts, or radio sources can implement the same `search()`/`browse()` interface.

## Backend: yt-dlp search and resolve

Two operations:

### 1. Search

Run:

```text
yt-dlp --no-warnings --flat-playlist --playlist-end N -J "ytsearchN:<query>"
```

- `--flat-playlist` is important: it returns metadata without extracting every video. That is what makes search fast.
- Parse entries into:

```c
struct source_track {
    char *page_url;      /* entry.url, e.g. https://www.youtube.com/watch?v=... */
    char *title;
    char *artist;        /* uploader/channel */
    int duration;
    /* no direct media URL yet */
};
```

- If `yt-dlp` is missing or fails: show a clear error in the status line.
- Cache search results in memory for a short time (or not at all initially).

### 2. Resolve playback

When a result is played, run:

```text
yt-dlp --no-playlist --no-warnings -f bestaudio/best -g <page_url>
```

- Returns the expiring direct media URL.
- Cache it keyed by page URL, with TTL based on the `expire=` parameter or a fixed interval.
- On 403/expiry, re-resolve once.
- The ffmpeg input plugin then plays the direct URL with seek/duration/tags.
- Prefer `-g` for playback (faster); use `-J` only when metadata is needed.

Use `fork`/`exec` with an argv array, not a shell. Add timeout, output-size limit, and cancellation.

## cmus integration

### A. Input-layer resolver

This is what makes search results, queue entries, and saved playlists work:

- `track_info->filename` stays the **YouTube page URL**.
- In `ip_open()`/`ip_new()`, before native HTTP or plugin dispatch, ask the resolver registry:
  - if the URL is resolvable, get the direct media URL,
  - pass the direct URL to the ffmpeg plugin instead of the page URL.
- Keep the original page URL for display, playlist persistence and track identity.
- Add `is_url` / `is_stream` semantics as discussed earlier so YouTube files are seekable finite tracks, not infinite radio streams.

Without this, `:add <youtube-url>` and saved playlists would fail because ffmpeg cannot open a YouTube page URL directly.

### B. Search worker

Do not run yt-dlp from the UI thread. Add a dedicated stream/search worker:

- request queue: one active search at a time,
- generation counter to discard stale results,
- kill the child process when a new search starts,
- write completed results to a pipe,
- add that pipe fd to `main_loop()` alongside `job_fd`,
- on wakeup, update the search view.

The existing `worker.c` is a single serial thread shared with library scans; use a separate thread so searches don’t stall library operations.

### C. Search view

Two viable levels:

**MVP: transient playlist**
- `:yt-search <query>` fills a hidden/transient playlist with result tracks and switches to the playlist view.
- Reuses navigation, marks, queue/playlist add, and playback.
- Least code, but UX is “search results as a playlist.”

**Proper: `SEARCH_VIEW`**
- New enum value in `options.h`, `view_names` entry, `CTX_SEARCH` key context.
- Reuse `editable` + `simple_track` for the result list — it already gives you selection, marks, sorting and window behavior. The play queue uses the same pattern.
- Each result is a synthetic `track_info`:

```c
ti = track_info_new(page_url);
track_info_set_comments(ti, comments_with_title_and_artist);
ti->duration = duration;
```

- Add to queue with `play_queue_append(ti, NULL)` — no cache/network open needed.
- Add to playlist with `pl_add_track_to_marked_pl(ti)`.
- Play with `player_play_file(ti)`, or load results into the queue and call `cmus_next()` to get “play from here, then continue through results.”
- Bind `/` in this view to a remote search prompt. Simplest implementation: `push "yt-search "` into command mode; later add a dedicated prompt mode if desired.

The new view touches several `switch (cur_view)` sites in `ui_curses.c`, `command_mode.c`, `keys.c`, and `options.c`, but reusing `editable` keeps the actual view logic small.

## Configuration

Add options such as:

```text
stream.backend=yt-dlp
stream.ytdlp_path=yt-dlp
stream.ytdlp_format=bestaudio/best
stream.ytdlp_args=
stream.search_results=20
stream.cache_ttl=...
```

Runtime-detect yt-dlp; no compile-time dependency on it. Vendored jsmn is enough for parsing search JSON; libcurl is only needed later for catalog providers like mp3quran.

## Implementation order

1. **Playback foundation** — HTTPS URL path via ffmpeg + URL/stream semantics + input-layer resolver hook.
2. **yt-dlp process helper** — run/capture/cancel, JSON parsing, `search` and `resolve`.
3. **Resolve-on-play** — prove a YouTube page URL in a queue/playlist plays and seeks.
4. **Search command + MVP result list** — transient playlist or minimal `SEARCH_VIEW`.
5. **Polish** — async cancellation, result cache, URL-expiry cache, prefetch next track, key bindings, error handling.

## Main risks

- **Resolver latency:** each play costs roughly 1–2s for yt-dlp. Cache direct URLs and optionally prefetch the next queue item.
- **Expiry:** never persist direct `googlevideo.com` URLs; always persist the page URL.
- **YouTube changes/throttling:** yt-dlp updates are part of maintenance; handle 403 by re-resolving.
- **UI integration cost:** a dedicated view touches many view switches. The transient-playlist MVP avoids most of that if you want to validate the backend first.
- **Persistence:** saved playlist entries only work if the input layer resolves page URLs. This is the strongest reason to build the resolver hook early.

Bottom line: this is very feasible. Build the search as a provider-agnostic result list, keep yt-dlp behind a “search + resolve” backend, and resolve page URLs at playback time. That gives you the YouTube search experience without committing cmus to YouTube-specific playback paths.
