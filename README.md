<p align="center"><img src="docs/logo.png" width="128" alt="Bagel logo"></p>

# Bagel

A lightweight music player for Windows. Native Win32 and Media Foundation in a single C++ file, with no frameworks and no third-party libraries. The whole app is one ~220 KB static exe that starts instantly and uses little memory.

> **Made entirely with [Claude](https://claude.ai).** Every line of code, the build script and this README were written by Claude (Anthropic's AI) through [Claude Code](https://claude.com/claude-code), directed by [skroiv](https://github.com/skroiv).

## Features

- **Library**: point it at your music folders and it scans them in the background, reading tags (title, artist, album, year, track, length) and album art.
- **Tabs**: Songs, Playlists, Albums and Artists, with album and artist pages you can play or shuffle.
- **Search and sort** on every tab: songs by title, artist, album, year, length or recently added; albums, artists and playlists by name, year or recently added.
- **Playlists**: create, rename, reorder and delete.
- **Queue**: "Add to queue" from any song; drag to reorder.
- **Loop** (track or list), **sleep timer** and **autoplay**, which keeps playing similar songs when the list runs out.
- **Media keys**, a dark UI, and per-monitor DPI scaling.

Formats: mp3, flac, wav, m4a, aac, wma, aif/aiff, ogg, opus, mp2 and ac3 (whatever Windows can decode; ogg and opus may need Microsoft's free Web Media Extensions).

## Requirements

Windows 10 or 11 (64-bit).

## Download

Grab `bagel.exe` from the [Releases](../../releases) page. It's portable: no installer, just run it.

## Building

Install [LLVM-MinGW](https://github.com/mstorsjo/llvm-mingw):

```powershell
winget install MartinStorsjo.LLVM-MinGW.UCRT
```

Then build:

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1        # -> build/bagel.exe
powershell -ExecutionPolicy Bypass -File .\build.ps1 -test  # build and run the self-checks
```

## Data

Settings and playlists are stored in `%APPDATA%\Bagel` (`settings.txt` and `playlists.txt`, plain UTF-8 text). Bagel never modifies your music files.

## Code signing policy

Free code signing provided by [SignPath.io](https://about.signpath.io), certificate by [SignPath Foundation](https://signpath.org) *(application pending; releases are unsigned until it's approved)*.

Release builds are made from this repository's source by [GitHub Actions](.github/workflows/build.yml) on GitHub-hosted runners, and every signing request is approved by hand.

- Committers and reviewers: [skroiv](https://github.com/skroiv)
- Approvers: [skroiv](https://github.com/skroiv)

## Privacy

This program will not transfer any information to other networked systems unless specifically requested by the user or the person installing or operating it.

## License

[MIT](LICENSE)
