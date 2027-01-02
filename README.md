<img src="/docs/logo.png">

A TJA player and Taiko simulator written in C++ using the [raylib](https://www.raylib.com/) library.

![License](https://img.shields.io/github/license/Yonokid/YataiDON)
![Platform](https://img.shields.io/badge/platform-Windows%20%7C%20macOS%20%7C%20Linux%20%7C%20Android%20%7C%20iOS-blue)
[![GitHub Stars](https://img.shields.io/github/stars/Yonokid/YataiDON?style=flat&label=stars)](https://github.com/Yonokid/YataiDON/stargazers)
[![Discord Members](https://img.shields.io/discord/722513061419810946.svg?label=Discord&logo=discord)](https://discord.gg/XHcVYKW)
[![Builds](https://github.com/Yonokid/YataiDON/actions/workflows/ci.yml/badge.svg)](https://github.com/Yonokid/YataiDON/actions/workflows/ci.yml)

## Features

- Cross-platform compatibility (Windows, Linux, macOS, Android, iOS, PS5, Switch 1, New 3DS)
- Controller Support
- Low latency audio via ASIO or WDM-KS
- Recursive and Dynamic Song Select Menu
- Multithreaded Input
- Multiple chart format support (TJA, Fumen, OSU/OSZ)
- Background video playback via FFmpeg
- Skin system with customizable graphics, sounds, and Lua scripting
- Branches (Normal/Expert/Master difficulty branches)
- Song search and favorites system
- Horizontal and vertical song select layout option
- Multi-language support
- 3D characters with animations and costume/color customization
- Online profile sync (scores, title, costume) via a network account

## Modes

- **1 Player**: Single player mode.
- **2 Player**: Up to 2 players simultaneously.
- **Dan Dojo**: Challenge mode for back to back songs.
- **Practice Mode**: Freely scrobble through a song and practice

## System Requirements

- **Windows**: Windows 10 or higher
- **macOS**: Apple silicon only. Built via CI on macOS 26, largely untested, and not tested on older versions
- **Linux**: Ubuntu 24.04 or higher (needs glibc 2.39+; other distributions may work but are untested)
- **Android**: Android 12 (API 31) or higher
- **iOS**: iOS 16.3 or higher; install via [TestFlight](https://testflight.apple.com/join/ZzrXBUsb) or build from source with Xcode (see [iOS guide](platform/ios/README.md))

## FAQ

Q: I'm on Windows and my latency is really high!<br>
A: Change your `device_type` in game settings to `WDM-KS`, `WASAPI`, or `ASIO` if your computer supports it

## Installation

### Pre-built Binaries

Download the latest release for your operating system from the [releases page](https://github.com/Yonokid/YataiDON/releases).

#### Windows
1. Install the [Visual C++ Redistributable](https://aka.ms/vs/17/release/vc_redist.x64.exe) from Microsoft
2. Run `YataiDON.exe`

#### Linux
1. Run `YataiDON.bin`

#### Android
1. Install `YataiDON-Android.apk` (enable "install from unknown sources" if needed)

#### iOS
1. Install [TestFlight](https://apps.apple.com/app/testflight/id899247664) from the App Store
2. Join the beta: https://testflight.apple.com/join/ZzrXBUsb

## Building from Source

- [Linux](https://github.com/Yonokid/YataiDON/wiki/Building-Linux)
- [macOS](https://github.com/Yonokid/YataiDON/wiki/Building-macOS)
- [Windows (MSYS2/MinGW64)](https://github.com/Yonokid/YataiDON/wiki/Building-Windows-MSYS2)
- [Windows (MSVC)](https://github.com/Yonokid/YataiDON/wiki/Building-Windows-MSVC) — not supported
- [Android](https://github.com/Yonokid/YataiDON/wiki/Building-Android)
- [iOS](platform/ios/README.md)
- [PS5 homebrew (experimental)](platform/ps5/README.md)
- [Switch homebrew (experimental)](platform/switch/README.md)
- [New 3DS homebrew (experimental)](platform/3ds/README.md)

### Formatting

With `clang-format` installed, run this from the repository root to format C++ sources
and headers in place using `.clang-format`:

```sh
find src -type f \( -name '*.cpp' -o -name '*.h' \) -exec clang-format -i {} +
```

### Linting

With `clang-tidy` and `run-clang-tidy` installed, run this from the repository root
after configuring a build in `build/` to generate `build/compile_commands.json`:

```sh
run-clang-tidy -quiet -j 4 -p build "^$(pwd)/src/"
```

## Profiling

Build with `-DYATAIDON_PROFILER=ON` to compile in the [Tracy](https://github.com/wolfpld/tracy) client,
then run the Tracy profiler GUI of the same version (v0.14.1) and connect to the game. Frames, screen
update / draw, every Lua callback, texture and chart loading and the
audio mixer show up as zones; Tracy's sampling also covers functions without a zone (run the game as
administrator on Windows for call stacks). `tracy-capture -o trace.tracy` records a session to a file that can be attached to an issue.

The client only listens on localhost, so the GUI has to run on the same machine; configure with
`-DTRACY_ONLY_LOCALHOST=OFF` to profile over the network (the connection is unauthenticated).

On Linux, call-stack sampling and context switches need root or a lower `kernel.perf_event_paranoid`
(`sudo sysctl kernel.perf_event_paranoid=1`). Distro packages of the GUI rarely match v0.14.1, so build
`profiler/` from the v0.14.1 tag. On Wayland, if the GUI crashes at startup with a floating point
exception, build it with `-DLEGACY=ON` to run through X11.

## Controls

- Press **F1** during gameplay for quick restart
- Press **ESC** during any screen to go back
- Press **Space Bar** during song select to favorite a song
- Press **Left Control** or **Right Control** to skip songs by 7
- Press **F5** during song select to refresh
- Generic drum keybinds can be customized in `config.toml` or through the in-game settings menu

## Contributing

Contributions are welcome! Please keep in mind:
- Check the [issues page](https://github.com/Yonokid/YataiDON/issues) for enhancements and bugs before starting work
- Feel free to open new issues for bugs or feature requests
- If you want to contribute changes to the TJA parser, you must uphold the standards of [IID's reference](https://github.com/IepIweidieng/TJAPlayer3/blob/gh-pages/tja.md)

## Known Issues

See the [issues page](https://github.com/Yonokid/YataiDON/issues) or the Discord for current bugs and planned enhancements.

## Code signing policy

Free code signing provided by [SignPath.io](https://about.signpath.io), certificate by [SignPath Foundation](https://signpath.org).

- Committers and reviewers: [contributors](https://github.com/Yonokid/YataiDON/graphs/contributors); outside changes are reviewed by [Yonokid](https://github.com/Yonokid)
- Approvers: [Yonokid](https://github.com/Yonokid)
- [Privacy policy](https://yataidon.tjadataba.se/privacy)

## License

This project is licensed under the terms specified in the LICENSE file.

## Acknowledgments

Dependencies used in the project:
- [raylib](https://www.raylib.com/) - A simple and easy-to-use library to enjoy videogames programming.
- [SDL3](https://github.com/libsdl-org/SDL) - Cross-platform development library for audio, input, and graphics.
- [SQLite](https://www.sqlite.org/) - Self-contained, serverless SQL database engine.
- [RapidJSON](https://github.com/Tencent/rapidjson) - Fast JSON parser/generator for C++.
- [toml++](https://github.com/marzer/tomlplusplus) - TOML config file parser and writer for C++.
- [spdlog](https://github.com/gabime/spdlog) - Fast C++ logging library.
- [Lua](https://github.com/marovira/lua) - Lightweight, embeddable scripting language.
- [sol2](https://github.com/ThePhD/sol2) - C++ binding library for Lua.
- [cpptrace](https://github.com/jeremy-rifkin/cpptrace) - Stacktrace library for C++.
- [libsndfile](https://github.com/libsndfile/libsndfile) - Library for reading and writing audio files.
- [libsamplerate](https://github.com/libsndfile/libsamplerate) - Sample rate converter for audio.
- [FFmpeg](https://ffmpeg.org/) - Complete, cross-platform multimedia framework.
- [PortAudio](http://www.portaudio.com/) - Cross-platform audio I/O library.
- [miniz](https://github.com/richgel999/miniz) - Single-file ZIP/DEFLATE library.

People (in no particular order):
- [IID](https://github.com/IepIweidieng/)
- [mc08](https://github.com/splitlane/)
- [QBaraki](https://github.com/QBaraki)
- [KabanFriends](https://github.com/KabanFriends/)
- [DragonRatTiger](https://github.com/DragonRatTiger/)
- [Komi](https://github.com/0auBSQ/)
- [sumandrew](https://github.com/somepin)
- [WallK](https://github.com/WallK)
- [dpkgluci](https://github.com/germe-deb)
- [Ape](https://github.com/Ape)
- [chuchy](https://github.com/magickale) (osu parser)
- [churrochef](github.com/churro-chef) (vertical scroll)
- [cainan](https://github.com/cainan-c/) (3d don chan)
- [RyutoSetsujin](https://github.com/RyutoSetsujin/)
- [Nyannurs](https://github.com/nyannurs) (testing)
- [fehpizza](https://github.com/fehh44) (logo)
- WilliamDavi (icon)
- Radix (testing)
- Thonktheta (testing)
- SomehowScarlet (nix os)
- SunnyDeez (testing)
