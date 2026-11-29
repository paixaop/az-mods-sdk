# Core Library Inspector

This example reads an exported USB library and observes the loaded decks. Its
four tabs exercise separate parts of the public SDK.

| Tab | What to try | SDK calls to follow |
|---|---|---|
| USB cues | Turn the knob to select a track on USB 1. Click to browse its saved cues and press BACK to return. | [`cues.c`](cues.c) enumerates tracks and resolves their identities on a worker. It uses `track_request`, `track_acquire` and `track_release` for saved cue snapshots. |
| Live decks | Turn the knob to select a deck. Click to cycle through transport, cues and analysis. | [`live.c`](live.c) registers `on_deck_status` and copies display values during each callback. |
| USB analysis | Inspect the first track on USB 1. The tab shows stored beat, phrase and waveform data when available. | [`analysis.c`](analysis.c) requests a snapshot and a detail window with `track_request` and `waveform_request`, then reads and releases both tickets. |
| Control | With a loop running on deck 1, click the knob to request loop EXIT. | [`control.c`](control.c) gets the current load generation, uses `command_submit_async`, acknowledges `TERMINAL` and retains its context until `RELEASED`. |

Tap a tab to open it. The USB tabs need a OneLibrary export in USB 1. The live
and control tabs depend on the running core's firmware and source capabilities.

## Build and try it

Run these commands from the SDK root.

```sh
tools/azmod-pack build examples/library-inspector
tools/azmod-pack package examples/library-inspector
```

Stage the unpacked `.azmod` using the [USB copy steps](../../docs/04-testing.md#by-copying-it-to-the-usb).
Open **Core Library Inspector** from **Mod Menu > Community Mods > Installed**.
For the contracts behind each page, see [stored track data and commands](../../docs/13-track-data.md)
and [loaded deck subscriptions](../../docs/17-deck-status.md).
