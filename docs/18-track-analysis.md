# Core track analysis

The core decodes audio, computes phrases and vocals, and publishes the results.
Discover the service with `core->analysis_service(AZ_ANALYSIS_ABI)`. Check
`AZ_HAS(core, analysis_service)` and `AZ_ANALYSIS_HAS(service, member)`
before each optional call. To query supported components, stage modes and
request limits, call `capabilities` with a sized
`az_analysis_capabilities_v1`. The [analysis client](https://github.com/paixaop/az-mods-sdk/tree/main/examples/analysis-client)
shows a loaded-track request and result read.

The independent Phrase Extraction and Vocal Extraction switches in Extras
control automatic loaded-track processing. There is no master switch.
An explicit SDK request has its own lifetime and is unaffected by that toggle.
Both paths share one active computation and at most three analysis workers on
A53 CPUs 1–3 at nice 19. Scheduling-policy failure prevents computation. Each
computation has a ten-minute deadline and a shared 512 MiB scratch budget;
codec state and returned arrays are additional bounded allocations.

## Request and observe

Use `request`, `status`, `result`, `cancel` and `release` on the UI thread
or a mod worker, outside frame and audio callbacks. Initialize
`az_analysis_request_v1.size` and set `version = AZ_ANALYSIS_REQUEST_VERSION`.
Select a qualified USB
library reference with `AZ_ANALYSIS_TRACK`, or a logical deck and accepted
native load epoch with `AZ_ANALYSIS_DECK`. Select `AZ_DATA_PHRASES`,
`AZ_ANALYSIS_VOCALS`, or both. Existing populated components and unrelated
stored data remain intact. Loaded phrase analysis requires the existing native
grid. Vocal-only work does not require a grid. The service does not invent a
standalone beat-grid detector.

Set sequential or concurrent stage mode and phrase/vocal thread counts from
one to three. Sequential stages accept all nine combinations; concurrent
combined work accepts 1/1, 1/2 and 2/1. Invalid or oversubscribed choices fail
before decoding. These explicit request settings use the same execution engine
as the built-in feature's `TRACK_ANALYSIS_*` environment controls.

`request` returns a retained request ID on `AZ_OK`. Eight SDK requests may be
retained globally, at most four per owner. Set the output record's `size` and
pass the ID to `status` to check for queued, running, saved, complete, failed or
cancelled state, the qualified source, completed components, and an explicit
result and diagnostic. Saved components may be waiting for the native library
transaction's playback gate. Only the final outcome establishes successful
linking. Transaction failure can leave durable reusable components; a later
request can reuse them. There is no crash-recovery journal or atomic multi-file
publication guarantee.

Distinguish an operation's return code from the retained outcome in
`status.result`. After `status` returns `AZ_OK`, a failed or cancelled state is
terminal and should proceed to `release`. This includes `AZ_ANALYSIS_FAILED`
with `status.result == AZ_BUSY`; requesting its result cannot turn that failure
into a successful computation. An `AZ_BUSY` return from the `status` operation
itself indicates contention and can be retried.

Progress does not depend on status polling, mod ticks, painting or callbacks.
`cancel` revokes pending/running work; `release` also discards the retained
request. Both may return `AZ_BUSY` under bounded contention. A publication that
already passed its commit point cannot be rolled back by cancellation.

## Copied results and vocals

Call `result` only after `status` returns `AZ_OK` with
`state == AZ_ANALYSIS_COMPLETE` and `status.result == AZ_OK`. When this request
produced new analysis, it copies typed phrase and vocal arrays into caller
buffers. Initialize the result's `size`. For an available computed result,
a NULL/zero-capacity sizing read returns `AZ_LIMIT` with counts and NULL array
pointers. Provide enough capacity for both arrays to obtain `AZ_OK`; there is
no partial array copy. `AZ_PENDING` means computation/publication is still
pending. An `AZ_BUSY` return while copying a successful result can be retried,
as can `AZ_BUSY` from `release`.

Reusing populated components may produce no new result arrays. If reuse needs
no pending publication or library transaction, the request completes with
`AZ_ANALYSIS_COMPLETE` and `status.result == AZ_NOT_FOUND`. If existing data
still needs library linking, the request waits in `AZ_ANALYSIS_SAVED` with
`status.result == AZ_PENDING` for the transaction outcome. Successful linking
completes with `AZ_ANALYSIS_COMPLETE` and `status.result == AZ_OK`; `result`
can still return `AZ_NOT_FOUND` because this request computed no new arrays.
Release a request with no new arrays and use the relevant existing track-data
and interval readers.

Copied bytes belong to the caller and remain valid after release or owner
retirement. Phrase entries use one-based native grid ordinals, not timestamps.
Source rate and frame count preserve the actual 44.1 or 48 kHz clock. Vocal
frames use a 22050 Hz analysis clock and 1024-sample hop with `AZ_VOCAL_LSTM`
provenance. Activity ranges from 0 to 4; values at least 3 are vocal. All-zero
activity is valid completed instrumental analysis.

`vocal_intervals` reads a qualified track reference and
`vocal_intervals_loaded` reads a logical deck and its accepted load epoch.
Both read stored data, so call them from a mod worker. Set
`az_vocal_snapshot_v1.size` before calling. They return copied half-open
intervals in original-track seconds, including existing PVDI data and matching spectral or
LSTM provenance. NULL/zero-capacity sizing reads return `AZ_LIMIT`; a valid
instrumental timeline returns `AZ_OK` with zero intervals. Unknown formats,
malformed data, stale sources and unsupported firmware remain explicit errors.
Use `compare_timestamps()` with the source's actual clock for comparisons.

## Completion notifications

Check `AZ_ANALYSIS_HAS(service, on_complete)` and register once during `init()`
before starting workers. Pass the mod ID, an `az_analysis_complete_fn` and the
pointer to the state that owns the notification. Copy the event into that state
and mark it ready for a refresh before returning.

The callback receives successful automatic and SDK-requested analysis, including
requests from other mods. It runs on the UI thread even when the mod has no tick
callback, outside provider locks. Keep it bounded and use a synchronized handoff
if a worker needs the copied event.

Each record carries `request_id`, `source_kind`, `track`, `deck`, and
`load_epoch`. A deck identity is valid only for `AZ_ANALYSIS_DECK`; a streaming
track can have no USB `track` reference. `generated_components` tells which of
`AZ_DATA_PHRASES` and `AZ_ANALYSIS_VOCALS` this run extracted.
`available_components` includes the requested components confirmed available,
including pre-existing ones. Reuse therefore has a zero generated mask. A valid
instrumental vocal map still has the vocals bit set.

Success means final publication and any required library linking completed.
There is no success event for failed/cancelled work or saved files still waiting
for native/library completion. A later track replacement or edit can invalidate
a queued event: recheck `load_epoch` and reacquire the data before acting.

Registration starts at the current journal end. Each listener has its own cursor;
at most 16 records are delivered per UI turn. The journal holds 64 events.
`missed != 0` means earlier records were lost, so rebuild relevant current state
instead of assuming every completion was observed. `sequence` orders records.
The event pointer is valid only during the call. Copy it for later use. Failed
initialization and retired owner lifetimes receive no callbacks. Registration
returns `AZ_INVALID` for invalid ownership/context/callback or `AZ_LIMIT` for a
duplicate. This is an append-only ABI extension; older cores may omit it.

## Ownership and failure

Requests retain copied input records only. Completion subscriptions retain the
callback and user pointer for the registered owner lifetime; keep that state alive
until retirement, and register again during each new initialization. Failed
initialization and live disable retire the owner lifetime: new requests and new publication admission are refused, pending work is
cancelled, and active decoder children are joined before their owned resources
are reclaimed. Re-enable creates a distinct lifetime; old request IDs cannot
become another owner's work. One owner's retirement does not stop built-in work
or another owner's request.

Core rechecks the owner after blocking source/native validation before admitting
publication. Retirement after that check cannot undo writes already in progress;
successfully published components remain available for later reuse.

The SDK exposes no audio locator lease, raw publication packet, model file or
native pointer. Source qualification, stable decoder inputs, native maps,
persistence and resource cleanup remain private core responsibilities. Public
clients must handle unavailable models/services, stale loads, failed I/O and
permanent errors directly.

## Raw phrase decoding

`azmod-phrases.h` provides `az_phrase_decode(raw_mood, raw_kind)` for the shared
PSSI meanings of known moods. `AZ_PHRASE_UNCLASSIFIED` identifies a pair without
a known category; the helper does not alter the raw fields or establish that an
analysis component is available. Selection, grouping and any policy for unknown
moods belong to the consuming feature. In particular, Anchor retains its
kind-based unknown-mood policy, while Cues keeps unclassified phrases eligible
for its Any selector.
