# Sega Touring Car Championship for PSP (Supra PSP)

An unofficial PSP port of **Sega Touring Car Championship**, the Sega Saturn version. It is built on
[Supra](https://github.com/danisandoval/Supra), the native PC port by danisandoval, with a new PSP side: picture, sound,
buttons, saves and a lot of speed work.

It is not an emulator. The game's program was ported to C++ in Supra, and here it is compiled for the PSP. The picture is
drawn by the PSP's graphics chip, and the polygons' corners are worked out by its vector unit.

**No game data is included. You need your own copy of the game.**

## What the PSP version has

- The whole game from your own disc image: championship, time attack, menus, music and saves.
- A longer view of the course. Far parts fade in instead of popping up, and the distance adapts to the time that is left.
- An OPTIONS page in the game's own pause menu: buttons, time of day, picture rate, draw distance.
- Dawn, sunset and night on every course.
- **Car lights at night**, yours and your rivals' (below).
- Two button layouts, one with the pedals on L and R.
- Records and options are saved.

## Installing

You need a PSP that runs homebrew.

1. Make a folder in `PSP/GAME` on the memory stick, for example `PSP/GAME/Supra`. Any name works.
2. Put `EBOOT.PBP` from the release in it.
3. Put your disc image in the same folder, as a `.chd` file. Any name works.

The disc is **Sega Touring Car Championship (USA)** for the Saturn. To make a CHD from a `.cue` and `.bin`, use MAME's
`chdman`:

```sh
chdman createcd -i "Sega Touring Car Championship (USA).cue" -o touringcar.chd
```

## Controls

| In a race | TYPE A | TYPE B |
|---|---|---|
| Accelerate | X | R |
| Brake | Square | L |
| Gear up / down | R / L | Circle / Square |
| Your lights, at night | Circle | X |
| View | Triangle | Triangle |
| Steer | D-pad or analog nub | D-pad or analog nub |
| Pause | Start | Start |

In the menus X confirms, and Circle or Square goes back. Select shows the speed, the pictures a second and where the time goes.

Choose the layout in the pause menu, under OPTIONS, or in the main menu's OPTIONS, KEY CONFIG: they are one setting. Holding L
while the game starts also swaps them.

There is no VS RACE and no second player: they need another pad and a split screen.

## The lights

Set **TIME OF DAY** to **NIGHT** in the pause menu's OPTIONS. Then:

- **Your headlights** light the road and whatever stands in the beam, in its own colours: kerbs, grass, walls, other cars.
- **Your rivals' headlights** light the road before them.
- **Tail lights** glow, and yours light the road behind the car red. Brake lights come on with the brake pedal, not when the
  car merely loses speed; a rival's come on when its driver brakes.
- **The button** (Circle in TYPE A, X in TYPE B) switches your own lights only. The choice is saved.
- **Your rivals decide for themselves.** Each has its lights on or off by chance, about two in three on, and the draw is new
  for every race. A car without lights still shows its brake lights.
- In the views from inside the car, the mirror shows the headlights of who follows you.
- The beam is dithered, so it fades out smoothly on the PSP's 16-bit picture.

The original game has none of this. Night costs more time than day, so the draw
distance may be shorter.

How it works is in [docs/PSP.md](docs/PSP.md#the-lights).

## Files it writes

In the game's folder: `supra.sav` (the console's backup memory: records and the game's options), `supra.cfg` (your choices) and,
if the game stops on an error, `supra_error.txt`.

## Building

You need the [pspdev](https://github.com/pspdev/pspdev) toolchain with `PSPDEV` set, CMake 3.25 or newer, Ninja and Python 3.
No game data is needed to build.

```sh
cmake -G Ninja -B build-psp -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_TOOLCHAIN_FILE="$PSPDEV/psp/share/pspdev.cmake"
cmake --build build-psp
```

The result is `build-psp/src/app/EBOOT.PBP`. The first run downloads libchdr.

`README-SUPRA.md` is Supra's own and describes the Windows version. Only the PSP build is looked after here.

## Licence and credits

GPL-3.0, as Supra: see `LICENSE`.

- [Supra](https://github.com/danisandoval/Supra) by danisandoval: the port of the game itself.
- Sega Touring Car Championship is by SEGA.
- [libchdr](https://github.com/rtissera/libchdr) reads the disc image.
- The [pspdev](https://github.com/pspdev) toolchain and its VFPU documentation.
- Made with the help of Claude, Anthropic's AI model, as Supra was.

This is a fan project, not affiliated with or endorsed by SEGA.

## AI usage
This port was made using Claude, but under heavy guidance and testing by me. All the QoL improvements were made/suggested by me.