# PSP Downloader

PSP homebrew that downloads games from `webserver.py` over Wi-Fi, straight
into `ms0:/PSP/GAME/<ID>/` (for example `ULUS10336`: long folder names with
spaces show up as "Corrupted Data" in the XMB). Interrupted downloads resume.
The interface is drawn with the PSP's GPU (GU) and shows each game's icon.

## Wi-Fi or USB

At start the app asks how to go online (`mode=` in `config.txt` can fix it):

- **Wi-Fi**: the PSP's own Wi-Fi, as before.
- **USB cable (internet through a PC)**: the PSP talks to `usbproxy.py` on any
  PC over the cable, and the PC makes the connections to the server. Same app,
  same list and resume, only much faster than the PSP's Wi-Fi.

On the PC (Windows, Linux or macOS, Python 3):

    pip install pyusb libusb-package
    python usbproxy.py              # or: --server 192.168.1.5:8080

- Linux, once: allow the device for your user, then replug the PSP:
  `echo 'SUBSYSTEM=="usb", ATTR{idVendor}=="054c", ATTR{idProduct}=="5044", TAG+="uaccess"' | sudo tee /etc/udev/rules.d/70-pspdl.rules && sudo udevadm control --reload`
- Windows, once: while the app shows "PC found, waiting for usbproxy", run
  [Zadig](https://zadig.akeo.ie), pick "USB ID 054C 5044" (Options > List All
  Devices) and install WinUSB.
- macOS: nothing to set up.

`usbproxy.py` keeps running and serves the PSP each time it is plugged in.
`--server HOST:PORT` sends the PSP's connections somewhere else than its
`config.txt` says (for example the server's LAN address when the PC is at home).

USB mode needs `pspdl_usb.prx` next to `EBOOT.PBP`: a small kernel module
(`usbdrv/`) that makes the PSP a USB device. The app loads it through the
custom firmware's kubridge.

## Build

    ./build-psp.sh        # from the repo root; result in psp-client/dist/

Or by hand in this folder (no Docker build stage):

    docker run --rm -v "$PWD":/src -w /src -u $(id -u):$(id -g) pspdev/pspdev make

## Install on the PSP (custom firmware needed)

Copy `EBOOT.PBP`, `pspdl_usb.prx` and `config.example.txt` (renamed to
`config.txt`) to `ms0:/PSP/GAME/PSPDL/`, then edit `config.txt` (server,
port, password). Your own `config.txt` is git-ignored, so the password never
ends up in the repository.

## Server

    python webserver.py --password SECRET

The PSP only sees finished games in `GAMES/` (folders with an `EBOOT.PBP`).
Endpoints it uses: `/psp/games?start=N&count=M` (pages of the list; `&refresh=1`
rescans), `/psp/files/<folder>`, `/psp/file/<folder>/<path>` (supports `Range`),
`/psp/icon/<folder>` (ICON0 of the EBOOT as 144x80 RGBA, made by the server).

## Controls

UP/DOWN move (hold to scroll) · LEFT/RIGHT page · L/R tabs (All / Not installed /
Installed) · X download (marked or current) · [] mark · SELECT search ·
START menu (saves, sort, download folder, speed test, log) · O clear search / cancel
download · /\ reload

## Saves

START menu > **Saves** opens the save manager (L/R switch tabs):

- **On this PSP**: your saves in `PSP/SAVEDATA`. X backs up the current (or
  marked, []) save to the server, /\ backs up all. Every change is kept as a
  new version on the server (30 per save); unchanged saves are not stored again.
  Green = has a backup.
- **Backups**: X restores a backup; with several versions it asks which one.
- **100% saves**: saves uploaded as ZIP on the server's web page (section
  "Savy"), e.g. 100% saves from GameFAQs. X copies one to the PSP.

Before a save on the PSP is replaced it is backed up first, so nothing is lost.
On the server everything is in `SAVES/` (`--saves-dir`): `backups/<SAVEDIR>/<date>/`
and `library/`. The web page also has ZIP downloads and "find a save" links
(GameFAQs, web search) for each game.

## Logs

- PSP: `pspdl.log` next to the EBOOT (START menu > View log). After every
  download, speed test and on "Send log" the new lines go to the server.
- Server: `psp-server.log` (one line per /psp request: client, range, status,
  bytes sent, time, speed, error) and `psp-client.log` (what the PSP sent),
  both next to `webserver.py`.

After building, check the import table (a broken one gives 0x8002013A):

    python3 check_imports.py pspdl.prx

## Font

`font.h` holds the text and button glyphs as an 8-bit alpha atlas, rendered
from Noto Sans (SIL Open Font License, see `FONT-LICENSE.txt`). It is
committed; to change sizes edit and run `tools/make_font.py` (needs Pillow).
