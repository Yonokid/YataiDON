# YataiDON for New Nintendo 3DS homebrew

This runs YataiDON on the **New** 3DS family (New 3DS, New 3DS XL, New 2DS XL) at 60 FPS. It is the same game: judging,
scoring and the gauge are your shared code, unchanged. The old 3DS and 2DS have too little memory and are not supported.

## Read this first

The short version for whoever maintains the game. Everything below "Details" is reference, for when you or your coding
agent need it.

### Where things are

- `platform/3ds/`: everything that only the 3DS needs. Build scripts are at the top; the rest by folder:

  | Folder | What |
  |---|---|
  | `gfx/` | renderer, shaders, baked pictures, 3D models, camera |
  | `audio/` | mixer output, drum sounds, sound file decoding |
  | `input/` | drum buttons, on-screen keyboard |
  | `files/` | SD card and skin file system, log, SQLite's file layer |
  | `network/` | sockets, HTTP, WebSocket, trusted certificates |
  | `lua/` | faster Lua calls, memory and garbage collection |
  | `skin/` | first-start screen, skin download and image |
  | `system/` | threads, heap, text conversion, random seed, log and crash overlay |
  | `package/` | what the CIA is made of: icon, banner, `app.rsf` |
  | `tools/` | converting the skin and making the banner at build time |

- `src/platform/platform_3ds.cpp`: the 3DS's answers to the functions in `platform.h`.
- `src/platform/platform_shared_defaults.cpp`: the functions in `platform.h` that only the 3DS
  answers in its own way, answered for all other platforms. Fixed settings are in the `PlatformTraits` struct there.
- The rest of `src/` has changes too, mostly calls to those functions. There is no 3DS code in between.

### Building it

You need devkitPro with the `3ds-dev` group, Python 3.11 or newer, CMake and Ninja. Then, from the top folder:

```sh
export DEVKITPRO=/opt/devkitpro
python3 -m venv venv && . venv/bin/activate
pip install -r platform/3ds/requirements.txt
platform/3ds/build-host-tools.sh    # once
platform/3ds/build-game.sh
```

You get `platform/3ds/dist/YataiDON.cia` (8 MB), which installs with FBI on a console with custom firmware. It has no skin
and no songs in it: the first start downloads the skin, and songs come from the online list or the SD card. For the
online client it needs the same `.env` as the other builds (`NETWORK_URL`, `NETWORK_AUTH_KEY`); without it the game is
built offline.

### The skin

The 3DS cannot use the skin repositories as they are, so it has its own package with PyTaikoGreen and YataiDONRed
converted for it. The game downloads it from <https://ese.tjadataba.se/Yonokid/YataiDON-3DS-Skin>; the link is in
`platform/3ds/skin-package.json`. `publish-skin.sh` keeps the package up to date, see "Publishing a skin" below.

### What will break it, and what to do

| When you | then |
|---|---|
| add a function to `platform.h` | answer it in `platform_3ds.cpp` too, or the 3DS build does not link |
| add or change pictures, sounds or scripts in a skin | run `publish-skin.sh`; consoles that have a skin are offered the new one with the next build (see "Publishing a skin") |
| change the shared code so that it needs something new from a skin | publish the skin package before you build, or the 3DS lacks it |
| update Lua from 5.4.8 | the 3DS build stops on purpose: `lua/lua_calls.cpp` reads Lua's internals and has to be checked first |
| make a skin script or a screen heavier | try it on a console. Memory and CPU time are nearly used up, and an emulator does not show either |

Changes to gameplay, charts or menus in the shared code need nothing special: the 3DS gets them with the next build.

### What changes for the other platforms

- The song cache has a new version, so every chart is read once more at the first start.
- Song previews look for their audio file 200 ms after a box opens instead of at once.
- Song titles that are on the screen are built before the others, so they show up sooner after fast scrolling.
- Apart from such small things they should behave as before. The commit messages name what each one changes.

### What has not been tested

- The 3DS version has been played on real consoles by several people. Two players with two controllers and osu! songs
  have hardly been tried there.
- Online play, song downloads and online battles have been tried on one console. The skin download has been tried against
  the real repository from a computer and its screens in an emulator, not yet on a console.
- Windows, Linux, Android, iOS, web, PS5, Switch and Switch 2 have not been built with these changes. Let CI build them
  before you merge.
- The CI job for the 3DS (`build-3ds` in `build-console.yml`) has never run. It builds without a skin, so it only
  shows that the code compiles. It is a commit of its own, in case you do not want it.

### If somebody reports a problem

Ask for `sdmc:/3ds/YataiDON/latest.log`. Its first line has the build number. Two common causes that are not bugs:

- **No sound:** `sdmc:/3ds/dspfirm.cdc` is missing. Players dump it from their own console, for example with Luma3DS.
- **Crash with a huge library:** about 2,000 songs in category folders is a good size. With 3,685, one console ran out
  of memory.

# Details

It installs as a title (CIA), draws with citro3d, plays sound through ndsp and keeps everything it writes in one folder on
the SD card. It needs custom firmware that installs CIA files.

**For sound it needs `sdmc:/3ds/dspfirm.cdc`**, the console's sound firmware. The file is dumped from your own console
(Luma3DS and the DSP1 homebrew can do that) and is not part of this port. Without it the game runs silently and says so in
its log.

## What works, what does not

| Works | Does not |
|---|---|
| Song select, results, scores | Background videos |
| Online profile and scores, online songs, online battle | Discord, updater |
| AI battle, Enso battle, practice mode, tutorial | Fumen, MIDI |
| TJA and osu! charts, `.osz` archives, Shift-JIS names | |
| Ogg Vorbis, MP3, WAV | Sounds that only FFmpeg reads, such as AAC: a song with one plays silently |
| 3D character, camera box of the title screen | Korean font (29 MB; Korean falls back to the default font) |
| PyTaikoGreen and its child skin YataiDONRed | Other skins: most need more memory than there is |
| Skin scripts, options, name entry with the console's keyboard | Stereoscopic 3D |

Little or not at all tried on a console: two players with two controllers, osu! songs.

Judging, scoring and the gauge are the shared code, unchanged. The game draws 400x240 at 60 FPS; moving backgrounds
and some costly parts are redrawn at 30.

## Building

### 1. Tools

- [devkitPro](https://devkitpro.org/wiki/Getting_Started) with the `3ds-dev` group (devkitARM, libctru, citro3d,
  tex3ds, picasso), and for the online client `dkp-pacman -S 3ds-curl 3ds-mbedtls 3ds-zlib`. Tested with devkitARM r68,
  libctru 2.7.1, citro3d 1.7.1.
- For the computer: a C and C++23 compiler, CMake, Ninja, make, Git, Python 3.11 or newer. FFmpeg's command line tool
  is only needed for the banner's jingle.

```sh
export DEVKITPRO=/opt/devkitpro
python3 -m venv venv && . venv/bin/activate
pip install -r platform/3ds/requirements.txt
platform/3ds/build-host-tools.sh
```

The last line builds makerom and bannertool, which devkitPro does not carry, from pinned commits into
`platform/3ds/vendor/bin`. Nothing is installed on the system.

### 2. Build

```sh
platform/3ds/build-game.sh
```

The result is `platform/3ds/dist/YataiDON.cia`, with `BUILD.txt` beside it. Every run counts one build up; the title
installer shows the number, and so does the log.

| Setting | What it does |
|---|---|
| `--check` | builds into `build/check` and does not count |
| `YATAIDON_CONTENT=skin` | puts the skins into the title, which then downloads none |
| `YATAIDON_3DS_WORKSPACE=<folder>` | puts `build/`, `dist/` and the skin's link there |
| `YATAIDON_BAKE="title,entry"` | carries the pictures of these screens only, for quick tests |
| `YATAIDON_3D_BANNER=0`, `YATAIDON_JINGLE=0` | flat or silent Home Menu banner |
| `YATAIDON_SKINS=none` | leaves YataiDONRed out |

### Publishing a skin

```sh
sudo dkp-pacman -S tex3ds 3dstools    # once
platform/3ds/publish-skin.sh
```

It takes PyTaikoGreen and YataiDONRed from `Skins/`, which must have their media and no uncommitted changes. If a skin or
the converter has changed since the last package, it converts both, checks the package file by file, counts the revision
up and pushes it to the skin repository. `--check` does everything but the push and leaves the package in
`platform/3ds/build/publish/package`.

Every push replaces the whole repository with a single commit, so do not keep anything else there. To install without
Wi-Fi, use `platform/3ds/build/publish/skin.zip`.

`build-game.sh` asks the repository for the revision and the size of the package. Players are offered a newer skin when
they start a build that was made after it was published; a first start always downloads the newest one. Count `format` in
`skin-package.json` up only when older builds could not read the package any more.

## Installing

Install the CIA with any title installer. A newer build replaces the older one and leaves the SD card's folder alone.

```text
sdmc:/3ds/YataiDON/
  config.toml
  scores.db
  latest.log
  Songs/          your songs, in the layout of the other platforms
  Skins/          files here come before the ones in the downloaded skin
  skin-f1-r1.romfs    the downloaded skin
  cache/          also the songs that were downloaded
```

The first start asks for the skin, the language, online mode and online songs, then downloads the skin. A download that
breaks off goes on where it was. Without Wi-Fi, copy the package onto the card as `/3ds/YataiDON/skin.zip`: it is
installed at the next start, and the zip can be deleted afterwards.

Files are looked up on the card first, then in the skin, then in the title.

The first start reads every chart, which takes minutes with a large library. Later starts trust that list. **After
adding or changing songs, hold L or R while the game starts** to have it read again. A new folder also shows up when
the list is opened, but search and the counts do not know its songs until then.

`config.toml` has a section `[3ds]` for this platform. `skin_url` there takes the skin from another address: a zip, or a
folder (ending in `/`) as described above. `song_list_ahead = false` there makes the song lists show each
picture as soon as it is drawn. With `true`, the default, they keep one finished picture in reserve: a single slow frame
is then not seen, and a button is answered one frame (17 ms) later. It concerns the song lists only.

## Controls

| Action | Buttons |
|---|---|
| Menus | D-pad or Circle Pad, A, B |
| Left / right Don | D-pad Right or Down / B or Y |
| Left / right Ka | D-pad Up or Left, L, ZL / X or A, R, ZR |
| Don with the Circle Pad | left or up is the left Don, right or down the right one |
| Touch drum | bottom screen: the face is Don, the rim is Ka |
| Back, pause | START |
| Song select: skip ten songs | ZL / ZR |
| Song select: mark or unmark a favourite | ZL+ZR |
| Restart the song | SELECT |
| Bottom screen: drum or log | ZL+ZR+START+SELECT |

In practice mode the shoulder buttons are the second drum: ZL left Don, L left Ka, ZR right Don, R right Ka. The drum
buttons can be changed in the settings; to get the defaults back, delete `controller_layout_version` under `[3ds]` in
`config.toml` and start the game again.

## How it fits

A title gets 124 MB here, on three slow cores, and every read from the card is expensive.

- **Pictures.** `tools/bake_skin.py` scales the skin's pictures to the screen (400 of 1280 columns), packs those that
  are loaded together into pages in the GPU's layout and compresses them with LZ4. The PNG files stay in the package as
  empty names, so the shared code finds what it looks for. `tools/compressed_groups.txt` lists the groups stored as
  ETC1, `tools/lazy_groups.txt` those loaded only when needed.
- **Models.** `tools/slim_models.py` and `tools/bake_animations.cpp` reduce the character's models to this screen's size
  and compute the poses ahead.
- **Song lists.** Closed boxes are drawn once and then only moved, for as long as nothing in them changes. Folder covers
  and icons load with song select; songs show no preview image.
- **Sounds.** Sounds of a second or more are played from storage; short ones stay in memory.
- **Scripts.** `lua/lua_calls.cpp` looks up fields and methods for the skin's scripts itself, past sol2's general way.
  It reads Lua's own tables, so it fits Lua 5.4.8 only; with another version the build stops and says so.
- **Drum.** Hits are played by the DSP directly, next to the mixer and ahead of its buffers.
- **Threads.** libctru's threads are replaced at link time (`system/threads.c`): bigger stacks, the New models' extra
  cores and turns for workers of equal priority.
- **Files.** `files/datafs.cpp` lays the card's folder over the skin's and the title's files and keeps folder listings
  in memory. The skin is one RomFS image on the card (`skin/skin_image.cpp`): 12,000 single files would take many
  minutes to create there.
- **Network.** The console's socket service takes one request at a time, so nothing waits inside it
  (`network/socket_poll.c`). Requests and downloads run on devkitPro's curl and mbedTLS (`network/http_client.cpp`,
  `network/http_pieces.cpp`: large files over six connections), behind a small stand-in for the cpr library
  (`network/include/cpr/cpr.h`); online battles on `network/web_socket.cpp`.

The renderer is `gfx/gfx_citro3d.cpp`, the platform's hooks are in `src/platform/platform_3ds.cpp`.

## If something goes wrong

`latest.log` holds the last run. ZL+ZR+START+SELECT shows the log on the bottom screen. Please add the
file to a report; its first line has the build number.

A game that stands still for ten seconds writes `freeze.txt` beside it, with what every thread waits for.

## Known limits

- Up to about 2,000 songs, sorted into category folders, is a good size. With 3,685, one console ran out of memory.
- Skins other than PyTaikoGreen and YataiDONRed are not tested.
- New pictures in a skin show up after the next skin package, for which they are converted again.
- A chart replaced on the card without a new scan saves its score under the old chart.
- Pictures in a skin on the card are read as PNG, which is slow and needs more memory than baked ones.

## Credits and licences

The port is under the project's licence (GPLv3 or later). It uses:

| What | Licence |
|---|---|
| [libctru](https://github.com/devkitPro/libctru), [citro3d](https://github.com/devkitPro/citro3d) | zlib |
| newlib and the GCC runtime from devkitARM | BSD-style; GPLv3 with the runtime exception |
| SDL3, libsamplerate, SQLite | zlib; BSD 2-clause; public domain |
| curl, mbedTLS, zlib, from devkitPro's portlibs | curl licence (MIT-like); Apache 2.0; zlib |
| libsndfile | LGPL 2.1 or later |
| Lua, sol2, spdlog, toml++, RapidJSON, libebur128, miniz, QR-Code-generator | MIT |
| stb_vorbis, stb_image and cgltf, from raylib's sources | public domain or MIT; MIT |
| [LZ4](https://github.com/lz4/lz4), `lib/` only | BSD 2-clause |
| `package/app.rsf`, started from [ScummVM](https://www.scummvm.org/)'s | GPLv3 or later |
| `system/cp932_table.h`, generated from Python's cp932 codec | PSF |
| Build only: makerom, bannertool, [pycgfx](https://github.com/skyfloogle/pycgfx) | MIT |

The icon and the banner are drawn from `docs/icon.png` and `docs/logo.png`. The skin, its fonts and sounds are not part
of this repository and have their own terms.
