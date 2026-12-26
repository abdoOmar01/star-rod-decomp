# Kirby's Adventure Decompilation

An unofficial decompilation of the NES game *Kirby's Adventure* that runs as a native Windows program: true
widescreen, a steady 60 frames per second, no flicker.

| | |
|---|---|
| ![A forest with Kirby and several enemies](docs/screenshots/forest.png) | ![Inside a castle with columns](docs/screenshots/castle.png) |
| ![Kirby swims through a maze under water](docs/screenshots/water.png) | ![Kirby runs along green hills](docs/screenshots/hills.png) |
| ![Kirby flies up a round tower](docs/screenshots/tower.png) | ![The sub-game Crane Fever](docs/screenshots/crane.png) |

**You need your own copy of the ROM.** There is no ROM and no game code in this repository, and the game cannot be
built without it. A finished exe contains data from your ROM, so please don't share it.

> **State of the project:** the game is playable, from the title screen to the credits. Its code is still C that a
> tool generated from the original machine code; rewriting it as C that people can read comes next.
> See [What comes next](#what-comes-next).

## What is different from the NES

- **Widescreen without black bars or stretching.** Rooms, enemies and objects continue to both sides, in whatever
  shape the window has, up to 8:3.
- **Scenery beside narrow rooms.** Most rooms are only as wide as the old screen. There the landscape goes on as
  decoration, put together from the way the room's own blocks fit each other. Menus and sub-games continue in the
  same way.
- **Enemies come from the edge of the wide picture**, not out of nowhere in the middle of it.
- **No flicker.** The limits of 64 sprites, and 8 per line, are gone. Blinking that the game does on purpose stays.
- **No slowdown** when much is going on.
- **One crash less.** The original can crash when a certain mid-boss is at the edge of the picture.
- Full screen, keyboard and gamepad settings, and a quick save.

With `aspect = original` and `smooth = no` in `star-rod.ini` you get the picture and timing of the NES.

## Building

You need [MSYS2](https://www.msys2.org/) with these packages, in its UCRT64 shell:

```sh
pacman -S mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,pkgconf,SDL2,python,python-yaml}
```

Put the ROM into this folder, under any name that ends in `.nes`. Only this version works, because every address in
the code belongs to it:

| | |
|---|---|
| Version | *Kirby's Adventure (USA) (Rev A)* |
| Size | 786,448 bytes (mapper 4, 512 KB PRG, 256 KB CHR) |
| SHA-1 | `f324e7c8c3ad102ecdcca011ecc494f6f345d768` |

```sh
cmake -B build/release -G Ninja
cmake --build build/release
```

The game is `build/release/star-rod.exe`. It is a single file that needs nothing else.

## Playing

| | Keyboard | Gamepad |
|---|---|---|
| Move | Arrow keys | D-pad, left stick |
| A (jump) | X | A |
| B (inhale, attack) | Z | B, X |
| Start (pause) | Enter | Start |
| Select (drop the ability) | Right Shift, Backspace | Back |
| Full screen | F11, Alt+Enter | |
| Quick save, load | F5, F7 | |
| Quit | Esc | |

The first start writes `star-rod.ini` next to the exe, with all settings explained: keys, picture shape, volume.
The game's own three files are in `star-rod.srm`.

## How it works

1. `tools/recomp.py` translates the 6502 machine code in the ROM into C (`gen/`, never committed). It follows the code
   from known places, and `tests/coverage.txt` lists what only turned up while the game was running.
2. `runtime/` is the machine around it: processor state, picture, sound, input, saves. Code that was never translated
   still runs, in a small interpreter.
3. `runtime/wide.c` draws the wide picture. It does not stretch or guess from the finished picture: it reads the room
   from the game's memory and collects every sprite before the game throws away what does not fit.
4. `tools/scenery.py` makes the scenery beside narrow rooms while building, and `runtime/grow.c` does it for menus
   and sub-games while playing.

`config/star-rod.yaml` holds names, entry points and the places where the wide picture steps into the game's code.

## How it is checked

- `star-rod.exe --original` plays exactly like the NES version, and `--interp` runs it in the interpreter instead.
  Both must give the same memory, timing and pictures.
- `tools/explore.py` plays all 327 rooms with random buttons: with `--diff` it makes that comparison, with
  `--wide 426` it looks for crashes, late frames, and differences between the middle of the wide picture and the
  original one.

The console version, and a save state that the tools start from:

```sh
cmake -B build/cmake -G Ninja -DWIN32_GUI=OFF
cmake --build build/cmake
mkdir -p build/play
build/cmake/star-rod.exe --headless --replay tests/replays/stage.txt --frames 1910 --save-at 1906 build/play/stage.state

python tools/explore.py --diff --frames 500        # recompiled code against the interpreter
python tools/explore.py --wide 426 --frames 700    # the wide picture, in every room
python tools/flicker.py                            # does anything vanish for a moment?
python tools/regress.py --diff                     # 29 fixed cases against stored logs and the interpreter
python tools/regress.py --verify                   # every call of a C function in src/ against the original code
python tools/regress.py --play                     # play with the C code, compare the pictures
python tools/explore.py --verify --seeds 1 --frames 400     # the same comparison in all rooms
python tools/live.py                               # can callers still read something a C function leaves out?
python tools/gallery.py build/gallery              # pictures of all rooms, NES beside wide
python tools/asm.py                                # does the disassembly still build the same ROM?
```

## What comes next

| Part | State |
|---|---|
| Playable game, widescreen, 60 FPS, no flicker | done |
| Readable C in place of the generated code (`src/`) | begun, see `tools/progress.py` |
| Rooms, graphics and music as files that can be edited | not started |

Found a room where the scenery looks wrong, or an enemy that behaves strangely? Please open an issue with a screenshot.

The same runtime also drives the [MOTHER Decompilation](https://github.com/abdoOmar01/maternal-decomp), which is
further along.

## Legal

This is a fan project for study and for playing a game you own. It is not connected with Nintendo or HAL Laboratory.
*Kirby's Adventure* and everything in it belong to them.
