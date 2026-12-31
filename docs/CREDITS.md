# Credits

This port stands on other people's work. Thank you to:

- **Studio Liverpool**, who made WipEout HD and Fury. This project is not made
  or endorsed by Sony, and has none of the game's data in it.
- **[ps3recomp](https://github.com/sp00nznet/ps3recomp)** by Ned Heller and its
  contributors: the toolkit that turns a PS3 game into native code, and the
  runtime under this one. Our changes to it are in
  [patches/ps3recomp](../patches/ps3recomp), for anyone who can use them.
- **[RPCS3](https://rpcs3.net)**, the PS3 emulator. None of its code is here,
  but it is how we check what the game should look and sound like.

Then there is the management:

- **Jesse Higginson**, Chief AI Wrangler. Directs the project, in the sense of
  making demands and throwing tokens at Claude until the work gets done.
- **Claude**, who does the actual work, and is told "Yes please" a lot.

And the libraries the port is made with:

| | For | Licence |
|---|---|---|
| [SDL](https://libsdl.org) | The window, controllers and sound | Zlib |
| [RmlUi](https://github.com/mikke89/RmlUi) | The menus | MIT |
| [FreeType](https://freetype.org) | The menus' text | FreeType License |
| [glslang](https://github.com/KhronosGroup/glslang), [SPIRV-Tools](https://github.com/KhronosGroup/SPIRV-Tools) | Building the shaders | BSD and others, Apache 2.0 |
| [minimp3](https://github.com/lieff/minimp3) | Playing the music | CC0 |
| [FFmpeg](https://ffmpeg.org), by way of [PPSSPP](https://www.ppsspp.org) | The ATRAC3 sound decoder | LGPL 2.1 |
| [Mbed TLS](https://github.com/Mbed-TLS/mbedtls), [miniz](https://github.com/richgel999/miniz), [stb](https://github.com/nothings/stb) | Reading the game's files | Apache 2.0, MIT, MIT |
| [envytools](https://github.com/envytools/envytools) | How the PS3's graphics memory is laid out | MIT |
| [Atkinson Hyperlegible Next](https://www.brailleinstitute.org/freefont), [Chakra Petch](https://github.com/cadsondemak/Chakra-Petch) | The menus' fonts | OFL 1.1 |
| [AppImage](https://github.com/AppImage/type2-runtime) | The Linux packages | MIT |

Every package has their licences in full, in `THIRD-PARTY-NOTICES.txt`
(`tools/third-party-notices.py` writes it). The game's launcher has a Credits
page too.
