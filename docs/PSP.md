# How the PSP version works

Where things are, for whoever wants to change them. The game itself (`src/game`) is Supra's port of the Saturn program; the
PSP's side stands around it.

| | |
|---|---|
| `src/app/main_psp.cpp` | the start, the pace, which pictures are drawn, saves, options, the numbers on Select |
| `src/app/pad_map.h`, `src/app/pause_menu.h` | the buttons; the words of the OPTIONS page |
| `src/app/audio_psp.cpp`, `src/app/cd_stream.h` | sound out; the disc's music on its own thread |
| `src/gfx/renderer_psp.cpp` | the VDP1's polygons and the VDP2's layers on the PSP's graphics chip |
| `src/gfx/direct_list.h` | the race's polygons on their way from the 3D engine to the renderer |
| `src/gfx/lights.h`, `src/gfx/lights_vec.h`, `src/gfx/fade_tag.h` | the cars' lights, in C++ and for the vector unit; the distance fade |
| `src/core/lines.h` | working with the data cache's lines |
| `src/game/m2e_fast.cpp`, `src/game/m2e_vfpu.S` | the 3D engine's hot routines, in C++ and on the vector unit |
| `src/game/pause_more.h` | the fifth item of the game's pause menu |
| `src/snd/scsp.cpp`, `src/snd/lite.cpp` | the sound chip's voices; its effects, simplified |
| `tools/psp/code_order.ld` | in what order the functions lie in the program |
| `tools/psp/vec2c.py` | the vector routines back into C, for tests on a PC |

The fast routines leave the same state as the ported ones: with the longer view and the lights off, both make the same
VDP1 lists, word for word.

## The lights

The Saturn game has no lights, so everything is worked out here from what the game already knows: where each car stands and
where each polygon lies.

1. **The player's car.** `m2e::course_lamps` runs just before the course is drawn. It takes the engine's own matrix for the car,
   so it knows the way from the camera's space to the car's. `m2e::braking` reads the brake pedal (a replay plays it back too);
   for a rival, whether the speed its driver wants is below the one it has.
2. **The polygons.** `draw_record` tests each polygon against that car's light: a wedge ahead of the nose, 80 m long, and a
   small one behind the tail (`Inverse::beyond`). Most are out of reach and cost nothing more.
3. **A small polygon** (up to 26 x 18 dots) gets the light at its four corners. Corners are shared, so each is worked out once.
4. **A larger one** gets its plane, `1/z = a x + b y + c`, in a table beside the VDP1's commands (`lights::Plane`). The
   renderer splits it into a grid of up to 7 x 7 and finds the place, and so the light, at each corner. This is what gives
   the beam its shape on the road, whose polygons are few and big.
5. **The light** itself is `lights::light_at`: two dipped beams that widen and weaken with the way and are cut off above, some
   light that spills to the sides, and the tail lights' red on the road.
6. **Drawing.** A lit polygon uses its daylight texture times the corner's colour, times two (the doubling bit of the
   graphics chip's texture function), so the asphalt can get brighter than the hour allows, in its own colours. The graphics chip's
   dithering is on, for the 16-bit picture.
7. **A rival's headlamps** light the road as one picture of the same beams laid on the ground before the car, under its first
   polygon (`v1_pool`, `lights::g_lamp_before`): what is there times the light, and a little light of its own. Finding every
   polygon's light for every rival cost more than a third of a picture with the cars close together.
8. **The glows** of the lamps are small round textures added to the picture after the car's last polygon
   (`lights::g_lamp_after`), so what stands before the car hides them.

`lights::rival_lit` decides who has the lights on, from the race's number `g_chance` and the car's place in the table. The host
draws the number when a race starts. `lights::g_own_lit` is the player's button.

The table is matched to its command by a hash of the command's words, as the distance fade's is, so a command that the game
writes some other way is simply not lit.

## The scroll screens and the chip's texture cache

A race is a 704-dot display: a scroll screen for the sky, the polygons, and more scroll screens for the instruments. Text drawn
straight to 480 dots would lose columns, so scroll screens are put together at their own size in video memory and come to the
screen through the chip's linear filter.

The chip caches only 8 KB of texture. Copied line by line across its whole width, that buffer is read again for nearly every
dot, and on a real PSP two such copies took most of a picture's time. So:

- it is copied in narrow vertical strips (`wide_close`),
- of the instruments, only the tiles that hold something are cleared and copied (`wide_mark`, `wide_tiles`),
- the sky is laid out once as a plate in video memory and only moved about after that (`Plate`). It is made anew when its map,
  its cells or its colours change.

Select shows what the chip needs: `gpu a picture`, and its share for what lies under the polygons, the polygons, and what lies
over them.

## Where the time goes

A picture has 16.7 ms at 60 a second. What keeps a race near it, beside the fast 3D routines:

- `rate::g_rivals_whole`: the computer's cars take the original's whole step on every second pass and are shown half way and at
  the end of it. The player's car, its pad and the camera run at 60.
- `steady` (`src/game/port.cpp`): the game calls its routines by address, and programs loaded from the disc share addresses. While
  a race runs nothing is loaded, so each address is looked up once.
- **Polygons without VDP1 commands.** The 3D engine writes each polygon of a race into a small record (`direct::Poly`) and the
  depth order as a chain of numbers. The renderer reads those, not commands in the VDP1's memory. Polygons cut at the
  screen's edge or behind the near plane, menus and everything else still come as commands.
- **The chip's own words.** The polygons' list is written word by word into cached memory and called from the main list
  (`GeWords`), instead of a pspgu call and an uncached store for each word.
- **Cache lines.** A line of 64 bytes that is about to be written whole need not be read from memory first: `line_new`
  (`core/lines.h`) says so to the cache. Corners, commands, the sound's sums and page copies use it.
- **Kept textures and palettes** (`v1_use`). If nothing was written where a race's textures lie since the last list, they are
  not looked at again (`v1_quiet_begin`).
- **Lazy voices** (`Scsp::run_begin`). The sound driver acts dozens of times in a field. A voice is worked out only when one of
  its registers is about to change, or at the end, so mostly once a field. The samples are the same.
- **The lamps' light on the vector unit** (`lights_vec.h`, `mv_glow_points`, `mv_glow_rows`), four points at a time. At the start
  each vector routine is tried against the C++ one; if they do not agree, the C++ one stays.
- **The place of the code.** The instruction cache holds 16 KB, far less than the code a race runs in each picture. The linker puts
  the functions in the order of `code_order.ld`, found by trying orders on a trace of races by day and by night.
- When pictures are left out often, the host draws every second one, evenly, until there is time again (`half_control`).

`tests/psp/` holds tests for a PC that need no game data.
