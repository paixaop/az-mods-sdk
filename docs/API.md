# API reference (ABI version 2)

Include [`azmod-mod.h`](https://github.com/paixaop/az-mods-sdk/blob/main/include/azmod-mod.h)
and store the `az_core_v1` pointer passed to `init()`. The header defines the
public ABI. This page explains when to call each service, how to check support
and how long returned data stays valid.
See [Guidelines](GUIDELINES.md) for callback and crash-safety rules.

| To do this | Start with |
| --- | --- |
| Add settings or a page | [`cfg_get` and `cfg_set`](#settings), [`register_row`](#rows-in-the-mod-menu), [`register_screen`](#your-page), [`official_setting_read` and `official_setting_write`](MOD-MENU-KEYS.md) |
| Ask for text or add a source | [`text_entry`](#native-text-entry), [`source_service`](#source-browser) |
| React to a loaded deck | [`on_deck_status` and `deck_status_release`](17-deck-status.md) |
| Read a deck or prepare a command | [`deck_snapshot`, `native_cues` and `command_target`](13-track-data.md#observations-events-and-commands) |
| Read a USB track's saved data | [`track_resolve`, `track_request` and `track_acquire`](13-track-data.md#identity-and-stored-data), [`waveform_request` and `waveform_acquire`](13-track-data.md#detailed-waveform-windows) |
| Change a loop or cue | [`command_submit_async` and `command_acknowledge`](13-track-data.md#asynchronous-command-ownership), [`cue_batch_submit_async`](13-track-data.md#create-cues-at-explicit-source-positions) |
| Browse or edit a USB playlist | [`lib_playlists` and `lib_tracks`](#the-library-on-a-usb), [`playlist_order` and `playlist_move`](#ordered-usb-playlist-edits), [`playlist_copy`](#ordered-copy-into-a-playlist-folder), [`playlist_children` and `playlist_edit`](#playlist-and-folder-edits) |
| Open Plan Set from a USB playlist | [`on_plan_set` and `plan_set_resolve`](#plan-set-on-a-usb-playlist) |
| Request phrases or vocals | [`analysis_service`](18-track-analysis.md) |
| Set up remembered Beatport login | [`beatport_login_service`](#beatport-login-service) |

- [Threads and timing](#threads-and-timing)
- [Your descriptor: `az_mod_v1`](#your-descriptor-az_mod_v1)
- [Turning a mod off live: `stop()`](#turning-a-mod-off-live-stop)
- [Core services: `az_core_v1`](#core-services-az_core_v1)
  - [Rows in the Mod Menu](#rows-in-the-mod-menu), [control frames](#control-frames-filters),
    [touch](#touch-and-pointer), [surfaces](#what-is-on-screen-and-surfaces),
    [deck state](#deck-state-and-events), [threads](#feedback-and-threads),
    [other programs](#other-programs), [the library](#the-library-on-a-usb),
    [audio taps](#audio-taps)
- [Your page: `az_screen_v1`](#your-page-az_screen_v1)
- [Control frames: `on_frame`](#control-frames-on_frame)
- [Versioning and `AZ_HAS`](#versioning-and-az_has)
- [Track data and native services](#track-data-and-native-services)
- [Public helpers](#public-helpers)

## Threads and timing

| Callback | Called | Thread | Budget |
|---|---|---|---|
| `az_mod_v1_entry()` | right after the core loads the library | the core's UI thread | return a pointer to a static struct |
| `init(core)` | before other callbacks, including on live re-enable | the core's UI thread | setup only, under a few milliseconds |
| `stop()` | during live disable when supported | the core's UI thread | signal workers to stop and reset state for the next `init()` |
| `tick()` | periodically, up to about 30 times a second; the rate varies | the core's UI thread | well under 1 ms |
| `on_draw`, `on_input`, `on_enter` | while your page is the active Mod Menu screen | the core's UI thread | `on_draw` well under a frame (a few ms) |
| `on_frame(bus, frame, len)` | for each control-surface frame | the deck's I/O path | microseconds |
| frame and touch filters | for each frame or touch report | the deck's I/O path | microseconds; a filter over 200 µs on 8 calls is switched off for the session |
| row callbacks, surfaces (`on_paint`, `on_input`), `confirm` and `post_ui` callbacks, deck/data events, command completion | when they happen | the core's UI thread | well under 1 ms |
| audio tap callbacks | for each block of a deck's audio | the core's tap thread (not the audio thread) | under the block's duration |
| threads you start (`thread_start`) | whenever you like | your own | no limit, but don't make the deck wait |
| hooks you claim | whenever the deck runs the hooked code | whichever thread the deck uses | as little as possible |

`tick()` is optional and may be `NULL`. Its rate varies, so time anything with a monotonic
clock (`clock_gettime(CLOCK_MONOTONIC, ...)`), not by counting ticks. A mod can also run
entirely from callbacks it registers in `init` (deck events, filters, surfaces, `post_ui`, its
own threads); see [How a mod runs](03-first-mod.md#5-how-a-mod-runs).

Rules that follow from this table:

- `tick`, the screen, row and surface callbacks and `init` all run on the core's UI
  thread, one at a time, so state shared only between them needs no locking.
- `on_frame`, filters, audio taps, your own threads and hooks run on other threads. State
  they share with `tick` or your page must be a plain word read and written with atomics
  (`__atomic_load_n`, `__atomic_store_n`). Don't hold a lock for long, or share a
  half-updated structure.
- Which services you can call from where:

  | From | Settings (`cfg_*`), `data_dir`, `assets_dir` | `log` | Drawing |
  |---|---|---|---|
  | `init`, `tick`, page and surface callbacks | yes | yes | only in `on_draw` / `on_paint` |
  | a thread the mod started | yes (they are thread-safe) | yes | no |
  | `on_frame`, frame and touch filters | refused (the control bus must not block) | queued: 8 lines per mod, written at the next tick; more are dropped and counted | no |
  | a hook | avoid: it runs on EP147's own threads | on a change only | no |

- Don't block, sleep, do file or network I/O, or allocate heavily in any callback
  ([Guidelines](GUIDELINES.md#3-keep-the-busy-paths-fast)).
- Mods are loaded once, when EP147 starts, and the library is never unloaded. If `init`
  returns non-zero, the core stops calling the mod but the library stays mapped. A mod can
  also provide the optional [`stop()`](#turning-a-mod-off-live-stop), which lets the Mod Menu
  turn it off and on without a reload.
- The core loads up to 16 mods: the first 16 `community-mods.<id> = on` lines in `MODS/azmods.cfg`.

## Your descriptor: `az_mod_v1`

Define one as a `static const` global and return it from `az_mod_v1_entry()`.

```c
static const char *const FW_TAGS[] = { "any", NULL };
static const az_mod_v1 MOD = {
    .abi = AZ_MOD_ABI, .size = sizeof(az_mod_v1), .id = "beat-counter",
    .fw_tags = FW_TAGS, .init = init, .tick = tick, .on_frame = NULL,
};
const az_mod_v1 *az_mod_v1_entry(void) { return &MOD; }
```

- `abi`: `AZ_MOD_ABI`. The core refuses a mod built for another ABI.
- `size`: `sizeof(az_mod_v1)`. Lets a newer core read an older mod safely.
- `id`: the same `id` as in `azmod.json`: 3 to 32 characters from `a-z`, `0-9` and `-`.
  Keep it stable for the life of the mod: it prefixes your settings in `MODS/azmods.cfg` and
  names your log.
- `fw_tags`: a `NULL`-terminated list of the firmware tags you tested on, or
  `{ "any", NULL }` for a mod that uses only core services. It must agree with `"firmware"`
  in `azmod.json`. See [Hooks and firmware tags](05-hooks-and-firmware.md).
- `init`: called with the core's services on each activation. Claim hooks, register the page
  and read settings here.
    - Return `0` to stay loaded. Any other value means the core doesn't call the mod again
      and shows the number as the reason (`Its init() returned 2`).
    - The library isn't unloaded, because a thread or pointer it left behind may still point
      into it. The `core` pointer stays valid for the life of the process.
    - **Claim hooks last**, after everything else in `init` that can fail
      ([why](05-hooks-and-firmware.md#claim-from-init-last)).
- `tick`: called periodically, up to about 30 times a second at a varying rate; time with a
  monotonic clock, not by counting calls. For bookkeeping only. May be `NULL`.
- `on_frame`: control-surface frames (below). May be `NULL`.
- `stop`: optional cleanup for [live disable](#turning-a-mod-off-live-stop).

`az_mod_v1_entry` is the only exported symbol. The header declares it with `AZ_MOD_EXPORT`,
so a definition stays visible under `-fvisibility=hidden`.

## Turning a mod off live: `stop()`

`stop` is an optional member of `az_mod_v1`: `void (*stop)(void)`. Needs AZ-MODS 1.2.9 or
newer. With it, the Mod Menu turns the mod off and on while the deck runs. Without it, the
change waits for a reload, as before.

What the core does when the DJ turns a mod off:

1. It stops calling the mod (`tick`, `on_frame`, filters, callbacks, pages, rows).
2. It waits up to 500 ms for calls already running in the mod on other threads to return.
   If one does not return, `stop()` is not called, and turning the mod on waits for a reload.
3. It calls `stop()` on the UI thread. Your settings (`cfg_*`) and `log` work inside it.
4. It forgets the mod's rows, input handlers and deck registrations, stops programs the
   mod launched, and waits up to 1 s for threads started through `thread_start` to end. If
   any still run, the mod stays off until a reload.

What `stop()` must do: undo what `init` did. End the threads it started, release anything it
changed outside the core's services, and free or reset its state. Turning the mod on calls
`init()` again on the same loaded library, so do setup in `init()`, never in static
initializers, and leave no state behind that a second `init()` would trip over.

A mod that claims hooks (`claim_hook`) is not stopped live: the change waits for a reload and
`stop()` is not called. The same holds for mods the core marks as having used something that
lasts until the next start (for example vtable slots, surfaces, X windows, audio taps or
hand-offs). When `stop()` freezes or crashes EP147, the mod is suspended as a failing `init()`
would be.

Staying compatible with older cores: a core older than 1.2.9 has no `stop` member and never
calls it. Build against this header and set `.stop` in the descriptor: an older core reads the
descriptor by its `size` and ignores the extra member, so the mod loads as before and a change
takes effect after a reload. From your own code, `AZ_MOD_HAS_STOP(&MOD)` tells whether a
descriptor carries a `stop`.

A core call as the last statement of `stop()` can be compiled into a tail call, which the
core reads as coming from outside your mod and refuses. Build with `-fno-optimize-sibling-calls`
(the template does), or end `stop()` with a plain statement.

## Core services: `az_core_v1`

`init` receives a pointer to this table; keep it in a static. Every service that takes an `id`
expects the mod's own id (the same string as `az_mod_v1.id`), and the core checks that the
call comes from that mod's code. A call with another mod's id is refused and logged once.

Deck numbers are `0..3` everywhere (deck 1 is `0`). **`-1` means unknown. Don't
replace an unknown with a guess.**

### Header fields

| Field | Meaning |
|---|---|
| `abi` | The core's ABI version. This header uses `AZ_MOD_ABI` (2). |
| `size` | `sizeof(az_core_v1)` in the core you are running on. Used by `AZ_HAS`. |

### Deck identity

These are for hook mods, which receive EP147's own objects. They give the core's answer to
"which deck is this?", so a mod doesn't have to derive it again.

**`int deck_for_ds(void *ds)`**

Given one of the deck program's per-deck state objects (something a hook receives), returns
its deck `0..3`, or `-1`.

**`int deck_for_modeobj(void *obj)`**

Given a pad-mode or widget object, returns its deck `0..3`, or `-1`.

### Hooks

**`int claim_hook(const char *id, uintptr_t addr, void *hook, void **orig)`**

Redirects the function at `addr` to `hook` and stores a pointer that runs the original in
`*orig`. The reason for a refusal is always written to the mod's log, even with logs off.

- Returns `0` on success.
- Non-zero means refused: the address is within 16 bytes of an existing hook (the core's or
  another mod's) or not inside EP147's code, the mod is not allowed hooks
  (`"firmware": ["any"]` or `"hooks": false`), the installer declined the function, or the
  call came from outside `init`.

The hook runs on whatever thread EP147 calls that function from, calls `*orig` exactly as
EP147 would have, and returns fast. For refusal reasons and the rules for hooks, see
[Hooks and firmware tags](05-hooks-and-firmware.md#claim_hook).

### Settings

**`int cfg_get(const char *id, const char *key, int def)`**

Returns your stored value for `key`, or `def` if none.

**`void cfg_set(const char *id, const char *key, int val)`**

Stores a value. Cheap: the write to disk happens later, off your thread.

Values are integers (booleans are `0`/`1`). Keys are up to 31 characters, without `=`, `$`
or control characters such as a newline (`a-z`, `0-9` and `_` are safe), and stay the same
across versions. A mod can store up to 32 keys; `cfg_set` ignores a key it cannot store.
Values live in the settings file on the USB, `MODS/azmods.cfg`, so they go with the USB from
deck to deck: `<id>:cfg.<key> = <number>` and `<id>:str.<key> = "<text>"`, beside the line
`<id>:owner.repo` that names the repository they belong to. A key character outside `a-z`,
`0-9`, `.`, `_` and `-` is written as `:` and two hex digits. Another author's mod installed under
the same id starts with no values.

Changes are written about 250 ms after the last change, at most once every
5 seconds while a mod keeps changing values, and at once when the user leaves the mod's page
or reloads from the Mod Menu.

Read settings once in `init` and keep them in memory. Call `cfg_set` when a value changes,
not every tick.

#### Text settings

Text settings arrived in core 1.2.3; check with `AZ_HAS(core, cfg_set_str)`.

**`int cfg_get_str(const char *id, const char *key, char *buf, int n, const char *def)`**

Copies your stored text for `key` (or `def`) into `buf` and returns its length.

- `n`: the most bytes copied, including the terminating zero. Text is cut at a character
  boundary.
- Returns the length it copied, after any cut to fit `buf`.

**`void cfg_set_str(const char *id, const char *key, const char *val)`**

Stores one line of text: line breaks and control characters are dropped, and text past 127
bytes is cut at a character boundary. Same file and timing as `cfg_set`; the value is written in double quotes.

Text keys follow the same rules as number keys; a text key and a number key with the same name
are two different values. A mod can store 16 of them on top of the 32 number keys.

Text settings suit a chosen name, a color or a URL. Anything bigger, or data rather than a
setting, belongs in the mod's folder on the USB (below).

### Files: your folders on the USB stick

The deck's settings partition is small (about 61 MB, shared with the deck and AZ-MODS), so a
mod's files live on the USB it was installed from. The mod itself runs from the deck's
copy and keeps running after an eject; only its files are gone until the USB is back.

Both services arrived in core 1.2.3 (`AZ_HAS(core, data_dir)`).

**`const char *data_dir(const char *id)`**

Returns `<stick>/MODS/community-mods/<id>/data` on the USB your mod was installed from. The
core creates it for you; it is yours to read and write. It is kept when your mod is updated or
reinstalled, and deleted with the mod when the mod is removed. It is never copied to the deck,
and a package must not contain a `data/` folder. A user clears it by deleting the folder on a
computer.

The folder belongs to the repository your mod came from: a mod with the same id from another
repository gets an empty folder, and the same applies to settings.

**`const char *assets_dir(const char *id)`**

Returns `<stick>/MODS/community-mods/<id>/assets`, the `assets/` you shipped. It is read-only: an
update replaces the whole folder. `NULL` if you ship no `assets/`.

Both return an absolute path with no trailing slash (`"%s/save.txt"`), or `NULL` when that
USB is not in the deck right now (ejected, or not yet mounted when `init` runs at power-on).
The answer is rechecked at most every 2 seconds, and immediately when a cached folder has
gone.

- Call them each time you need a file rather than keeping the pointer.
- `data_dir` creates the folder; don't create either folder from the mod
  ([Guidelines](GUIDELINES.md#files-on-the-usb-not-the-deck)).
- They touch the disk: call them from `init` or one of the mod's own threads, not from
  `on_frame`, `on_draw` or a hook.

A package is at most 16 MB unpacked. A mod can fetch larger files into `data_dir` from a
thread of its own.

### Log

**`void log(const char *id, const char *fmt, ...)`**

`printf`-style, one line per call (a trailing newline is optional).

| | |
|---|---|
| File | `/tmp/azmod-community/<id>.log` on the deck (RAM, cleared at power-off), written as each line arrives |
| Written | only while `/home/root/settings/azmod-logs.on` exists, except the core's own lines about the mod (its load result, refused hooks and refused service calls), which are always written |
| Line length | cut at about 400 characters (about 160 for lines queued from `on_frame` and filters) |
| Size | at most 256 KB per file; at the first line of each start, a file over 128 KB moves to `<id>.log.1` and a new one begins; lines past the cap are dropped until the next start |

Each line is a file write: log on a change, not every tick or frame.

### Firmware

**`const char *fw_tag(void)`**

Returns the running firmware's tag, `ep147-<16 hex>`. The string is static and valid for the
life of the process.

When one build supports several firmware tags, call it in `init` to pick the matching set of
addresses. See [Hooks and firmware tags](05-hooks-and-firmware.md).

### Your page

**`int register_screen(const char *id, const az_screen_v1 *scr)`**

Gives your mod a page under Mod Menu > Community Mods > Installed > your mod. Pass a pointer
to a `static const` struct: the core keeps the pointer.

Core 1.2.8 shows the selected mod's details and a **Settings** button in Installed.
Pressing Settings (or the browse knob on the selected mod) slides its page across the
full content width. Simple controls appear directly below the standard mod details.
Use `AZ_SCREEN_DEDICATED` for a complex editor that needs the whole content area.

- Returns `0` on success, or non-zero if called outside `init` or if `scr` has no `on_draw`
  or too small a `size`.

### Drawing

Call these only from `on_draw` (or a surface's `on_paint`), with the `az_draw *` that call
was given. The pointer is valid only during the call: a pointer kept and used later draws
nothing, and its first such use is logged. Coordinates are device pixels (the panel is
1280x800). Everything is clipped to the area; text is cut off at the edge, not shortened.

**`void draw_header(az_draw *d, const char *title)`**

Draws the standard Mod Menu page header (title and divider line) in the active theme. It
takes the first `row_height` of your area; start your own rows one `row_height` below.

**`void draw_text(az_draw *d, int x, int y, const char *s, int px, uint32_t rgb)`**

Draws text in the menu font at size `px`, 8 to 96 (other sizes are clamped). (`x`, `y`) is
the top left of a line box `px * 3 / 2` pixels tall, and the text is centered vertically in
that box.

**`void fill_rect(az_draw *d, int x, int y, int w, int h, uint32_t rgb)`**

Draws a filled rectangle.

**`void draw_rect(az_draw *d, int x, int y, int w, int h, int width, uint32_t rgb)`**

Draws a rectangle outline, `width` pixels thick.

**`void draw_checkbox(az_draw *d, int x, int y, int size, int on, int highlighted)`**

Draws the standard Mod Menu checkbox (`size` 1 to 512).

**`uint32_t color(int role)`**

Returns the active theme's color for a role (below), as `0xRRGGBB`.

**`int row_height(az_draw *d)`**

Returns the height of a standard Mod Menu row: the screen height x 50 / 800, so 50 px on the
deck's panel. Lay out pages in these units.

**`int text_width(const char *s, int px)`**

Returns the width `draw_text` would use for `s` at size `px`. `px` is clamped to 8..96, as in
`draw_text`.

**`void request_redraw(void)`**

Asks for the page to be repainted soon. Cheap. Call it when something shown has changed
(compared at the precision it is shown), not every tick. A clock with seconds needs one a
second; a BPM that moves with the pitch fader stays readable at a few a second.

Color roles let a page match the Day theme and the dark themes:

| Role | Use |
|---|---|
| `AZ_COL_TEXT` | normal text |
| `AZ_COL_TEXT_DIM` | secondary text, hints, dividers |
| `AZ_COL_HI` | the highlight (selected row) background |
| `AZ_COL_HI_TEXT` | text on the highlight |
| `AZ_COL_BG` | the page background |

A hard-coded white is invisible in the Day theme, so take colors from `color(...)`.

### Read-only deck state

All of these may answer "unknown" ([Guidelines](GUIDELINES.md#1-unknown-means-do-nothing)).
Call them from `tick` and page callbacks, not from `on_frame` or hooks.

**`int deck_count(void)`**

Returns the number of decks in the current view: `2` or `4`.

**`int deck_loaded(int deck)`**

Returns `1` if a track is loaded on `deck`, else `0`.

**`double deck_bpm(int deck)`**

Returns the current BPM (with pitch), or `0` if unknown, no track, or outside 20 to 400.
Refreshed every 250 ms.

**`int deck_title(int deck, char *buf, int n)`**

Copies the loaded file's name without its extension when the core knows it, otherwise the
track's title from the library, into `buf`, and returns its length.

- `n`: the most bytes copied, including the terminating zero. `buf` is always terminated.
- A name too long for `buf` is cut: a file name by bytes, a library title at a character
  boundary.
- Returns the length; `0` means unknown.

**`int ui_theme(void)`**

Returns the active theme. Later versions may add more: treat any value other than `1` as
dark. Prefer `color()` for drawing; use this only to choose between two looks.

| Value | Theme |
|---|---|
| `0` | themes off (the deck's stock look, dark) |
| `1` | Day (light) |
| `2` to `5` | the AZ-MODS, Midnight, Ember and Forest dark themes |

### Added in core 1.2.3

The services below appear after `ui_theme` in the table. Core 1.2.3 introduced
the first community mod services. Newer entries have individual runtime
requirements. Use `AZ_HAS` before calling them.

The examples assume `static const az_core_v1 *C;` set in `init`, and `MOD_ID` defined as
the mod's id, as in the template.

#### Rows in the Mod Menu

A mod can add rows to the Mod Menu's main list, beside the official ones: a checkbox, a
heading, a button, a row that opens a page, or a choice among a few options. The core draws
them, saves their values and handles the knob, taps and BACK.

**`int register_row(const char *id, const az_row_v1 *row)`**

Adds a row. Call it from `init` only. Every callback, and a `SCREEN` row's screen, must be in
the mod's code.

- Returns a handle (`0` or more), or `-1` with the reason in the log.

**`int row_value(int handle)`**

Returns the row's value. It is one atomic load, safe from any thread, including `on_frame`
and filters.

- A toggle reads `1` only while it and every toggle above it are on.
- A choice reads its index.
- `-1` means a bad handle.

**`int row_set(int handle, int value)`**

Changes one of your own rows' values as if the user had. UI thread only. Refused for
official rows, another mod's rows, and the rows of a mod that is not running.

**`int row_lookup(const char *key)`**

Returns a read-only handle to an official row, by its key (see
[Mod Menu keys](MOD-MENU-KEYS.md)), for `row_value`. `-1` if there is no such row.

`az_row_v1` fields:

- `size`: `sizeof(az_row_v1)`.
- `key`: `a-z`, `0-9` and `-`, 1 to 24 characters, unique within your mod. The value is
  saved in `MODS/azmods.cfg` as `<your id>:<key>`, so it follows the USB, and is kept across
  updates, reinstalls and removal.
- `label`: up to 31 bytes, drawn in the menu's row font.
- `kind`: `AZ_ROW_TOGGLE`, `AZ_ROW_GROUP`, `AZ_ROW_ACTION`, `AZ_ROW_SCREEN` or
  `AZ_ROW_CHOICE`.
- `flags`: `AZ_ROW_DEFAULT_ON`: a toggle starts on.
- `parent`: `NULL` for the main list, or the key of one of the mod's own earlier `GROUP` or
  `TOGGLE` rows: the row is indented under it and grayed while the parent is off.
- `help`: the description shown on the right, or `NULL`.
- `icon`: `NULL`, or a 96 by 96 coverage mask (`AZ_ROW_ICON_N`; one byte a pixel, row by
  row, `0` clear, `255` ink), drawn in the row's text color like the official icons. The core
  copies it, so it may live on the stack.
- `choices`, `n_choices`, `default_choice`: `CHOICE` rows: 2 to 8 labels, and the index used
  until the user picks one.
- `screen`: `SCREEN` rows: the page the row opens, with every callback in the mod's code.
  `NULL` opens the mod's `register_screen` page; with neither, the row is grayed and does
  nothing. BACK returns to the row.
- `available(user)`: `0` grays the row out (say why in `help`). UI thread. May be `NULL`.
- `on_change(value, user)`: runs after a new value is saved. UI thread. May be `NULL`.
- `on_activate(user)`: `ACTION` rows: runs when the row is pressed. UI thread.
- `user`: handed back to every callback.

Limits: 16 rows per mod, 128 for all mods together. Mod rows appear after the official ones,
grouped by mod, in load order and then registration order; the list scrolls. The rows of a
mod that is not running are removed from the menu.

```c
static const az_core_v1 *C;
static int h_flash = -1;

static void flash_changed(int on, void *user)
{
    (void) user;
    C->log(MOD_ID, "flash %s", on ? "on" : "off");
}

static int init(const az_core_v1 *core)
{
    C = core;
    if (!AZ_HAS(C, register_row)) return 1;     /* needs AZ-MODS 1.2.3 */
    const az_row_v1 row = {
        .size = sizeof row, .key = "flash", .label = "Flash on beat",
        .kind = AZ_ROW_TOGGLE, .flags = AZ_ROW_DEFAULT_ON,
        .help = "Blinks the pad LEDs on every beat.", .on_change = flash_changed,
    };
    h_flash = C->register_row(MOD_ID, &row);
    return h_flash < 0;
}
```

`C->row_value(h_flash)` is one atomic load, cheap enough for `on_frame`.

#### Control frames: filters

`frame_filter` shows a mod the frames on the deck's control buses and lets it change or
swallow input before EP147 sees it.

**`int frame_filter(const char *id, unsigned bus_mask, az_frame_fn fn, void *user)`**

Calls `fn(bus, frame, len, user)` for every frame on the buses in `bus_mask`. Call it from
`init` only.

- `bus_mask`: build it with `1u << AZ_BUS_...`.
- Returns `0` when registered.

| Bus | Frame | Your filter may |
|---|---|---|
| `AZ_BUS_ERP_LED` | the pad and mode-button LED frame, as the deck sends it | edit, eat |
| `AZ_BUS_ERP_IN` | buttons, pads and jogs of decks 1 and 2, as the deck reads them | edit, eat |
| `AZ_BUS_MIXER_IN` | the mixer and panel: knobs, faders, the browse knob, the screen buttons | edit, eat |
| `AZ_BUS_MIXER_LED` | the mixer's LED frame | read a copy |
| `AZ_BUS_DECK_IN` | the two deck MCU buses (jog platters) | read a copy |

Rules:

- `fn` runs on the bus thread, after the core's own handling and any filters registered
  before it. The `on_frame` rules apply: microseconds, no blocking, no files, `log` is
  queued, and settings and file services are refused.
- Edit the frame in place and return `AZ_FRAME_OK`, or return `AZ_FRAME_EATEN` to stop the
  chain (an input frame you eat doesn't reach the deck's program). The core recomputes the
  checksum once, after the last filter, so don't compute one yourself.
- Input frames reach you only if they arrived with a valid checksum.
- Add `AZ_FILTER_RAW` to `bus_mask` to see input frames, read-only, before the core
  changes them.
- Each call is timed. A filter that takes longer than 200 µs on 8 calls (in total, not in a
  row) is switched off until EP147 restarts; its frames then pass through untouched, and
  the log says so. A fault in a filter stops EP147 like any crash in the mod's code.
- A filter registered on two buses can be called from two threads at once: keep its state
  per bus, or use atomics.
- Up to 32 filters for all mods together.

```c
static int h_lock = -1;

/* Swallow mixer frames while our "lock" row is on. */
static int mixer_filter(int bus, unsigned char *frame, int len, void *user)
{
    (void) bus; (void) frame; (void) len; (void) user;
    return C->row_value(h_lock) == 1 ? AZ_FRAME_EATEN : AZ_FRAME_OK;
}

/* in init(): */
static int add_filter(void)
{
    return C->frame_filter(MOD_ID, 1u << AZ_BUS_MIXER_IN, mixer_filter, NULL);
}
```

`on_frame` (below) still works but sees only `AZ_BUS_ERP_LED`; new mods should use
`frame_filter`.

#### Panel button commands

`button_press(id, button, hold_ms, &token)` queues a physical panel button through
the core. `button_poll(id, token)` reports delivery. Check `AZ_HAS` for both entries.
The initial supported firmware profile is EP147 2.00 (`ep147-9e9454e357389ece`).

Unlike a frame filter, a command works while the hardware is idle. The core
preserves real control values, supplies the press and its release to the native
input reader, and maintains the frame checksum. `AZ_OK` from `button_press` means
queued; `AZ_OK` from `button_poll` means the release frame was delivered. Verify
the resulting screen or deck status separately: delivery does not establish that
the native UI accepted the action.

- Buttons: `AZ_PANEL_SOURCE`, `BROWSE`, `BACK`, `MENU`, `SEARCH`, `SELECT`,
  `LOAD_1` through `LOAD_4`, `DECK_1` through `DECK_4`, `PLAY_LEFT`, `PLAY_RIGHT`,
  `CUE_LEFT`, and `CUE_RIGHT` (each uses the `AZ_PANEL_` prefix).
- LEFT/RIGHT act on the currently selected logical deck on that physical side.
  Send the corresponding `DECK_n` command first when that selection matters.
- Hold time is 40–3000 milliseconds. The core releases automatically, even when
  the calling mod stops polling. Only one request can be active globally.
- Call from a UI callback or a worker, never an audio or frame callback.
- `AZ_BUSY` means contention, an active command, a physically held target button,
  or a native input baseline that is not ready. `AZ_PENDING` means delivery is in
  progress. `AZ_FAILED` means the queued press timed out. `AZ_STALE` means a
  foreign/replaced token or a replaced input descriptor. An unsupported firmware
  profile returns `AZ_UNSUPPORTED`. The most recent result remains available until
  another command is accepted; tokens belong to the requesting mod and session.

#### Touch and pointer

**`int touch_filter(const char *id, az_touch_fn fn, void *user)`**

Offers each touch on the screen to the mod before EP147 sees it. Call it from `init` only. Up
to 16 for all mods together.

- Returns `0` when registered.

`fn(t, user)` receives one contact (`az_touch`: `slot`, `x`, `y` in screen pixels, `down`)
and returns `AZ_TOUCH_TAKE` or `AZ_TOUCH_PASS`.

- The answer given when a finger comes down holds until it lifts: once a filter takes a
  touch, every report until the lift goes to it, and EP147 doesn't see half a touch.
- Only the first contact (slot 0) goes to touch filters, offered to each in the order the
  mods loaded until one takes it.
- A taken touch stays yours, blanked for the deck, until it lifts, even if your filter is
  switched off.
- `fn` runs on the bus thread and is timed like a frame filter.

```c
/* Take touches in the top-left corner, leave the rest to the deck. */
static int corner(const az_touch *t, void *user)
{
    (void) user;
    return (t->x < 100 && t->y < 100) ? AZ_TOUCH_TAKE : AZ_TOUCH_PASS;
}
```

**`int pointer_inject(int x, int y, int button, int down)`**

Sends real pointer input to the X server, for another program's window you show with
`xwin_show`.

- `button`: `0` move only, `1` left, `2` middle, `3` right.
- `down`: `1` press, `0` release.
- Returns `0` when queued, `-1` when refused (no X test extension, or the queue is full).
- The core bundles the XTEST client library; stock decks do not need a separately
  installed `libXtst.so`. The X server must provide the XTEST extension.

**`void pointer_cursor(int visible)`**

Shows or hides the X pointer.

#### What is on screen, and surfaces

A surface is an overlay: an opaque rectangle a mod paints over EP147's screen, shown only on
the views it names and only while the mod is loaded. The core owns the display connection,
the stacking and the repaint timing, and fills the surface with `AZ_COL_BG` before each
`on_paint`.

All of these except `view` are called on the UI thread (`surface_create` from `init`), and
`on_paint` and `on_input` also run there.

**`int view(void)`**

Returns the deck program's current screen: `AZ_VIEW_SOURCE`, `AZ_VIEW_BROWSE` (including
Tag List and playlists), `AZ_VIEW_SEARCH`, `AZ_VIEW_DECK`, `AZ_VIEW_MENU` or
`AZ_VIEW_OTHER`. One atomic load, any thread.

**`az_surface *surface_create(const char *id, const az_surface_v1 *s)`**

Creates a surface. Call it from `init` only; the descriptor needs `size`, a layer, `on_paint`
and at least one view.

- Returns `NULL` when refused (4 per mod, 16 in all).

**`void surface_place(az_surface *s, az_rect r)`**

Sets its position and size, in screen pixels, clamped onto the screen.

**`void surface_show(az_surface *s, int on)`**

Shows or hides it (it still appears only on the views in its mask).

**`void surface_redraw(az_surface *s)`**

Asks for a repaint.

**`int surface_focus(az_surface *s, int on)`**

Gives your surface the browse knob, its click and BACK; the deck's own list holds still
meanwhile.

- Returns `1` when granted, `0` when refused (the Mod Menu is open, or another surface has
  focus).

`az_surface_v1` fields:

- `size`.
- `layer`: `AZ_LAYER_OVER_EP147`, above the deck's screen and below the Mod Menu, or
  `AZ_LAYER_TOP`, above the Mod Menu.
- `views`: a mask of `AZ_VIEW_BIT(...)`. `AZ_VIEW_TWO_DECKS` (core 1.2.6) limits a surface to the two-deck waveform layout. Use it in place of `AZ_VIEW_BIT(AZ_VIEW_DECK)` for a surface with two-deck geometry. `view()` reports `AZ_VIEW_DECK` for either deck layout.
- `on_paint(d, area, user)`: draws with the drawing services only, inside `area`.
- `on_input(ev, user)`: gets taps inside the surface and, while it has focus, the knob, its
  click and BACK. Return `1` if handled; returning `0` for `AZ_EV_BACK` gives the knob back to
  the deck.
- `user`.

A press on a surface delivers `AZ_EV_DOWN` then `AZ_EV_TAP`, its release delivers
`AZ_EV_UP`, and a press held for 600 ms delivers `AZ_EV_LONG`, each with `x`, `y` in screen
pixels.

```c
static az_surface *badge;

static void badge_paint(az_draw *d, az_rect area, void *user)
{
    (void) user;
    C->fill_rect(d, area.x, area.y, area.w, area.h, C->color(AZ_COL_HI));
    C->draw_text(d, area.x + 8, area.y + 4, "LIVE", 24, C->color(AZ_COL_HI_TEXT));
}

static const az_surface_v1 BADGE = {
    .size = sizeof(az_surface_v1), .layer = AZ_LAYER_OVER_EP147,
    .views = AZ_VIEW_BIT(AZ_VIEW_DECK), .on_paint = badge_paint,
};

/* in init(): */
static int add_badge(void)
{
    badge = C->surface_create(MOD_ID, &BADGE);
    if (!badge) return 1;
    C->surface_place(badge, (az_rect) { 1180, 8, 90, 44 });
    C->surface_show(badge, 1);
    return 0;
}
```

#### Other programs' windows

These services are for a program the mod started with `launch` that opens its own X window.
Up to 8 windows can be shown at once. `touch_filter` and `pointer_inject` pass the user's
touches to them.

**`int xwin_find(const char *id, int pid, const char *title_prefix, int min_w, int min_h, unsigned long *xid)`**

Looks for a top-level window of a program the mod launched (`pid`) whose title starts with
`title_prefix` and that is at least `min_w` by `min_h`.

- Returns `0` when found, with `*xid` set.

**`int xwin_show(const char *id, unsigned long xid, az_rect r, int on)`**

Shows a window of a program the mod launched (refused for any other window) at `r`, above
EP147's screen and below `AZ_LAYER_TOP` surfaces, or hides it. A width or height of `0` keeps
the window's own size and only moves it. The core absorbs the window's X errors.

- Returns `0` when done.

**`int xwin_geometry(const char *id, unsigned long xid, az_rect *out)`**

Gets the window's current position and size.

- Returns `0` when done.

#### Images and lines

Like the other drawing services, call these only from `on_draw` or `on_paint`.

**`int draw_image(az_draw *d, int x, int y, const unsigned char *rgba, int w, int h)`**

Blends an RGBA image (premultiplied alpha, `w * h * 4` bytes) at `x`, `y`, clipped to your
area.

- Returns `0` when drawn, `-1` when refused (`NULL`, or not called from `on_draw` or
  `on_paint`).

**`void draw_line(az_draw *d, int x0, int y0, int x1, int y1, int width, uint32_t rgb)`**

Draws a line `width` pixels thick, 1 to 32 (other values are clamped), clipped to your area.

#### Deck state and events

**`int deck_info(int deck, az_deck_info *out)`**

Fills a snapshot of one deck, as far as `out->size` (set it first) reaches. Any thread,
doesn't block.

- Returns `0` when filled (fields the core cannot read are left unknown), `-1` for no such
  deck or a `size` too small.

| `az_deck_info` field | |
|---|---|
| `loaded`, `has_stems`, `stems_on` | `1` / `0`, `-1` unknown |
| `playing` | `1` if the playhead moved forward in the last 250 ms, `-1` until known |
| `pad_mode` | `0` HOT CUE, `1` BEAT LOOP, `2` SLIP LOOP, `3` BEAT JUMP, `-1` unknown; this core reports only BEAT LOOP and SLIP LOOP |
| `content_id` | the rekordbox track id, `0` unknown |
| `bpm` | as `deck_bpm` |
| `pos_s` | the playhead in seconds, `-1` unknown |
| `len_s` | the track length, `-1` unknown; this core always reports `-1` |
| `title`, `artist` | empty when unknown |
| `key` | empty when unknown; this core always leaves it empty |

Each field is read atomically, but the snapshot is not taken at one instant: during a track
load, one call can show the new title beside the old BPM.

**`int deck_grid(int deck, double *beat_phase, double *bar_phase)`**

Gets the playhead's position within the current beat, `0` to `1`. Any thread.

- `*bar_phase` is `-1` today: the deck's beat grid has no bar position.
- Returns `0` when done, `-1` for no grid.

**`int on_deck_event(const char *id, void (*fn)(int deck, int what, void *user), void *user)`**

Calls `fn` on the UI thread when a deck loads (`AZ_DECK_LOADED`), ejects (`AZ_DECK_EJECTED`),
plays (`AZ_DECK_PLAY`) or stops (`AZ_DECK_STOP`). Call it from `init`. Up to 4 per mod.
Subscriptions from a failed `init` are never called and do not consume capacity
needed by a later mod. The current initialization's subscriptions remain reserved
until its result is known.
With the experimental native-live observer enabled, `AZ_DECK_CUES_CHANGED` reports
native cue-set changes on that deck. Several changes may share one UI callback.
This is an invalidation notification, including native load/reset updates; it does
not identify a main/hot/memory cue, confirm a save, or associate the deck with a USB track.

```c
static void on_deck(int deck, int what, void *user)
{
    (void) user;
    if (what != AZ_DECK_LOADED) return;
    az_deck_info di = { .size = sizeof di };
    if (C->deck_info(deck, &di) == 0 && di.title[0])
        C->log(MOD_ID, "deck %d: %s (%.1f BPM)", deck + 1, di.title, di.bpm);
}
```

#### Feedback and threads

"The UI thread" is the core's overlay thread that runs `tick`, your pages, surfaces and row
callbacks. EP147's JUCE message thread is a separate thread. `post_ui` targets the overlay
thread too; it does not make direct access to native firmware UI objects safe. Use the
public SDK service for the operation you need.

**`void banner(const char *id, const char *text, int ms)`**

Shows `text` (up to 111 bytes) in EP147's own caution box for `ms` milliseconds (`0` or
less: the stock time). Any thread; queued (at most 64 waiting; a full queue drops it and
logs).

**`int confirm(const char *id, const char *title, const char *text, const char *yes, void (*fn)(int yes, void *user), void *user)`**

Asks a yes or no question in a dialog over whatever is on screen. Cancel is focused first and
BACK means no. `fn` (in the mod's code) runs once, on the UI thread, with the answer.

- `title`: default "Are you sure?".
- `text`: up to four wrapped lines.
- `yes`: the label of the other button besides Cancel (default "OK").
- Returns `0` when taken (shown at the next tick), `-1` when refused (another question is
  open; `fn` is not called).

**`void post_ui(const char *id, void (*fn)(void *user), void *user)`**

Runs `fn` on the UI thread soon. `fn` must be in the mod's library. Queued (at most 64
waiting; a full queue drops it and logs); up to 16 run per tick.

It is meant for the mod's own threads. From `on_frame` or a filter, set an atomic flag and act
on it in `tick`.

**`int thread_start(const char *id, const char *name, void *(*fn)(void *), void *arg)`**

Starts a detached, normal-priority (`SCHED_OTHER`) thread with an alternate signal stack,
named `name` (15 characters shown) in the crash log. Up to 4 running per mod. Refused from
`on_frame` and filters.

- Returns `0` when started.

The core cannot stop a thread: it ends when `fn` returns, and its state reaches `on_frame` and
filters only through atomics.

```c
static int result;          /* written by the worker, read on the UI thread */

static void show_result(void *user)
{
    (void) user;
    C->banner(MOD_ID, result ? "Scan finished" : "Scan failed", 2000);
}

static void *worker(void *arg)
{
    (void) arg;
    result = 1;             /* slow work here: files, the network, the library */
    C->post_ui(MOD_ID, show_result, NULL);
    return NULL;
}

/* in init(): */
static int start_worker(void)
{
    return C->thread_start(MOD_ID, "scan", worker, NULL);
}
```

#### Other programs

A whole program (an emulator, a game, a helper with its own window) runs beside EP147, not
inside it. Call these from `init`, the UI thread or one of the mod's own threads, not from
`on_frame` or a filter.

**`int launch(const char *id, const char *path, const char *const argv[], const az_launch_opts *opts)`**

Starts the executable at `path`, which must resolve to a file inside the mod's `assets_dir`
or `data_dir`. Up to 32 programs run at once across all mods.

- `argv`: `NULL`-terminated, up to 32 entries, not including the program's own name.
- `opts`: see the table below, or `NULL` for defaults.
- Returns the program's pid, or `-1` (refused, with the reason in the log).

The program starts through `systemd-run --scope` without the mods' preload, in its own
cgroup outside EP147's, with normal (not real-time) scheduling.

| `az_launch_opts` (`NULL` for defaults) | |
|---|---|
| `size` | `sizeof(az_launch_opts)` |
| `nice` | `0` to `19` (clamped) |
| `cpu_mask` | bit `n` allows core `n`; `0` = any |
| `mem_mb` | memory limit; `0` = none |
| `log_path` | a plain file inside the mod's `data_dir` (a link, `.` or `..` is refused): the program's stdout and stderr, capped at 1 MB and rotated once to `<log>.1`; `NULL` discards them |

**`int launch_alive(const char *id, int pid)`**

Returns `1` while a program the mod launched is still running.

**`int launch_stop(const char *id, int pid)`**

Stops a program the mod launched: `SIGTERM`, then `SIGKILL` after 2 seconds.

- Returns `0` when signaled.

**`int handoff(const char *id, const char *path, const char *const argv[])`**

Hands the screen and controls to a program in EP147's place and starts EP147 again when it
exits. `argv` follows the same rules as for `launch`.

- Returns `0` once the core's confirm dialog is up (the user chooses **Start** or Cancel),
  `-1` if refused (another handoff, or another question, is open). After a yes it is still
  refused if a deck is playing.
- Holding BACK for 3 seconds ends the program (`SIGTERM`, then `SIGKILL` 2 seconds later) and
  returns to the deck, whatever the program does; the dialog tells the user.
- If EP147 does not come back up, the core tries once more, then restarts the deck.

**`void reload(const char *id)`**

The Mod Menu's Reload. Refused while any track is loaded.

```c
static int start_helper(void)
{
    const char *dir = C->assets_dir(MOD_ID);
    if (!dir) return -1;
    char path[512];
    snprintf(path, sizeof path, "%s/helper", dir);
    const char *const argv[] = { "--quiet", NULL };
    const az_launch_opts opts = { .size = sizeof opts, .nice = 10 };
    return C->launch(MOD_ID, path, argv, &opts);
}
```

#### The library on a USB

These two functions enumerate the rekordbox OneLibrary export
(`PIONEER/rekordbox/exportLibrary.db`). Call them from a mod worker started with
`thread_start`. The core also exposes these reads on `az_library_v1`. Use
the [playlist edit functions](#playlist-and-folder-edits) to change a playlist or folder.

**`int lib_playlists(const char *id, int stick, int (*fn)(int pl_id, int parent, const char *name, int folder, void *user), void *user)`**

Calls `fn` for each playlist and folder, grouped by parent folder and in the DJ's order
within each.

- `parent`: the `pl_id` of the folder holding it; an entry whose `parent` is no `pl_id`
  reported in the same call is at the top level.
- `folder`: `1` for a folder.

**`int lib_tracks(const char *id, int stick, int playlist_id, int (*fn)(const az_track *t, void *user), void *user)`**

Calls `fn` for each track of a playlist, in the DJ's order.

- `playlist_id`: `0` lists every track.
- The strings in `az_track` are valid only during the callback, and each holds at most 191
  bytes.

| `az_track` field | |
|---|---|
| `size` | `sizeof(az_track)` in the core |
| `id` | the rekordbox content id |
| `title`, `artist`, `album`, `key` | from the library; empty when it has none |
| `path` | the audio file's absolute path on the deck (the USB's mount point and the library's path) |
| `bpm` | the library's tempo (`bpmx100 / 100`) |
| `len_s` | the track length in seconds, from the library |

For both functions, `stick` is 0 for USB 1 or 1 for USB 2. The core copies the rows
and closes its read-only connection before calling `fn` on your worker, inside
the original call. Return nonzero from `fn` to stop enumeration.

| Return | Meaning |
| --- | --- |
| `0` | Done |
| `1` | The list was capped at 20,000 entries |
| `-1` | The read was refused, the USB library was unavailable or the database kept changing. See the mod log. |

```c
static int count_one(const az_track *t, void *user)
{
    (void)t;
    ++*(int *)user;
    return 0;
}

static int count_tracks(int stick, int playlist_id)
{
    int count = 0;
    int status = C->lib_tracks(MOD_ID, stick, playlist_id, count_one, &count);
    return status < 0 ? -1 : count;
}
```

##### Plan Set on a USB playlist

Check `AZ_HAS(core, on_plan_set)` and `AZ_HAS(core, plan_set_resolve)`.
Register a handler with `on_plan_set` in `init()`. The core shows **PLAN SET** in
the native **MENU** for a highlighted USB playlist or its track list. The core
invokes the handler on the overlay thread after closing the menu.

Copy the target record inside the callback. Use `plan_set_resolve` from a
worker to qualify the copied target. Read `playlist_order` for the returned USB
port and target playlist ID. Check that the order's `source_generation` and
`library_id` match the resolved source. Treat the target mount as opaque.
The handler can show a surface limited to `AZ_VIEW_BROWSE` and return to the
playlist by releasing focus and hiding the surface.

##### Ordered USB playlist edits

Discover `library_service(AZ_LIBRARY_ABI)` and check each optional member with
`AZ_LIB_HAS`. Run `playlist_order` and `playlist_children` on a mod worker.
Set the output record's `size` and `version = AZ_DATA_VERSION`. The same
initialization applies to each edit request and status result below.

`playlist_order` takes the USB port, playlist ID, zero-based offset, output row
array and capacity (0 to `AZ_PLAYLIST_PAGE_LIMIT`, 128). It returns the
`total` row count and `returned` row count. Up to 20,000 entries can be read.
Each track occurrence has its own `entry_id` and a one-based `position`. Before
combining pages, check that `source_generation`, `library_id` and the whole-order
`revision` match. Discard the collected pages and read again if they differ.

Use `playlist_move` on a worker to move one occurrence. Set the request's
`source_generation`, `library_id` and `revision` from the order, and its
`entry_id` from the selected row. Supply the row's current position in `from`
and its one-based final position in `to`. Use `playlist_move_status` to read
the outcome.

For example, this worker helper moves an occurrence already selected from
the displayed order. Its caller stores the receipt on `AZ_PENDING`.

```c
static int move_entry(const az_library_v1 *library, uint32_t stick, uint32_t playlist_id,
                      const az_playlist_order_v1 *order, const az_playlist_entry_v1 *entry,
                      uint32_t final_position, uint64_t *receipt)
{
    if (!AZ_LIB_HAS(library, playlist_move) || !AZ_LIB_HAS(library, playlist_move_status))
        return AZ_UNSUPPORTED;

    const az_playlist_move_v1 request = {
        .size = sizeof request,
        .version = AZ_DATA_VERSION,
        .stick = stick,
        .playlist_id = playlist_id,
        .from = entry->position,
        .to = final_position,
        .source_generation = order->source_generation,
        .library_id = order->library_id,
        .revision = order->revision,
        .entry_id = entry->entry_id,
    };
    return library->playlist_move(MOD_ID, &request, receipt);
}
```

The move, ordered copy and general edit APIs share one queue. Enable **Playlist
Editing** before submitting. A submission that returns `AZ_PENDING` supplies
an owner-scoped receipt. `AZ_BUSY` means another edit is in flight. Poll the
matching status function with a correctly initialized result. `AZ_PENDING`
means the result is still in flight. `AZ_OK` means the result is ready.
Check the copied `status` and `outcome` fields for the OneLibrary result and
`device_library` for Device Library sync. A later accepted edit replaces the
retained result, and querying an obsolete or foreign receipt returns `AZ_STALE`.
Read back the library before retrying after an uncertain result or a lost
receipt.

##### Ordered copy into a playlist folder

Check `AZ_LIB_HAS` for `playlist_copy` and `playlist_copy_status`. From a worker, submit an
`az_playlist_copy_v1` with the source identities and revision from `playlist_order`, the destination
folder ID, parent ID and name from `lib_playlists`, and a complete permutation of one-based source
positions. Use `0` for a folder whose parent is the USB root. The source and folder are on the same
USB. The core copies the request on submission. Repeated tracks carry over as separate entries.

`playlist_copy_status` reports `AZ_PLAYLIST_CREATED` in `outcome` and returns
the new playlist ID and name when the write succeeds. The core creates
`<source> (Set)` and adds a number if the name is taken. Read the destination
folder before retrying an uncertain save.

##### Playlist and folder edits

Check `AZ_LIB_HAS` for `playlist_children`, `playlist_edit` and `playlist_edit_status`.
Call `playlist_children` on a worker with the same paging parameters as `playlist_order`
to get immediate children in USB order. Pass parent ID `0` for the USB root.
The returned revision includes the parent and the entire child order. Pass the
source generation, library ID and revision into `az_playlist_edit_v1`.
Set `stick` and `kind` and leave unused fields zero. Set `name` to a nonempty
NUL-terminated name when the operation takes one. For `REORDER`, the core
copies `positions` before returning `AZ_PENDING`.

| `AZ_PLAYLIST_EDIT_` operation | Source snapshot | Other request fields |
| --- | --- | --- |
| `NEW_PLAYLIST`, `NEW_FOLDER` | `playlist_children` for the parent | `parent_id`, `name` |
| `RENAME` | `playlist_children` for the current parent | `parent_id`, `playlist_id`, `name` |
| `DELETE` | `playlist_children` for the current parent | `parent_id`, `playlist_id`. Set `AZ_PLAYLIST_EDIT_RECURSIVE` to delete a folder and all its playlists and subfolders. Audio files stay on the USB. |
| `MOVE_NODE` | `playlist_children` for the current parent | `parent_id`, `playlist_id`, one-based final `position` |
| `REPARENT` | `playlist_children` for the current parent | `parent_id`, `playlist_id`, destination fields for a folder or root on the same USB |
| `COPY` | `playlist_children` for the current parent | `parent_id`, `playlist_id`, destination fields for a folder or root on either USB |
| `ADD_TRACK` | `playlist_order` | `playlist_id`, `track_id` on the same USB. Appends one occurrence. |
| `REMOVE_TRACK` | `playlist_order` | `playlist_id`, `entry_id` and its one-based `position` |
| `REORDER` | `playlist_order` | `playlist_id`, `count`, `positions` containing a full permutation of one-based source positions. The core saves the order in one transaction. |
| `UNDO` | `playlist_children` for the USB root | Uses the latest on-deck undo entry when it belongs to this USB and its recorded rows still match. |

For `REPARENT` and `COPY`, get `destination_generation`, `destination_library_id` and
`destination_revision` from `playlist_children` for `destination_stick` and `destination_folder`.
Poll the receipt with `playlist_edit_status` and refresh the source snapshots
before another edit. `AZ_PLAYLIST_EDIT_APPLIED` means the OneLibrary edit
committed. For a create or copy, `playlist_id` is the new item's ID. Cross-USB
copies transfer files and library rows on the existing copy worker and have no
undo entry. The core guide covers [library editing and cross-USB transfer limits](https://github.com/paixaop/xdj-az-mods/blob/main/docs/LIBRARY-EDITING.md).

##### Library spool

The library spool lets a mod's helper program add to a USB's library while it is mounted.
Call `lib_spool_kick(id, stick)` to ask the core to apply the spool. It returns `0` when
the request is accepted.

- Write `<stick>/PIONEER/azspool/<name>.sql.tmp`, then rename it to `<name>.sql`.
- Each line is one `INSERT [OR IGNORE] INTO` or `UPDATE` statement on the library tables
  (`content`, `artist`, `album`, `genre`, `key`, `image`, `playlist`, `playlist_content`,
  `label`); blank lines and `--` lines are skipped.
- The core applies a file as one transaction on the deck program's own connection, and the
  lists on screen re-read it.
- A file with any other statement is renamed `.rejected`; one that fails is rolled back and
  renamed `.failed`; an applied one is deleted.

By itself, the core applies spools only for its own copies. `lib_spool_kick` asks it to
apply what is on the USBs now. Because the core then applies every USB's spool, the kick is
refused (with the reason in your log) while a deck plays a track from that USB, from any USB
with a spool waiting, or from a USB it cannot place. Call it from your own thread: it watches
the decks for 250 ms.

#### Source browser

`source_service(AZ_SOURCE_ABI)` exposes mods in the native **SOURCE** list.
Check the getter with `AZ_HAS` and each operation with `AZ_SOURCE_HAS`.
The current implementation supports firmware 2.00. A `NULL` return means
the service is unavailable. A returned table can expose the browser members
while omitting the provider members.

##### Catalog provider

Call `register_provider(id, &provider)` once from `init()`. Set
`az_source_provider_v1.size`, a UTF-8 name of 1 to 31 bytes, a storage mode
and all four callbacks. The core copies the descriptor, name and optional
PNG icon (up to 128 × 128 and 16 KiB). Keep `user` valid for the
registration. The firmware renders the source catalog, playlists and search
results and routes selected track loads through the core.

| Callback | What to return |
| --- | --- |
| `list_playlists` | A page of playlists in the catalog |
| `playlist_tracks` | A page of tracks for the given opaque playlist ID |
| `search` | A page of matching tracks for the given query |
| `prepare_track` | The absolute path of a complete, seekable audio file with its audio extension, written directly inside the supplied empty staging directory |

Use stable, nonempty IDs scoped to the provider and NUL-terminated UTF-8
strings. Page callbacks receive a zero-based offset and a capacity from 1 to
`AZ_SOURCE_PAGE_MAX`. Fill up to that many rows. Set `count` to the number
written and `has_more` to 1 if the list continues. Return `AZ_OK` with
both fields zero for an empty page. Return a negative `AZ_*` status on failure.

Callbacks run serially per provider on a core worker and can do network and
file I/O. Callback arguments and output buffers are borrowed through return.
The core owns the staging directory and its contents after `prepare_track`
returns. The core can discard a result after the user changes views or
replaces a load.

Select `AZ_SOURCE_STREAMING` for cached playback or `AZ_SOURCE_IMPORT` to
publish audio and analysis in an export library. Call `set_storage_mode` on
the overlay thread to change the mode for later loads. Unavailable modes
return `AZ_UNSUPPORTED`.

##### Custom source views

Call `register_browser(id, &browser)` once from `init()` with a sized
`az_source_browser_v1`. The core copies the name and optional transparent
PNG, adds the source to **SOURCE** and owns the selection. A mod registers
one source. A second browser or provider registration returns `AZ_BUSY`.

The core delivers `on_view` on the overlay thread. Show the appropriate
surface for `AZ_SOURCE_VIEW_BROWSE` or `AZ_SOURCE_VIEW_SEARCH`. Hide it and
release focus for `AZ_SOURCE_VIEW_HIDDEN`. Supply `on_query` to opt into
native Browse and Search navigation. Check `show_view` with `AZ_SOURCE_HAS`
when using it. `on_query` receives borrowed UTF-8 text of at most 127 bytes
on the overlay thread. Call `show_view` on the overlay thread while the
source is selected. `AZ_SOURCE_VIEW_HIDDEN` requests the **SOURCE** screen.
Keep your surface within the owned area and use a worker for file or network I/O.

#### Native text entry

Check `AZ_HAS(core, text_entry)`, then call `text_entry(id, &entry)` from the active mod screen
or focused surface on the overlay thread. Set `entry.size` to `sizeof entry`,
provide a title, and set `max_bytes` to a UTF-8 byte limit from 1 to
`AZ_TEXT_ENTRY_MAX_BYTES` (255), excluding the NUL. Supply `on_result` and
optional strings to prefill the field, label the action and show a hint.
`AZ_OK` queues a prompt and copies those strings. `AZ_BUSY` means another
prompt is open or in flight. `AZ_UNSUPPORTED` means the keyboard is
unavailable. A refused request gives no callback.

On submit, `on_result(AZ_OK, text, user)` receives the value. Return a validation message to
keep editing or `NULL` to accept. The callback runs on the overlay thread. Copy the text if it
will be used after the callback. BACK, Cancel, and leaving the requesting view report
`AZ_CANCELLED`. Failure to open an accepted prompt reports `AZ_FAILED`. In either case the
callback receives `NULL` text and its return value is ignored. The core drops callbacks when
the mod stops.

#### Audio taps

**`int audio_tap(const char *id, int source, int frames, void (*fn)(const float *lr, int frames, void *user), void *user)`**

Calls `fn` (in the mod's code) with one deck's audio, in interleaved stereo float blocks of
`frames` frames (64 to 8192). Refused from inside a tap callback.

- `source`: `AZ_TAP_DECK(n)`, `n` `0` to `3`.
- Returns `0` when tapping.

Each tap carries one deck's output as the deck's program renders it, before the mixer.
The XDJ-AZ mixes in hardware (channel faders, EQ, the crossfader and the master level),
so no software on the deck sees the master mix, and there is no master tap.

`fn` runs on the core's tap thread (normal priority), not on the audio thread; the tap
thread collects blocks every 10 ms. A slow `fn` loses blocks (counted in the log, at most one
line every 10 seconds) but doesn't delay the audio. Up to 4 taps per mod, 16 in all.

Filters, touch filters, deck-event listeners and taps stay registered until the deck's
program restarts, and a thread runs until it returns. None of them can be removed; instead,
each has a way to go idle (a flag that `tick` or a setting clears).

```c
static _Atomic float level[4];

static void meter(const float *lr, int frames, void *user)
{
    int deck = (int) (intptr_t) user;
    float peak = 0;
    for (int i = 0; i < frames * 2; i++) {
        float v = lr[i] < 0 ? -lr[i] : lr[i];
        if (v > peak) peak = v;
    }
    level[deck] = peak;
}

static int tap_all(void)
{
    for (int d = 0; d < 4; d++)
        if (C->audio_tap(MOD_ID, AZ_TAP_DECK(d), 1024, meter, (void *) (intptr_t) d) != 0)
            return 1;
    return 0;
}
```

#### Virtual method hooks

**`int claim_vslot(const char *id, uintptr_t slot, void *fn, void **orig)`**

Like `claim_hook`, for one virtual method. `fn` must be in the mod.

- `slot`: the address of the vtable entry, which must be aligned, inside EP147's data and
  still hold a function in EP147's code.
- Returns `0` when claimed.

Only for mods whose `azmod.json` has `"hooks": true` and exact firmware tags. The `claim_hook`
rules apply: one owner per slot, call from `init`, claim last
([Hooks and firmware tags](05-hooks-and-firmware.md#claim_vslot-one-virtual-method)).

## Your page: `az_screen_v1`

```c
static const az_screen_v1 SCREEN = {
    .size = sizeof(az_screen_v1),
    .on_draw = on_draw, .on_input = on_input, .on_enter = on_enter, .user = NULL,
};
```

- `size`: `sizeof(az_screen_v1)`.
- `on_draw(d, area, user)`: paints the page inside `area`, with the drawing services only.
  Required.
- `on_input(ev, user)`: an input event while the page is active. Return `1` if handled, `0` to
  let the core decide. Returning `0` for `AZ_EV_BACK` lets the core go back.
- `on_enter(user)`: the page has become active (reset its highlight, for example). May be
  `NULL`.
- `user`: handed back to every callback.
- `flags` (core 1.2.8): `0` for controls on the standard mod page;
  `AZ_SCREEN_DEDICATED` for a separate editor opened by **Settings**. The editor gets
  the full area below the core's header, without the installed list or mod details.
  A `SCREEN` menu row opens that editor directly. BACK first goes to `on_input`, then
  returns to the page or menu row that opened it when the callback returns `0`.
  Set `min_core` to `1.2.8` when using this flag. The core treats older descriptors
  whose `size` does not include `flags` as `0`.

Lay out controls using the supplied `area`; its origin is in device pixels and its
dimensions can vary. `on_enter` runs when the editor opens, not when its mod is merely
highlighted in Installed. The core retains the list selection and scroll on return.

Events (`az_event`):

| `kind` | Meaning | Fields |
|---|---|---|
| `AZ_EV_KNOB` | the browse knob turned | `dir` = `-1` or `+1` |
| `AZ_EV_CLICK` | the browse knob pressed | |
| `AZ_EV_TAP` | a tap inside the page's `area` (or on a surface) | `x`, `y` in device pixels |
| `AZ_EV_BACK` | the BACK button | |
| `AZ_EV_DOWN`, `AZ_EV_UP`, `AZ_EV_LONG` | a press, its release, a long press (surfaces only) | `x`, `y` in screen pixels |

## Control frames: `on_frame`

```c
int on_frame(int bus, unsigned char *frame, int len);
```

The core calls every loaded mod's `on_frame`, in load order, for each `AZ_BUS_ERP_LED`
frame (the frame that sets the pad and mode-button LEDs), right before the deck sends it and
after the core's own changes. [`frame_filter`](#control-frames-filters) sees every bus, including
this one. `len` is the number of bytes that may be read and changed (the checksummed part of
the frame, 120 bytes); nothing past it is touched.

- To only read a frame, return `AZ_FRAME_OK`.
- To change it, edit it in place and return `AZ_FRAME_OK`. The core recomputes the
  frame's checksum once, after the last mod. Don't compute a checksum yourself.
- To stop later mods from seeing it, return `AZ_FRAME_EATEN`; the core stops passing it to
  the next mods. For `AZ_BUS_ERP_LED` the frame is still sent to the LEDs (with any changes
  made so far): an LED frame isn't dropped.

`on_frame` runs on the deck's I/O path, at real-time priority, many times a second.
Keep it to microseconds, with no services except a rare `log` (queued) and no locks.

## Versioning and `AZ_HAS`

`az_core_v1` only grows at the end within an ABI. A mod can run on another core
with the same ABI and a smaller table. Check for each optional function before calling it:

```c
char buf[96];
int n = 0;
if (AZ_HAS(C, deck_title))
    n = C->deck_title(0, buf, sizeof buf);    /* deck 1 */
```

`AZ_HAS(core, field)` is true when the running core's table is large enough to
contain `field` and the entry is not `NULL`. A mod that cannot work without a service checks
it in `init` and returns non-zero with a log line naming it.

A binary-incompatible change increments `AZ_MOD_ABI`. The mod descriptor and
the package manifest's `api` must match the target core's ABI. Rebuild ABI 1
mods with this SDK before using them with an ABI 2 core.

## Track data and native services

Check the getter with `AZ_HAS`. Pass the ABI constant for that service. A
`NULL` return means the service is unavailable for that ABI or firmware.
Check each function with its member guard before calling it. For example, to
require stored track requests and releases during initialization:

```c
if (!AZ_HAS(core, library_service))
    return 1;
const az_library_v1 *library = core->library_service(AZ_LIBRARY_ABI);
if (!AZ_LIB_HAS(library, track_request) || !AZ_LIB_HAS(library, track_release))
    return 1;
```

Check the capabilities and availability of the actual source or loaded deck
before acting. A function pointer can be present when the current source
cannot supply a field or run an operation.

| Getter | Member guard | Client guide |
| --- | --- | --- |
| `library_service(AZ_LIBRARY_ABI)` | `AZ_LIB_HAS` | [Stored track data and timing](13-track-data.md), [playlist reads and edits](#the-library-on-a-usb) |
| `observation_service(AZ_OBSERVATION_ABI)` | `AZ_OBSERVATION_HAS` | [Live reads and command targets](13-track-data.md#observations-events-and-commands), [deck status subscriptions](17-deck-status.md) |
| `command_service(AZ_COMMANDS_ABI)` | `AZ_COMMANDS_HAS` | [Command submission, acknowledgement and cleanup](13-track-data.md#asynchronous-command-ownership) |
| `analysis_service(AZ_ANALYSIS_ABI)` | `AZ_ANALYSIS_HAS` | [Analysis requests, completion and result buffers](18-track-analysis.md), [analysis client](https://github.com/paixaop/az-mods-sdk/tree/main/examples/analysis-client) |
| `beatport_login_service(AZ_BEATPORT_LOGIN_ABI)` | `AZ_BEATPORT_LOGIN_HAS` | [Beatport login service](#beatport-login-service) |
| `source_service(AZ_SOURCE_ABI)` | `AZ_SOURCE_HAS` | [Native source browser and catalog providers](#source-browser) |

## Public helpers

Include [`azmod-data-helpers.h`](https://github.com/paixaop/az-mods-sdk/blob/main/include/azmod-data-helpers.h)
for the inline record readers. The readers return 1 on success and leave
their outputs untouched on failure. They do not call the core.

| Helper | When to use it |
| --- | --- |
| `az_data_covers` | Check that a record's size covers the field you need before reading an appended member. Check the record's version separately. |
| `az_read_native_load_target` | Read a verified native load generation from a copied deck snapshot. Pass the expected deck and current monotonic nanoseconds. Use `command_target` when you need the cue revision and capabilities from the same load. |
| `az_read_loop_engaged`, `az_read_loop_bounds` | Read working loop state from a copied deck snapshot. Pass the expected deck and current monotonic nanoseconds. |
| `az_read_event_loop`, `az_read_event_loop_engaged`, `az_read_event_loop_point` | Read the loop topic or its validated fields during a deck-status callback. The topic pointer is borrowed. Use the field readers or inspect field receipts before using individual values. |
| `az_read_phrase_transition` | Copy a confirmed departure and arrival during a deck-status CHANGE callback. Set the output record's `size` first. |
| `az_command_result_matches` | Check a reply's size, version, request ID and outcome range before interpreting it. [Asynchronous commands](13-track-data.md#asynchronous-command-ownership) require additional checks before acknowledgement and cleanup. |

Use [`compare_timestamps()`](13-track-data.md#timing-precision-and-invalid-clocks)
from [`azmod-timestamps.h`](https://github.com/paixaop/az-mods-sdk/blob/main/include/azmod-timestamps.h)
to compare timestamps in the same clock and units.

## Beatport login service

Core 1.2.8 adds `beatport_login_service(AZ_BEATPORT_LOGIN_ABI)`. Check the getter with
`AZ_HAS`, then each entry with `AZ_BEATPORT_LOGIN_HAS`. An unsupported ABI or firmware
returns `NULL`; the initial firmware implementation supports EP147 2.00
(`ep147-9e9454e357389ece`). Mods use `"hooks": false` and can declare `"firmware": ["any"]`
while refusing initialization when this optional service is unavailable.

The service owns the native login screen interaction and credential storage. It captures
the fields on a manual **LOG IN** press in the login state, fills an empty login screen
from saved credentials, and submits only while the fields still match and the button
still offers **LOG IN**. The core performs native UI calls on EP147's message thread and
file operations on a worker. A mod receives no native pointers or password.

All entries are for initialization or core UI callbacks and return `0` on success or `-1`
when unavailable, invalid or refused. Pass your own mod ID. The first successful
`configure` must run from `init` and claims the service for that mod until restart.

```c
if (!AZ_HAS(core, beatport_login_service)) return 1;
const az_beatport_login_v1 *login = core->beatport_login_service(AZ_BEATPORT_LOGIN_ABI);
if (!AZ_BEATPORT_LOGIN_HAS(login, configure) ||
    !AZ_BEATPORT_LOGIN_HAS(login, status) ||
    !AZ_BEATPORT_LOGIN_HAS(login, forget)) return 1;
az_beatport_login_options options = {
    .size = sizeof options, .auto_login = 1, .remember = 1,
    .delay_sec = 45, .max_attempts = 1,
};
return login->configure(MOD_ID, &options);
```

`configure` copies `az_beatport_login_options`. `auto_login` and `remember` are `0` or `1`,
`delay_sec` is `0..600`, and `max_attempts` is `1..4`. Invalid values are rejected without
changing the active options. Later UI calls update preferences. Store these preferences
with `cfg_set` if they should survive restart; the service does not save mod settings.

`status(id, out)` copies `az_beatport_login_status`; set `out->size = sizeof *out` first.
`have_credentials` and `username` describe the committed login, not an unfinished write.
`save_pending` covers the initial load, saving a captured login and deletion.
`storage_error` is zero or the latest storage operation's `errno` value. A UI must show
pending and failure states instead of reporting successful persistence prematurely.

`forget(id)` queues deletion and cancels pending autofill and automatic submission. Its
successful return means the request was accepted. Continue checking `status` for
completion and any storage error; deletion failure must remain visible to the user.

The worker keeps compatibility with the existing
`/home/root/settings/azmod-community/beatport-remember.dat` hex-encoded file. Credentials
stay on the deck with owner-only file permissions. This is a convenience store, not
encrypted storage: root on the deck can read it. No password is exposed through this API.

The host harness supplies synthetic status and options for UI tests. It does not emulate
the firmware editors, disk persistence or Beatport authentication; test those in the core
and on the deck.
