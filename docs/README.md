# AZ-MODS developer guide

Use the [API reference](API.md) to find functions by task. It links to the
service guides for full call sequences, return values and data lifetimes.

1. [Getting started](01-getting-started.md): what a mod is, how it runs, what you need
2. [Set up your environment](02-setup.md): macOS, Windows, Linux
3. [Your first mod](03-first-mod.md): the template, step by step
4. [Testing on your deck](04-testing.md): the test harness, installing, SSH, logs, crashes and recovery
5. [Hooks and firmware tags](05-hooks-and-firmware.md): changing EP147's own code
6. [Packaging and publishing](06-publishing.md): a GitHub release users add by repository, the optional Mod Index, `azmod-pack`
7. [Guidelines](GUIDELINES.md): crash safety, the rules every mod follows
8. [FAQ and troubleshooting](07-faq.md)
9. [XDJ-AZ emulator](08-emulator.md): run and test mods on your computer
10. [Logs](09-logs.md): where a mod's output lands, limits, reading it on the deck and the emulator

- [Public header](https://github.com/paixaop/az-mods-sdk/blob/main/include/azmod-mod.h) and
  [Mod Menu keys](MOD-MENU-KEYS.md)
- [Stored track data and native commands](13-track-data.md) and the [support matrix](14-track-data-support.md)
- [Loaded deck status](17-deck-status.md) and [track analysis](18-track-analysis.md)
- [Playlist reads and edits](API.md#the-library-on-a-usb) and [native source providers](API.md#source-browser)
