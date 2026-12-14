"""Game download / unpack pipeline and games DB, shared by the GUI and the web server.

Nothing here touches Tk, so it also runs on a headless server.
"""
import csv
import os
import re
import shutil
import subprocess
import sys

import requests

from common import BASE_DIR, connect, table_exists

UNPACK_SCRIPT = os.path.join(BASE_DIR, "unpack.py")
PC_GAMES_DIR = os.path.join(BASE_DIR, "GAMES")  # games prepared on the PC / server
GAME_LISTS_DIR = os.path.join(BASE_DIR, "important_files")
CHUNK_SIZE = 1024 * 1024


def game_info(db_id):
    """(link, name, game_id, folder_name) for a games-table ID."""
    with connect() as conn:
        row = conn.execute("SELECT Link, Name, Game_ID FROM games WHERE ID=?", (db_id,)).fetchone()
    if not row:
        raise ValueError(f"Game {db_id} not in database")
    link, name, game_id = row
    clean_name = re.sub(r'[<>:"/\\|?*]', "", name)
    folder = f"{clean_name}_{game_id}"
    return link.split("\n")[0], name, game_id, folder


def is_installed(dest_root, folder):
    return os.path.isfile(os.path.join(dest_root, folder, "EBOOT.PBP"))


def download_pkg(url, pkg_path, report):
    with requests.get(url, stream=True, timeout=30) as response:
        response.raise_for_status()
        size = int(response.headers.get("content-length", 0))
        written = 0
        with open(pkg_path, "wb") as f:
            for chunk in response.iter_content(chunk_size=CHUNK_SIZE):
                f.write(chunk)
                written += len(chunk)
                if size:
                    report("Downloading", 100 * written / size)


def install_game(db_id, dest_root, report, work_dir=BASE_DIR, quiet=False):
    """Download, unpack and copy one game to dest_root/<Name>_<GameID>/.

    work_dir holds game.pkg and temp/ while working. The game folder only
    appears once complete (copied as .part, then renamed).
    """
    link, _name, game_id, folder = game_info(db_id)
    pkg_path = os.path.join(work_dir, "game.pkg")
    temp_dir = os.path.join(work_dir, "temp")
    os.makedirs(work_dir, exist_ok=True)

    download_pkg(link, pkg_path, report)

    report("Unpacking", None)
    if os.path.exists(temp_dir):
        shutil.rmtree(temp_dir)
    subprocess.run([sys.executable, UNPACK_SCRIPT, pkg_path, "--content", temp_dir],
                   check=True, cwd=BASE_DIR,
                   stdout=subprocess.DEVNULL if quiet else None)

    report("Copying", None)
    unpacked = [f for f in os.listdir(temp_dir) if f.startswith(game_id)]
    if not unpacked:
        raise RuntimeError(f"Unpacked folder for {game_id} not found")
    content = os.path.join(temp_dir, unpacked[0], "USRDIR", "CONTENT")
    dest = os.path.join(dest_root, folder)
    part = dest + ".part"
    shutil.copytree(content, part, dirs_exist_ok=True)
    if os.path.exists(dest):
        shutil.copytree(part, dest, dirs_exist_ok=True)
        shutil.rmtree(part)
    else:
        os.rename(part, dest)
    return dest


def cleanup_work_dir(work_dir):
    for path in (os.path.join(work_dir, "game.pkg"), os.path.join(work_dir, "temp")):
        if os.path.isdir(path):
            shutil.rmtree(path, ignore_errors=True)
        elif os.path.exists(path):
            os.remove(path)


def game_lists():
    """The .tsv game lists that build_database can import."""
    return sorted(f for f in os.listdir(GAME_LISTS_DIR) if f.endswith(".tsv"))


def build_database(file_name):
    if table_exists("games"):
        return "Database already exists, drop it first"
    with open(os.path.join(BASE_DIR, file_name), "rb") as f:
        raw = f.read()
    try:
        text = raw.decode("utf-8")
    except UnicodeDecodeError:
        text = raw.decode("cp1252")  # some of the lists are not UTF-8
    reader = csv.reader(text.splitlines(), delimiter="\t")
    next(reader)  # header
    rows = [(r[0], r[1], r[2],
             r[3].replace("http://zeusXXXX", "http://zeus.dl.playstation.net/cdn/"),
             r[4], r[3].split("/")[3].replace("_00", ""))
            for r in reader
            # skip placeholder rows ("-") and anything without a usable link
            if len(r) >= 5 and r[3].startswith("http") and len(r[3].split("/")) > 4]
    with connect() as conn:
        conn.execute("""
            CREATE TABLE IF NOT EXISTS games (
                ID INTEGER PRIMARY KEY,
                Name TEXT,
                Type TEXT,
                Region TEXT,
                Link TEXT,
                Size INTEGER,
                Game_ID TEXT
            )""")
        conn.executemany(
            "INSERT INTO games (Name, Type, Region, Link, Size, Game_ID) VALUES (?, ?, ?, ?, ?, ?)",
            rows)
        conn.commit()
    return f"Database built ({len(rows)} games)"
