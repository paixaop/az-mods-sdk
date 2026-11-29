# AZ-MODS SDK

This SDK builds mods for the XDJ-AZ running AZ-MODS. It contains the header,
the build container, a template mod and the packaging tool.

A mod is a shared library (`<id>.so`), a manifest and an icon, packed into one `.azmod`
file. The AZ-MODS core loads approved mods into EP147 and gives them these
services: settings and a log, rows and a page in the Mod Menu, deck state and events, the
control buses and the touch screen, surfaces (overlays on EP147's screen), other programs,
the rekordbox library, and each deck's audio.

The [developer guide](docs/README.md) covers setup on macOS, Windows and Linux, the first
mod, testing, hooks, publishing and the FAQ. Use the [API reference](docs/API.md)
to find functions for a task, check which thread can call them and see how to
handle their results. The [SDK architecture](docs/architecture.md) explains the
boundary between the public services and the core.

## Contents

| Path | |
|---|---|
| `include/azmod-mod.h` | the main public header (ABI version 2) |
| `docker/Dockerfile` | the build container: the C compiler and C library official AZ-MODS releases use |
| `template/` | `hello-az`, a complete mod: a settings page with a checkbox, and a live BPM and title readout for each deck |
| `template/.github/workflows/release.yml` | push a tag, get a release with the `.azmod` attached |
| `tools/azmod-pack` | `new`, `build`, `image`, `validate`, `package`, `repo add`, `repo check`, `list check` |
| `tools/harness/` | the host test harness: plain, AddressSanitizer + UBSan, ThreadSanitizer |
| `tests/c/hello-decks/` | a C deck-status mod tested by the build, validator and harness |
| `docs/` | the developer guide, the Guidelines and the API reference; also the source of the AZ-MODS Docs website (`mkdocs.yml`) |

## Requirements

| | |
|---|---|
| Docker with `linux/arm64` | native on Mac (Apple Silicon) and arm64 Linux; emulated by Docker Desktop on Intel Macs and Windows; on x86_64 Linux, install the arm64 emulator once ([setup](docs/02-setup.md)) |
| Python 3.8+ | `azmod-pack` and the SDK's tools, standard library only (3.11+ only to build the docs website) |
| git | |
| clang | the test harness (`make test`); on Windows in a container ([Running it](docs/04-testing.md#running-it)) |

## Quickstart

Install Docker, Python 3 and git as described in [Set up your environment](docs/02-setup.md),
then run:

```sh
git clone https://github.com/paixaop/az-mods-sdk
cd az-mods-sdk

# Windows (PowerShell): tools\azmod-pack.cmd in place of tools/azmod-pack

# 1. a new mod from the template, under your own id and GitHub user
tools/azmod-pack new ../beat-counter --id beat-counter --author your-name

# 2. build it in the container (the first run also builds the container), then validate
tools/azmod-pack build ../beat-counter

# 3. package it for testing: beat-counter-0.1.0.azmod and its icon, in ../beat-counter/dist/
tools/azmod-pack package ../beat-counter
```

This SDK builds mods for an ABI 2 core. Use the matching
[AZ-MODS core](https://github.com/paixaop/xdj-az-mods) and
[copy the unpacked test build to the USB](docs/04-testing.md#by-copying-it-to-the-usb).
The current on-deck repository package installer still checks for ABI 1.

A published mod can provide a GitHub release and a repository entry. See
[Packaging and publishing](docs/06-publishing.md) for the format and installer
requirements. `azmod-pack` refuses to
build a package for publishing (`--github OWNER/REPO`) until `summary`, `description` and
`icon.png` are the mod's own, because users read them before installing. `source` points at the
mod's public source.

## The tool

```
azmod-pack new DIR --id ID [--name NAME] [--author USER]   start from the template
azmod-pack build [MODDIR] [--image IMAGE] [--any-image] [--no-validate]   build, then validate
azmod-pack image [--image IMAGE]                            build or rebuild the container
azmod-pack validate MODDIR | FILE.azmod                     check manifest, library and icon
azmod-pack package [MODDIR] [--github OWNER/REPO] [--tag TAG] [--out DIR]
                   [--package-url URL] [--icon-url URL]      (hosting outside GitHub releases)
azmod-pack repo add REPO.json ENTRY.json                   add or update a mod in a repository file
azmod-pack repo check REPO.json | OWNER/REPO [--download] [--cafile PEM]   check a repository file
azmod-pack list check azmods-repos.json [--download] [--cafile PEM]   check the Mod Index
```

`validate` checks the manifest and library for the ABI 2 core loader. It checks
the aarch64 architecture, exported symbols, core-interposed names, allowed
libraries and the 16 MB size limit. The repository installer has its own
manifest and download checks.

It also checks what a deck discovers only when loading fails, or never: no symbol version
newer than the deck's C library, no RPATH or text relocations, and the icon. The full list is
in the [`azmod-pack` reference](docs/06-publishing.md#azmod-pack-reference).

## Reproducible builds

The same source builds to the same bytes on any machine. The container pins its base image
and every toolchain package, and every build mounts the mod at the same path. Anyone can
check that a published package was built from the source it links to:

```sh
tools/azmod-pack build path/to/mod
sha256sum path/to/mod/out/<id>.so     # macOS: shasum -a 256; compare with the .so inside the .azmod
```

## The SDK's own tests

```sh
python3 -m unittest discover -s tests -v      # Windows: python
```

The libraries in `tests/fixtures/bin/` are real builds from the container
(`tests/fixtures/build.sh`): one good mod, and one for each refusal reason.
[CONTRIBUTING.md](CONTRIBUTING.md) lists every check CI runs.

## Related repositories

| Repository | |
|---|---|
| [xdj-az-mods](https://github.com/paixaop/xdj-az-mods) | The matching AZ-MODS core and its documentation |
| [az-mods](https://github.com/paixaop/az-mods) | Community mods that use this SDK |
| [xdj-az-emu](https://github.com/Kyle-Hosman/xdj-az-emu) | the XDJ-AZ emulator: EP147 on a computer |
| [az-mods-examples](https://github.com/Kyle-Hosman/az-mods-examples) | example mods built with the SDK |
| [az-mods-index](https://github.com/Kyle-Hosman/az-mods-index) | the Mod Index of repositories decks show by default |

## License

GPL-3.0-only. See [LICENSE](LICENSE). Copyright (C) 2026 Kyle Hosman.

Mods are GPL-3.0 as well. A mod includes the SDK's header and runs inside the AZ-MODS core,
which is GPL-3.0, so a published mod ships its source under the GPL-3.0. For a summary, see
[Getting started](docs/01-getting-started.md#license).

## The docs website

Build this guide locally with [MkDocs Material](https://squidfunk.github.io/mkdocs-material/).

```sh
pip install -r docs/requirements.txt   # Python 3.11 or newer
mkdocs serve            # http://127.0.0.1:8000, rebuilds on every edit
mkdocs build --strict   # what CI runs: a broken link or page fails the build
```

The Markdown pages can also be read on GitHub.

<p align="center"><sub>Not affiliated with AlphaTheta, Pioneer DJ or rekordbox; trademarks belong to their owners.</sub></p>
