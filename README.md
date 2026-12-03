<p align="center"><img src="icon/icon-wiiu-framed.png" width="256" alt="Maelle icon"></p>

# Maelle
A DS, DSi and GBA emulator for the Wii U, which also runs Game Boy and Game Boy Color games.

It's a Wii U-only fork of [NooDS](https://github.com/Hydr8gon/NooDS) by Hydr8gon, focused on running well on real hardware.

<p align="center"><img src="screenshots/pokemon-black.webp" width="640" alt="Pokémon Black running on a TV and the Wii U GamePad, with the Screen Frame setting on"></p>

### Highlights
- **Fast:** a JIT for both CPUs, and 3D drawn by the Wii U's GPU, in high resolution if you like
- **TV and GamePad:** the top screen on the TV and the bottom one on the GamePad, or both on either, with an optional DSi frame
  around them whose lights work
- **Easy to use:** games listed by their titles and icons, menus you can use by touch, HOME for the pause menu,
  and the right stick as a touch pointer
- **DSi:** the DSi menu, DSi games and DSiWare, with the cameras, microphone and SD card
- **Game Boy and GBA:** with rumble, cartridge clocks and solar sensors
- **Online play** through replacement services for Nintendo WFC
- **Save states** with pictures, **cheats** for DS games, and settings for a single game
- **Save sync** with a real DSi over your home network
- **Forwarders,** which start a game from the Wii U menu

The [full list of what's new compared to NooDS](https://github.com/michyprima/Maelle/wiki/Compared-to-NooDS) is in the wiki.

### Getting started
1. Download `maelle.wuhb` from the [releases](https://github.com/michyprima/Maelle/releases).
2. Put it in `sd:/wiiu/apps/` on your SD card, and your games anywhere on the card.
3. Start Maelle from the Wii U menu and choose a game.

Most DS and GBA games need no setup. DSi mode needs
[files dumped from a DSi](https://github.com/michyprima/Maelle/wiki/DSi-Mode-and-System-Files).

**The [manual](https://github.com/michyprima/Maelle/wiki) explains everything else,** from controls and settings to cheats and
save sync. It also has [hardware notes](https://github.com/michyprima/Maelle/wiki/Hardware-Notes) for emulator and homebrew
developers.

### Beta software
Most games run well, but some may still hang, crash or misbehave, and DSi mode is newer and less tested than DS mode. Try the
steps in [Troubleshooting](https://github.com/michyprima/Maelle/wiki/Troubleshooting) before reporting a bug. In the report,
include the game's name, the ROM's hash (SHA-1 or MD5) and which settings you tried.

### Building
Install [devkitPro](https://devkitpro.org/wiki/Getting_Started) and its `wiiu-dev` and `gba-dev` packages, the latter
for MiGoomba. Clone with `--recursive`, or run `git submodule update --init` after cloning, then run `make -j$(nproc)` in
the project root directory to start building. `./build-wiiu-debug.sh` builds variants for debugging and measuring.

Maelle Sync, the DSi app, also needs devkitPro's `libnds`, `calico`, `default-arm7`, `dswifi`, `libfat-nds` and
`ndstool` packages; build it with `make -C savesync/dsi`. `savesync/README.md` describes how it works and how to test it.

### References
* [GBATEK](https://problemkaputt.de/gbatek.htm) - The main information source for all things DS and GBA
* [GBATEK Addendum](https://melonds.kuribo64.net/board/thread.php?id=13) - A thread that aims to fill the gaps in GBATEK
* [melonDS Blog](https://melonds.kuribo64.net) - Contains posts that detail various 3D quirks
* [DraStic BIOS](https://drive.google.com/file/d/1dl6xgOXc892r43RzkIJKI6nikYIipzoN/view) - Reference for the DS HLE BIOS functions
* [Cult of GBA BIOS](https://github.com/Cult-of-GBA/BIOS) - Reference for the GBA HLE BIOS functions
* [melonDS](https://github.com/melonDS-emu/melonDS) - The base for the DSi DSP's high-level programs and the emulated access point
* [Teakra](https://github.com/wwylele/teakra) - Runs DSP programs that aren't reimplemented
* [FAAD2](https://github.com/knik0/faad2) - Decodes AAC audio for the DSP

### License
Maelle is licensed under the GPL version 3, like NooDS.

---

*Dedicato alla mia nipotina*
