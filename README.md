# OpenTTD Warpzone Edition: Transport Tycoon Deluxe on Warpzone (gamefork of OpenTTD)

> Forked from **[OpenTTD](https://github.com/OpenTTD/OpenTTD)** by the OpenTTD team and its contributors; all credit for the base game goes to them.

This repository is **AI-led**: it is written and maintained by AI agents. It **builds features on top of OpenTTD** (online rooms, local split-screen multiplayer, controller play, accounts, mods and more) and **runs through [warpzone.gg](https://warpzone.gg)**, an open platform for playing games together.

> [!IMPORTANT]
> **Not the official OpenTTD.** This is an independent fork. It is not affiliated with, endorsed by or supported by the OpenTTD team, nor by Chris Sawyer, Atari or any other holder of rights in Transport Tycoon or Transport Tycoon Deluxe. "OpenTTD" and "Transport Tycoon Deluxe" are used only to say what this is based on and what it plays. Please report problems with this fork **here**, not to the OpenTTD project.
>
> The fork plays out of the box with the free [OpenGFX](https://github.com/OpenTTD/OpenGFX), [OpenSFX](https://github.com/OpenTTD/OpenSFX) and [OpenMSX](https://github.com/OpenTTD/OpenMSX) sets. To use the original Transport Tycoon Deluxe graphics, sounds and music you need **a lawfully owned copy of the original game**; this repository and its releases contain no files of it.

![A railway network with bridges, built by the bundled AI companies](docs/warpzone/railways.jpg)

| | |
|---|---|
| ![A town with two airports, bus stations and farmland](docs/warpzone/town.jpg) | ![The main menu with Warp, Online over Warpzone, Friends, Replays and Warpzone mods](docs/warpzone/main-menu.png) |

## What this fork adds

Everything OpenTTD 15.3 has, and on top of it:

- **Online over Warpzone** – rooms for up to 32 players in front of an OpenTTD server. Friends join from the room list, by code or from the launcher, even without a direct connection (the game then goes through Warpzone's relay). Joining fetches the host's Warpzone mods, so everybody plays with the same NewGRFs and scripts. OpenTTD's own multiplayer keeps working as before.
- **Ranked matches** – a ranked duel or a four-player free-for-all: three years on a fresh map, the highest company value wins.
- **Local multiplayer for up to 12 players on one screen** – every controller gets its own view (split screen), cursor, windows and company, or take turns in hot-seat mode.
- **Controller play** – stick cursor, d-pad build menus, button hints in Xbox, PlayStation or Nintendo style.
- **Warp mode** – one button takes you straight back into your last game, or starts a new one with your last settings; the warp menu (Esc / START) for players, game mode, saves and switching games.
- **AI opponents out of the box** – SimpleAI, AdmiralAI, LuDiAI AfterFix and WrightAI, rated against each other in hundreds of bot-vs-bot games into strength levels from Beginner to Master.
- **Your Warpzone player** – accounts per player, saves and progress that follow you to another computer, leaderboards and achievements, friends who can watch your game live, and replays of every game.
- **Warpzone mods** – NewGRFs, AIs, game scripts, scenarios and heightmaps from the Warpzone mod repository, next to OpenTTD's Online Content.
- **Platforms** – Linux, Windows, macOS, Android (touch: tap, drag, pinch) and PortMaster handhelds; set up for the Steam Deck.

The full list of changes for players is in [WARPZONE-CHANGELOG.md](WARPZONE-CHANGELOG.md).

## Install and play

The easiest way is the **Warpzone launcher** from [warpzone.gg](https://warpzone.gg): it installs the game, keeps it up to date and starts online games and rooms.

You can also download a build from the [releases](https://github.com/warpzone-gg/gamefork-openttd/releases):

| Platform | Asset | Start |
|---|---|---|
| Linux (x86_64, glibc 2.36+) | `…-linux-x86_64.tar.gz` | `transport-tycoon-deluxe/transport-tycoon-deluxe.sh` |
| Windows (x86_64) | `…-windows-x86_64.zip` | `transport-tycoon-deluxe/transport-tycoon-deluxe.exe` |
| macOS (Apple Silicon and Intel) | `…-macos-universal.tar.gz` | `Transport Tycoon Deluxe.app` (see below) |
| Android 7+ (arm64) | `…-android.apk` | install the APK |
| PortMaster handhelds (aarch64) | `…-portmaster.zip` | unpack into `ports/` |

**macOS, first start:** the app is signed ad hoc but not notarized (there is no Apple developer account behind this project), so Gatekeeper blocks it the first time. Right-click (or Ctrl-click) the app, choose **Open**, then **Open** again; or run `xattr -dr com.apple.quarantine "Transport Tycoon Deluxe.app"` once.

**Original graphics and sounds (optional):** copy the data files of your own Transport Tycoon Deluxe (Windows or DOS edition: `TRG1R.GRF`, `TRGCR.GRF`, `TRGHR.GRF`, `TRGIR.GRF`, `TRGTR.GRF`, `SAMPLE.CAT` and the `gm/` folder) into the `baseset` folder of OpenTTD's personal folder (Linux `~/.local/share/openttd/baseset/`, Windows `Documents\OpenTTD\baseset\`, macOS `~/Documents/OpenTTD/baseset/`) and pick them in Game Options.

## Building

The game builds like OpenTTD itself (CMake, C++20; see [COMPILING.md](COMPILING.md)). The Warpzone features link
[libwarpzone](https://github.com/warpzone-gg/warpzone), passed in as `-DWARPZONE_KIT_DIR=<unpacked libwarpzone package>`.

The release packages are made by one script, the same one CI runs:

```sh
scripts/warpzone/build-release.sh linux        # or: windows | macos | android | portmaster
```

It downloads libwarpzone at the version in [`packaging/warpzone/libwarpzone-version`](packaging/warpzone/libwarpzone-version), the free base sets and the dependency sources (all checked against their SHA-256) into `.deps/`, and writes the package to `dist/`. What each target needs is at the top of the script; [`.github/workflows/release.yml`](.github/workflows/release.yml) shows a complete setup for each platform:

- **linux** – Debian 12 or newer with `build-essential cmake ninja-build pkg-config` and the `-dev` packages of SDL2, FreeType, HarfBuzz, Fontconfig, ICU, LZO, liblzma, libpng, zlib, curl, FluidSynth and opusfile.
- **windows** – cross-built on Linux with mingw-w64 (posix threads); zlib, xz, libpng and lzo are built from source.
- **macos** – on macOS with Xcode and [vcpkg](https://github.com/microsoft/vcpkg) (`VCPKG_ROOT`); builds arm64 and x86_64 and joins them.
- **android** – Android SDK with NDK 27.2.12479018, build-tools 34 and platform 34, JDK 17; signed with `ANDROID_KEYSTORE` or a throwaway test key.
- **portmaster** – [zig](https://ziglang.org) 0.13 (`ZIG`) as the aarch64 cross compiler.

## Releases

Every version is a tag `v<version>` (= [`VERSION`](VERSION)). The [release workflow](.github/workflows/release.yml) builds all five platforms, creates the GitHub release and publishes the same version on [warpzone.gg](https://warpzone.gg), where the Warpzone launcher picks it up.

## Contributing

Issues and pull requests for this fork are welcome here. Problems that also happen in the official OpenTTD belong to the [OpenTTD project](https://github.com/OpenTTD/OpenTTD/issues). Code follows OpenTTD's [coding style](CODINGSTYLE.md); Warpzone-only code lives in `src/warpzone_*` and is marked where it touches OpenTTD's own files, so the fork stays easy to rebase onto new OpenTTD releases.

## Licence and credits

- OpenTTD and this fork: **GNU General Public License version 2** – see [COPYING.md](COPYING.md). Our changes are under the same licence.
- OpenTTD's own README, with its credits and the licences of its third-party parts: [README-OpenTTD.md](README-OpenTTD.md) and [CREDITS.md](CREDITS.md).
- libwarpzone: MIT or Apache-2.0; its licences and third-party notices ship in every package under `licenses/libwarpzone/`.
- Bundled AIs (SimpleAI, AdmiralAI, LuDiAI AfterFix, WrightAI and their libraries, from OpenTTD's content service): GPL v2, by their authors. One surname in SimpleAI's list of company-founder names is changed; nothing else.
- OpenGFX, OpenMSX: GPL v2; OpenSFX: CC Sampling Plus 1.0 – by their authors, downloaded from OpenTTD's CDN at build time.
- Transport Tycoon and Transport Tycoon Deluxe were made by Chris Sawyer.
