# 3D replay ROM

Draws one frame's polygons on a real DS with exactly the coordinates a game gave them, and captures what the 3D engine really
outputs, to compare pixel by pixel with Maelle. The polygons are from Zelda: Spirit Tracks' opening tunnel, where Maelle draws a
bright line along the ground that a real DS doesn't. Textures aren't replayed, so polygons keep only their vertex colors.

## Running it

Copy `build/maelle-3d.nds` to a flashcart and start it. After a moment it shows the first scene.

| Button | What it does |
|---|---|
| A | Next scene |
| B | Zoom in 4 times, on the spot the scene was made with, or else the first streak if there is one |

| Scene | Drawn with |
|---|---|
| 1 As in the game | The game's anti-aliasing, edge marking and fog |
| 2 Anti-aliasing off | The same without anti-aliasing |
| 3 Only anti-aliasing | No edge marking or fog |
| 4 Black over white | Only the black lining, in front of a plain white wall, with anti-aliasing |

`STREAKS` counts lines at least 4 pixels long and one pixel high that are bright between dark rows. The third line says where the
images were saved: `MAELLE-3D.BIN` in the root of the card, or the save chip it used. If it says `NOT SAVED`, take photos of each scene, zoomed too.

In Maelle on the Wii U it runs too, and falls back to the save chip, so the captures end up in `maelle-3d.sav` next to the ROM, in the same format. It captures once at startup, so choose the renderer before starting it.

## Comparing

`compare.py` needs the same file from Maelle, which is the captures at `0x02200000` in main RAM after 70 frames, in the same format:

```
tests/gpu3d/compare.py maelle-3d.bin <from Maelle> <folder for images>
```

## Building it

```
tests/gpu3d/build.sh <any DS ROM, for the logo> [polygon dump] [marked] [zoom=X,Y]
```

It needs devkitARM and devkitPro's `libfat-gba`. Without a dump, it keeps the current `scene.h`. A dump comes from the Mac harness,
recording each polygon as `gen_scene.py` describes. `marked` also keeps solid polygons whose texture makes them translucent,
such as shadows, drawing them red at alpha 30, so they're drawn after the solid ones as in the game and where they pass the
depth test shows red. `zoom=X,Y` makes B zoom on the 64x48 pixels from there. Pokémon Black 2's door scene was built with
`marked zoom=3,84`; on a DSi it was run from TWiLight, which gives homebrew neither DLDI nor a save chip, so it takes photos.

## How it replays them

A vertex at the origin takes the last row of the position matrix as its clip coordinates, unrounded, so each vertex loads a matrix
with the game's X, Y, Z and W there, under an identity projection. Clipping and everything after then run on the DS as usual. Polygons are drawn separately rather than in strips, with culling off, since the list only has ones that weren't culled.
