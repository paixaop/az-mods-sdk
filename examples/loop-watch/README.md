# Loop Watch

Loop Watch uses `on_deck_status` to register one callback for the LOOP topic
on all four logical decks. It logs retained IN and OUT independently from
working engagement. An IN at zero is valid, and EXIT can leave both retained
points in place. A RESYNC event supplies current values after a history gap.
See [Listening to a loaded deck](../../docs/17-deck-status.md).

From the SDK root:

```sh
tools/azmod-pack build examples/loop-watch
tools/azmod-pack package examples/loop-watch
```

[Stage the unpacked build from USB](../../docs/04-testing.md#by-copying-it-to-the-usb)
on an ABI 2 core with deck-status support. Enable mod logging, set IN and
OUT, change the loop length, then press EXIT and RELOOP. The log includes the
deck, load and publication sequence for each observed change.
