# The Legend of Zelda: A Link to the Past

Widescreen, MSU-1 and the existing seamless-world view are available on the Mods page. World presentation and gameplay hooks remain title code.

Use **Mods > Seamless World > Camera** to set zoom and edit controls. Wheel up, right stick up and = zoom in. Wheel down, right stick down and - zoom out. Reset with middle click, right stick left or number-row 0. Enable **Invert zoom controls** for the previous wheel direction. Indoors, the view shows only the part of the room the game's camera can reach from where you stand, at every zoom level, and zooming out stops there.

Clone recursively and use the engine build entry with the original ROM:

```sh
python snesrecomp/tools/build_game.py --title . --rom /path/to/original.sfc \
  --build-dir /work/build/game --cache /work/cache/snesrecomp
```

Windows uses MinGW, CMake and Ninja. Quick is the development profile; the
engine packager selects the release profile and checks the resulting archive:

```sh
python snesrecomp/tools/package_game.py --title . --rom /path/to/original.sfc \
  --build-dir /work/build/game-release --cache /work/cache/snesrecomp \
  --stage /work/stage/game --output /work/releases/game.zip
```

On Linux use a `.tar.gz` output. See
[the shared build documentation](snesrecomp/docs/TITLE_BUILD.md).
The launcher asks for the original game image. Generated C stays in the build
tree, and the original file is opened read-only. Player builds retain the
counted interpreter fallback. Engine and UI pins identify the shared build,
launcher and packager; there are no private release wrappers.

## License

For this project's code covered by the [PolyForm Noncommercial License](LICENSE),
[PERMISSIONS.md](PERMISSIONS.md) grants standing permission for voluntary
donations, sponsorships, and advertising revenue, including support for broader
development initiatives. Payment must not buy access to the software, games
built with it, or their updates, features, or game content, including early access.

Matthew Stanley has authority from the relevant copyright holders to grant
these permissions for the project's PolyForm-covered code. Third-party
components and code explicitly licensed under other terms retain those terms.

PolyForm Noncommercial 1.0.0. See `LICENSE`. Code in this repo is
original; vendored dependencies under `third_party/` retain their own
licenses.

The *Legend of Zelda: A Link to the Past* ROM and any data extracted
from it are **not** in this repo and are not licensed for
redistribution.

---

<p align="center">
  <sub><b>R.A.I.D. — Retro AI Development</b> · a Discord for AI-assisted retro reverse-engineering, decomp &amp; recomp</sub>
</p>

<p align="center">
  <a href="https://discord.gg/Ad9BwSzctP"><img src=".github/raid-discord.png" alt="Join the Retro AI Development (R.A.I.D.) Discord" width="200"></a>
</p>
