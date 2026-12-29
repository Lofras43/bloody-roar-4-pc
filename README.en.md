# Bloody Roar 4 for PC

[Español](README.md) · **English**

A native Windows port of *Bloody Roar 4* (PlayStation 2, United States, `SLUS-20795`), created by **L53**.

It is not an emulator: the game's code is translated to C++ from **your own disc** and compiled on your own PC.

> [!IMPORTANT]
> There is **nothing of the game here**: no code, no files, no music. You need the `.iso` image of your own disc. Please do not ask for or share copies of the game in this project.

## What it has

- Drawing with the graphics card up to 2560 × 1792, or with the processor
- Fights in **real 16:9**, showing more of the stage to the sides without stretching the bars
- **HD textures**: your PC enlarges letters and textures 4 times with AI, from your disc
- **Online rooms for up to 6**: two fight, the rest watch and the winner stays
- **Replays** of your sessions, jumping straight to each fight
- Keyboard and gamepads that can be changed button by button
- Menu in Spanish and English, a profile with an avatar, filters, brightness and smooth edges

## How to play it

1. Download `BloodyRoar4.zip` from **Releases** and extract it.
2. Open `BloodyRoar4.exe`. Windows may warn about an unknown publisher.
3. In **Install**, choose the `.iso` of your disc.
4. Wait a few minutes. Your PC translates and prepares the game **only once**, with nothing else to install. A bar shows the time left.

It took about 4 minutes on a 12-core PC; with 4 cores we estimate 10 to 15. After that the game opens at once.

**Do not hand out your `game` folder:** it holds the files of your disc and the translated game. To invite somebody, send them the link to this page.

## What you need

- 64-bit Windows 10 or 11 and a processor with AVX2
- A graphics card with OpenGL 3.3 (without one the processor draws)
- About 3 GB free

## Playing online

1. If you are not in the same home, everybody installs Radmin VPN or Tailscale and joins the same network.
2. One goes to **Online > Create a room** and sends the address to the others.
3. The others paste it and press **Join**. Everybody needs the same version.

It uses UDP port 27420.

## Keys during the game

| Key | Does |
|---|---|
| F2 | Resolution |
| F3 | Brightness |
| F4 | Picture filter |
| F5 | FPS counter |
| F6 | HD textures or the original ones |
| F7 | Smooth edges |
| F8 | Next fight, in a replay |
| F11 | Full screen |

The controls are changed in the menu, under **Controls**.

## If something fails

Open an issue and tell what happened, your graphics card and your processor. The file `logs/jugar.err.log` helps a lot. **Look at it before uploading it** and remove your friends' addresses if there are any.

## Building it (only to change something)

On Ubuntu 24.04 or its WSL. The disc is not needed: the result is the same folder that is published.

```bash
sudo apt install clang lld llvm mingw-w64 g++-mingw-w64-x86-64-posix cmake ninja-build python3 python3-pip git zip unzip
./build.sh
```

The result is in `dist/BloodyRoar4.zip`.

## How it works

The details are in [docs/COMO_FUNCIONA.md](docs/COMO_FUNCIONA.md) (in Spanish).

## Credits

- Port, menu, music and film: **L53** (music and film made with Google Flow and Flow Music)
- [PS2Recomp](https://github.com/ran-j/PS2Recomp), by ran-j and contributors (GPL-3.0), in `third_party/`, with many changes
- [BT3-Recomp](https://github.com/z3xox/BT3-Recomp), a reference for the online mode and for drawing with the graphics card
- [Real-ESRGAN](https://github.com/xinntao/Real-ESRGAN), by Xintao Wang (BSD-3), for the HD textures
- [paraLLEl-GS](https://github.com/Arntzen-Software/parallel-gs), [raylib](https://github.com/raysan5/raylib), FFmpeg and the Saira typeface (OFL)

## License and legal notice

The code is under the [GPL-3.0](LICENSE). A non-profit fan project with no relation to the owners of the game. *Bloody Roar* and all of its content belong to their respective owners.
