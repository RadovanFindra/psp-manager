# PSP Downloader

PSP homebrew that downloads games from `webserver.py` over Wi-Fi, straight
into `ms0:/PSP/GAME/<Name>_<ID>/`. Interrupted downloads resume.

## Build

    docker run --rm -v "$PWD":/src -w /src -u $(id -u):$(id -g) pspdev/pspdev make

## Install on the PSP (custom firmware needed)

Copy `EBOOT.PBP` and `config.txt` to `ms0:/PSP/GAME/PSPDL/`, then edit
`config.txt` (server IP, port, password).

## Server

    python webserver.py --password SECRET

The PSP only sees finished games in `GAMES/` (folders with an `EBOOT.PBP`).
Endpoints it uses: `/psp/games`, `/psp/files/<folder>`, `/psp/file/<folder>/<path>`.

## Controls

UP/DOWN, L/R page · X download · [] mark several · /\ reload · O cancel · START exit
