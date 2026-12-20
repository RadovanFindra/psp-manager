"""Web interface for downloading PSP games on a (headless) server.

    python webserver.py [--host 0.0.0.0] [--port 8080] [--password SECRET] [--games-dir DIR]

Open http://<server>:8080 in a browser. Games are downloaded one at a time
into --games-dir (default GAMES/) and can be fetched as a zip that unpacks
straight onto the SD card (PSP/GAME/<Name>_<ID>/).
"""
import argparse
import base64
import collections
import hmac
import json
import logging
import os
import socket
import struct
import time
import zlib
import shutil
import threading
import traceback
import urllib.parse
import zipfile
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from common import DATA_DIR, connect, drop_table, table_exists
from savestore import MAX_UPLOAD, SaveStore, save_info
from umdstore import UmdStore
from installer import (build_database, cleanup_work_dir, game_info, game_lists,
                       install_game, is_installed)

WORK_DIR = os.path.join(DATA_DIR, ".work")
LOG_DIR = os.environ.get("PSP_LOG_DIR") or DATA_DIR
os.makedirs(LOG_DIR, exist_ok=True)
PSP_SERVER_LOG = os.path.join(LOG_DIR, "psp-server.log")   # every /psp request
PSP_CLIENT_LOG = os.path.join(LOG_DIR, "psp-client.log")   # logs uploaded by the PSP app

psp_log = logging.getLogger("psp")
psp_log.setLevel(logging.INFO)
psp_log.propagate = False
for _h in (logging.FileHandler(PSP_SERVER_LOG), logging.StreamHandler()):
    _h.setFormatter(logging.Formatter("%(asctime)s %(message)s", "%Y-%m-%d %H:%M:%S"))
    psp_log.addHandler(_h)

SPEEDTEST_MAX = 64 * 2**20
MAX_SPAN = 16 * 2**20       # largest piece of a UMD dump accepted in one request


class DownloadQueue:
    """Downloads queued games one by one in a background thread."""

    def __init__(self, games_dir):
        self.games_dir = games_dir
        self.lock = threading.Lock()
        self.wakeup = threading.Event()
        self.pending = collections.deque()  # db ids
        self.jobs = {}  # db id -> {"name", "status", "progress", "error"}
        threading.Thread(target=self._run, daemon=True).start()

    def add(self, db_ids):
        added = 0
        with self.lock:
            for db_id in db_ids:
                job = self.jobs.get(db_id)
                if job and job["status"] in ("queued", "Downloading", "Unpacking", "Copying"):
                    continue
                try:
                    _link, name, _gid, folder = game_info(db_id)
                except ValueError:
                    continue
                if is_installed(self.games_dir, folder):
                    continue
                self.jobs[db_id] = {"name": name, "status": "queued", "progress": None, "error": None}
                self.pending.append(db_id)
                added += 1
        self.wakeup.set()
        return added

    def clear_pending(self):
        with self.lock:
            for db_id in self.pending:
                self.jobs.pop(db_id, None)
            self.pending.clear()

    def clear_finished(self):
        with self.lock:
            for db_id in [i for i, j in self.jobs.items() if j["status"] in ("done", "error")]:
                del self.jobs[db_id]

    def snapshot(self):
        with self.lock:
            return [{"id": i, **j} for i, j in self.jobs.items()]

    def _run(self):
        while True:
            self.wakeup.wait()
            with self.lock:
                if not self.pending:
                    self.wakeup.clear()
                    continue
                db_id = self.pending.popleft()
                job = self.jobs[db_id]

            def report(stage, percent, job=job):
                job["status"], job["progress"] = stage, percent

            try:
                report("Downloading", 0)
                install_game(db_id, self.games_dir, report, work_dir=WORK_DIR, quiet=True)
                job["status"], job["progress"] = "done", 100
            except Exception as e:
                traceback.print_exc()
                job["status"], job["error"] = "error", str(e)
            finally:
                cleanup_work_dir(WORK_DIR)


def installed_games(games_dir):
    games = []
    if os.path.isdir(games_dir):
        for folder in sorted(os.listdir(games_dir)):
            path = os.path.join(games_dir, folder)
            if os.path.isdir(path) and not folder.endswith(".part"):
                size = sum(os.path.getsize(os.path.join(path, f)) for f in os.listdir(path))
                games.append({"folder": folder, "size_mb": round(size / 2**20)})
    return games


def safe_game_path(games_dir, rel):
    """Absolute path of rel inside games_dir, or None if it escapes or is hidden/partial."""
    parts = rel.split("/")
    if not rel or any(p in ("", ".", "..") or p.startswith(".") for p in parts) \
            or parts[0].endswith(".part"):
        return None
    path = os.path.realpath(os.path.join(games_dir, *parts))
    root = os.path.realpath(games_dir)
    return path if path.startswith(root + os.sep) else None


def psp_file_list(games_dir, folder):
    """[(relative path with '/', bytes)] of every file in one game folder, or None."""
    src = safe_game_path(games_dir, folder)
    if not src or "/" in folder or not os.path.isdir(src):
        return None
    files = []
    for dirpath, dirnames, filenames in os.walk(src):
        dirnames.sort()
        for name in sorted(filenames):
            full = os.path.join(dirpath, name)
            files.append((os.path.relpath(full, src).replace(os.sep, "/"), os.path.getsize(full)))
    return files


_psp_cache = {}            # folder -> (stat key, total bytes or None if not a finished game)
_psp_snapshot = []         # last full list, so the PSP's later pages match its first one
_psp_lock = threading.Lock()


def _folder_key(path):
    """Changes when a game folder is added/renamed or its EBOOT.PBP is rewritten."""
    st = os.stat(path)
    try:
        eb = os.stat(os.path.join(path, "EBOOT.PBP"))
        return st.st_mtime_ns, eb.st_mtime_ns, eb.st_size
    except OSError:
        return st.st_mtime_ns, None, None


def psp_game_list(games_dir, refresh=False):
    """[(folder, total bytes)] of finished games, for the PSP client.

    Walking every file of every game is slow, so sizes are cached per folder
    and only new or changed folders are walked again."""
    games, seen = [], set()
    with _psp_lock:
        if refresh:
            _psp_cache.clear()
        if os.path.isdir(games_dir):
            for entry in sorted(os.scandir(games_dir), key=lambda e: e.name):
                if not entry.is_dir() or not safe_game_path(games_dir, entry.name):
                    continue
                try:
                    key = _folder_key(entry.path)
                except OSError:
                    continue
                seen.add(entry.name)
                cached = _psp_cache.get(entry.name)
                if not cached or cached[0] != key:
                    files = psp_file_list(games_dir, entry.name)
                    size = (sum(size for _, size in files)
                            if files and any(rel == "EBOOT.PBP" for rel, _ in files) else None)
                    cached = _psp_cache[entry.name] = (key, size)
                if cached[1] is not None:
                    games.append((entry.name, cached[1]))
        for name in set(_psp_cache) - seen:
            del _psp_cache[name]
        _psp_snapshot[:] = games
    return games


ICON_W, ICON_H = 144, 80   # XMB icon size; the PSP gets raw RGBA in this size
_icon_cache = {}           # (folder, stat key) -> RGBA bytes or None
_icon_lock = threading.Lock()


def _png_rgba(png):
    """Decode a non-interlaced 8-bit PNG (gray, RGB, palette, gray+alpha, RGBA)
    to (width, height, RGBA bytes). Plain Python: ICON0 images are tiny."""
    if png[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("not a PNG")
    pos, idat, palette, trns = 8, [], None, None
    while pos + 8 <= len(png):
        length, kind = struct.unpack(">I4s", png[pos:pos + 8])
        data = png[pos + 8:pos + 8 + length]
        pos += 12 + length
        if kind == b"IHDR":
            w, h, depth, ctype, _, _, interlace = struct.unpack(">IIBBBBB", data)
        elif kind == b"PLTE":
            palette = data
        elif kind == b"tRNS":
            trns = data
        elif kind == b"IDAT":
            idat.append(data)
        elif kind == b"IEND":
            break
    if depth != 8 or interlace:
        raise ValueError(f"unsupported PNG (depth {depth}, interlace {interlace})")
    channels = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ctype]
    raw = zlib.decompress(b"".join(idat))
    stride = w * channels
    out, prev = bytearray(), bytearray(stride)
    for y in range(h):
        ftype = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a = line[i - channels] if i >= channels else 0
            b = prev[i]
            c = prev[i - channels] if i >= channels else 0
            if ftype == 1:
                line[i] = (line[i] + a) & 255
            elif ftype == 2:
                line[i] = (line[i] + b) & 255
            elif ftype == 3:
                line[i] = (line[i] + ((a + b) >> 1)) & 255
            elif ftype == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        out += line
        prev = line
    rgba = bytearray(w * h * 4)
    for i in range(w * h):
        px = out[i * channels:(i + 1) * channels]
        if ctype == 6:
            rgba[i * 4:i * 4 + 4] = px
        elif ctype == 2:
            rgba[i * 4:i * 4 + 4] = bytes(px) + b"\xff"
        elif ctype == 3:
            k = px[0]
            alpha = trns[k] if trns and k < len(trns) else 255
            rgba[i * 4:i * 4 + 4] = palette[k * 3:k * 3 + 3] + bytes([alpha])
        elif ctype == 0:
            rgba[i * 4:i * 4 + 4] = bytes([px[0]] * 3) + b"\xff"
        else:  # 4: gray + alpha
            rgba[i * 4:i * 4 + 4] = bytes([px[0]] * 3) + bytes([px[1]])
    return w, h, bytes(rgba)


def _resize_rgba(w, h, rgba, nw, nh):
    """Nearest-neighbour resize; ICON0 is normally already 144x80."""
    if (w, h) == (nw, nh):
        return rgba
    out = bytearray(nw * nh * 4)
    for y in range(nh):
        sy = y * h // nh
        for x in range(nw):
            sx = x * w // nw
            out[(y * nw + x) * 4:(y * nw + x) * 4 + 4] = rgba[(sy * w + sx) * 4:(sy * w + sx) * 4 + 4]
    return bytes(out)


def psp_icon(games_dir, folder):
    """ICON0.PNG of a game's EBOOT.PBP as ICON_W x ICON_H RGBA, or None."""
    src = safe_game_path(games_dir, folder)
    if not src or "/" in folder:
        return None
    eboot = os.path.join(src, "EBOOT.PBP")
    try:
        st = os.stat(eboot)
    except OSError:
        return None
    key = (folder, st.st_mtime_ns, st.st_size)
    with _icon_lock:
        if key in _icon_cache:
            return _icon_cache[key]
    icon = None
    try:
        with open(eboot, "rb") as f:
            head = f.read(40)
            if head[:4] == b"\0PBP":
                offsets = struct.unpack("<8I", head[8:40])   # sfo, icon0, icon1, ...
                if offsets[2] > offsets[1]:
                    f.seek(offsets[1])
                    w, h, rgba = _png_rgba(f.read(offsets[2] - offsets[1]))
                    icon = _resize_rgba(w, h, rgba, ICON_W, ICON_H)
    except (OSError, ValueError, KeyError, zlib.error, struct.error) as e:
        psp_log.info(f"icon {folder}: {type(e).__name__}: {e}")
    with _icon_lock:
        if len(_icon_cache) > 2000:
            _icon_cache.clear()
        _icon_cache[key] = icon
    return icon


def psp_save_icon(store, rel):
    """ICON0.PNG of a save folder as ICON_W x ICON_H RGBA, or None."""
    folder = store.save_folder(rel)
    png = os.path.join(folder, "ICON0.PNG") if folder else None
    try:
        st = os.stat(png)
    except (OSError, TypeError):
        return None
    key = ("save", png, st.st_mtime_ns, st.st_size)
    with _icon_lock:
        if key in _icon_cache:
            return _icon_cache[key]
    icon = None
    try:
        with open(png, "rb") as f:
            w, h, rgba = _png_rgba(f.read(2 * 2**20))
        icon = _resize_rgba(w, h, rgba, ICON_W, ICON_H)
    except (OSError, ValueError, KeyError, zlib.error, struct.error) as e:
        psp_log.info(f"save icon {rel}: {type(e).__name__}: {e}")
    with _icon_lock:
        _icon_cache[key] = icon
    return icon


def psp_save_list(store):
    """One line per save for the PSP: B = backup (latest version), L = library."""
    lines = []
    for kind, items in (("B", store.backups()), ("L", store.library())):
        for s in items:
            versions = len(s.get("versions", [])) or 1
            lines.append("\t".join(str(v) for v in (
                kind, s["path"], s["dir"], s["game_id"], versions, s["stamp"], s["size"],
                s["title"], s["save_title"], s["detail"], s.get("note", ""))) + "\n")
    return "".join(lines)


def psp_game_page(games_dir, start, count, refresh=False):
    """(total, [(folder, bytes)]) for one page. Page 0 rescans; later pages
    come from the same snapshot so the list cannot shift while paging."""
    if start == 0 or not _psp_snapshot:
        psp_game_list(games_dir, refresh)
    with _psp_lock:
        return len(_psp_snapshot), _psp_snapshot[start:start + count]


def search_games(query, games_dir):
    if not table_exists("games"):
        return []
    with connect() as conn:
        rows = conn.execute(
            "SELECT ID, Name, Region, Size, Game_ID FROM games WHERE Name LIKE ? ORDER BY Name",
            ("%" + query + "%",)).fetchall()
    installed = {g["folder"].rsplit("_", 1)[-1] for g in installed_games(games_dir)}
    return [{"id": r[0], "name": r[1], "region": r[2], "size_mb": r[3], "game_id": r[4],
             "installed": r[4] in installed} for r in rows]


def all_game_ids():
    with connect() as conn:
        return [r[0] for r in conn.execute("SELECT ID FROM games ORDER BY Name")]


def make_handler(queue, games_dir, password, store, umd):
    class Handler(BaseHTTPRequestHandler):
        timeout = 120  # a vanished PSP must not hold a thread forever

        def log_message(self, fmt, *args):
            pass  # status polling would flood the log

        def client(self):
            """Real client address; behind Caddy it is in X-Forwarded-For."""
            fwd = self.headers.get("X-Forwarded-For", "")
            return fwd.split(",")[0].strip() if fwd else self.client_address[0]

        def plog(self, status, sent=None, total=None, start=None, note=""):
            """One line per /psp request in psp-server.log."""
            parts = [self.client(), self.command, urllib.parse.unquote(self.path), str(status)]
            rng = self.headers.get("Range")
            if rng:
                parts.append(rng)
            if sent is not None:
                parts.append(f"sent={sent}" + (f"/{total}" if total is not None else ""))
            if start is not None:
                secs = time.monotonic() - start
                parts.append(f"{secs:.1f}s")
                if sent and secs > 0:
                    parts.append(f"{sent / secs / 1024:.0f}KB/s")
            if note:
                parts.append(note)
            psp_log.info(" ".join(parts))

        # ----- helpers -----
        def authorized(self):
            if not password:
                return True
            header = self.headers.get("Authorization", "")
            if header.startswith("Basic "):
                try:
                    _user, _, pw = base64.b64decode(header[6:]).decode().partition(":")
                except ValueError:
                    return False
                return hmac.compare_digest(pw, password)
            return False

        def send_json(self, data, status=200):
            body = json.dumps(data).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def read_json(self):
            length = int(self.headers.get("Content-Length", 0))
            return json.loads(self.rfile.read(length) or b"{}")

        def guard(self):
            if self.authorized():
                return True
            if self.path.startswith("/psp/"):
                self.plog(401, note="wrong or missing password")
            self.send_response(401)
            self.send_header("WWW-Authenticate", 'Basic realm="PSP Manager"')
            self.end_headers()
            return False

        # ----- routes -----
        def do_GET(self):
            if not self.guard():
                return
            url = urllib.parse.urlparse(self.path)
            params = urllib.parse.parse_qs(url.query)
            if url.path == "/":
                body = PAGE.encode()
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            elif url.path == "/api/games":
                self.send_json(search_games(params.get("q", [""])[0], games_dir))
            elif url.path == "/api/status":
                usage = shutil.disk_usage(games_dir)
                self.send_json({
                    "db_built": table_exists("games"),
                    "lists": game_lists(),
                    "jobs": queue.snapshot(),
                    "installed": installed_games(games_dir),
                    "free_gb": round(usage.free / 2**30, 1),
                })
            elif url.path == "/psp/speedtest":
                self.send_speedtest(params)
            elif url.path == "/psp/games":
                refresh = params.get("refresh", ["0"])[0] == "1"
                if "start" in params:          # paged: "#total\t<n>" line, then the page
                    try:
                        start = max(0, int(params["start"][0]))
                        count = max(1, min(1000, int(params.get("count", ["100"])[0])))
                    except ValueError:
                        return self.send_error(400)
                    t0 = time.monotonic()
                    total, page = psp_game_page(games_dir, start, count, refresh)
                    self.send_text(f"#total\t{total}\n" + "".join(f"{f}\t{size}\n" for f, size in page))
                    self.plog(200, start=t0, note=f"{len(page)} of {total} games")
                else:
                    games = psp_game_list(games_dir, refresh)
                    self.send_text("".join(f"{f}\t{size}\n" for f, size in games))
                    self.plog(200, note=f"{len(games)} games")
            elif url.path.startswith("/psp/icon/"):
                icon = psp_icon(games_dir, urllib.parse.unquote(url.path[len("/psp/icon/"):]))
                if icon is None:
                    return self.send_error(404)   # not logged: games without icons are normal
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(len(icon)))
                self.send_header("X-Icon-Size", f"{ICON_W}x{ICON_H}")
                self.end_headers()
                self.wfile.write(icon)
            elif url.path.startswith("/psp/files/"):
                files = psp_file_list(games_dir, urllib.parse.unquote(url.path[len("/psp/files/"):]))
                if files is None:
                    self.plog(404)
                    return self.send_error(404)
                self.send_text("".join(f"{rel}\t{size}\n" for rel, size in files))
                self.plog(200, note=f"{len(files)} files")
            elif url.path.startswith("/psp/file/"):
                self.send_file(urllib.parse.unquote(url.path[len("/psp/file/"):]))
            elif url.path.startswith("/psp/saves/"):
                self.saves_get(urllib.parse.unquote(url.path[len("/psp/saves/"):]))
            elif url.path.startswith("/psp/umd/"):
                self.umd_get(urllib.parse.unquote(url.path[len("/psp/umd/"):]), params)
            elif url.path == "/api/saves":
                self.send_json({"backups": store.backups(), "library": store.library()})
            elif url.path == "/api/umd":
                self.send_json({"dumps": umd.dumps(), "uploads": umd.uploads(),
                                "auto_cso": umd.auto_cso})
            elif url.path.startswith("/download-iso/"):
                name = urllib.parse.unquote(url.path[len("/download-iso/"):])
                self.send_file(name, umd.dump_path)
            elif url.path.startswith("/download-save/"):
                self.send_save_zip(urllib.parse.unquote(url.path[len("/download-save/"):]))
            elif url.path.startswith("/download/"):
                self.send_zip(urllib.parse.unquote(url.path[len("/download/"):]))
            else:
                self.send_error(404)

        def do_POST(self):
            if not self.guard():
                return
            if self.path == "/psp/log":
                return self.receive_psp_log()
            if self.path.startswith("/psp/saves/"):
                return self.saves_post(urllib.parse.unquote(self.path[len("/psp/saves/"):]))
            if self.path.startswith("/psp/umd/"):
                url = urllib.parse.urlparse(self.path)
                return self.umd_post(urllib.parse.unquote(url.path[len("/psp/umd/"):]),
                                     urllib.parse.parse_qs(url.query))
            if self.path.startswith("/api/saves/upload"):
                return self.saves_upload()
            try:
                data = self.read_json()
            except ValueError:
                return self.send_error(400)
            path = self.path
            if path == "/api/queue":
                ids = all_game_ids() if data.get("all") else [int(i) for i in data.get("ids", [])]
                self.send_json({"added": queue.add(ids)})
            elif path == "/api/queue/clear":
                queue.clear_pending()
                queue.clear_finished()
                self.send_json({"ok": True})
            elif path == "/api/db/build":
                name = data.get("list", "")
                if name not in game_lists():
                    return self.send_json({"message": "Unknown list"}, 400)
                self.send_json({"message": build_database(os.path.join("important_files", name))})
            elif path == "/api/db/drop":
                drop_table("games")
                self.send_json({"message": "Database dropped"})
            elif path == "/api/saves/delete":
                try:
                    store.delete(data.get("path", ""))
                except ValueError as e:
                    return self.send_json({"message": str(e)}, 404)
                self.send_json({"message": "Deleted"})
            elif path == "/api/umd/delete":
                try:
                    if data.get("token"):
                        umd.cancel(data["token"])      # an unfinished upload
                    else:
                        umd.delete(data.get("name", ""))
                except ValueError as e:
                    return self.send_json({"message": str(e)}, 404)
                self.send_json({"message": "Deleted"})
            elif path == "/api/umd/compress":
                try:
                    queued = umd.compress(data.get("name", ""), replace=bool(data.get("replace")))
                except ValueError as e:
                    return self.send_json({"message": str(e)}, 404)
                self.send_json({"message": "Compressing" if queued else "Already queued"})
            else:
                self.send_error(404)

        def send_text(self, text):
            body = text.encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/plain; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def send_file(self, rel, resolve=None):
            """One game (or save) file for the PSP client. Supports "Range: bytes=N-"
            and "bytes=N-M" (the PSP fetches big files in pieces)."""
            t0 = time.monotonic()
            path = resolve(rel) if resolve else safe_game_path(games_dir, rel)
            if not path or not os.path.isfile(path):
                self.plog(404)
                return self.send_error(404)
            size = os.path.getsize(path)
            start, end = 0, size - 1
            rng = self.headers.get("Range", "")
            partial = False
            if rng.startswith("bytes="):
                first, _, last = rng[6:].partition("-")
                if first.isdigit() and (last == "" or last.isdigit()):
                    start = int(first)
                    end = min(int(last), size - 1) if last else size - 1
                    partial = True
                    if start >= size or start > end:
                        self.plog(416, note=f"size={size}")
                        self.send_response(416)
                        self.send_header("Content-Range", f"bytes */{size}")
                        self.end_headers()
                        return
            count = end - start + 1
            status = 206 if partial else 200
            self.send_response(status)
            if partial:
                self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(count))
            self.end_headers()
            sent, note = 0, ""
            with open(path, "rb") as f:
                try:
                    self.wfile.flush()
                    while sent < count:
                        # sendfile: the kernel copies file -> socket, no Python loop
                        n = self.connection.sendfile(f, offset=start + sent, count=min(256 * 1024, count - sent))
                        if n <= 0:
                            break
                        sent += n
                except (OSError, socket.timeout) as e:
                    note = f"ERROR {type(e).__name__}: {e}"   # PSP cancelled or lost Wi-Fi
            self.plog(status, sent, count, t0, note or ("ok" if sent == count else "short"))

        def send_speedtest(self, params):
            """N bytes from memory: tests the network without the disk."""
            t0 = time.monotonic()
            try:
                total = max(0, min(SPEEDTEST_MAX, int(params.get("bytes", [str(8 * 2**20)])[0])))
            except ValueError:
                return self.send_error(400)
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(total))
            self.end_headers()
            block, sent, note = bytes(64 * 1024), 0, "ok"
            try:
                while sent < total:
                    n = min(len(block), total - sent)
                    self.wfile.write(block[:n])
                    sent += n
                self.wfile.flush()
            except (OSError, socket.timeout) as e:
                note = f"ERROR {type(e).__name__}: {e}"
            self.plog(200, sent, total, t0, note)

        def receive_psp_log(self):
            """The PSP app uploads its log lines; append them to psp-client.log."""
            length = int(self.headers.get("Content-Length", 0) or 0)
            if length > 2**20:
                self.plog(413)
                return self.send_error(413)
            body = self.rfile.read(length).decode("utf-8", "replace")
            stamp = time.strftime("%Y-%m-%d %H:%M:%S")
            with open(PSP_CLIENT_LOG, "a", encoding="utf-8") as f:
                f.write(f"=== {stamp} from {self.client()} ===\n{body}")
                if body and not body.endswith("\n"):
                    f.write("\n")
            self.plog(200, note=f"log {body.count(chr(10))} lines")
            self.send_text("ok\n")

        # ----- saves -----
        def read_body(self, limit):
            length = int(self.headers.get("Content-Length", 0) or 0)
            if length > limit:
                raise ValueError("too big")
            return self.rfile.read(length)

        def saves_get(self, rest):
            if rest == "list":
                text = psp_save_list(store)
                self.send_text(text)
                self.plog(200, note=f"{text.count(chr(10))} saves")
            elif rest.startswith("versions/"):
                save_dir = rest[len("versions/"):]
                lines = []
                for stamp in store.versions(save_dir):
                    info = store.save_folder(f"backups/{save_dir}/{stamp}")
                    i = save_info(info, save_dir)
                    lines.append(f"{stamp}\t{i['size']}\t{i['detail']}\n")
                self.send_text("".join(lines))
                self.plog(200, note=f"{len(lines)} versions")
            elif rest.startswith("files/"):
                files = store.files(rest[len("files/"):])
                if files is None:
                    self.plog(404)
                    return self.send_error(404)
                self.send_text("".join(f"{rel}\t{size}\n" for rel, size in files))
                self.plog(200, note=f"{len(files)} files")
            elif rest.startswith("file/"):
                rel = rest[len("file/"):]
                # only files inside a save version: backups/<dir>/<stamp>/... or library/<id>/<dir>/...
                ok = len(rel.split("/")) >= 4
                self.send_file(rel, lambda r: store.path(r) if ok else None)
            elif rest.startswith("icon/"):
                icon = psp_save_icon(store, rest[len("icon/"):])
                if icon is None:
                    return self.send_error(404)
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(len(icon)))
                self.end_headers()
                self.wfile.write(icon)
            else:
                self.send_error(404)

        def saves_post(self, rest):
            """Backup upload from the PSP: begin/<dir>, put/<token>/<file>, commit/<token>."""
            try:
                if rest.startswith("begin/"):
                    token = store.begin(rest[len("begin/"):])
                    self.read_body(0)
                    self.send_text(token + "\n")
                    self.plog(200, note=f"backup of {rest[6:]} started")
                elif rest.startswith("put/"):
                    token, _, rel = rest[len("put/"):].partition("/")
                    store.put(token, rel, self.read_body(64 * 2**20))
                    self.send_text("ok\n")
                elif rest.startswith("commit/"):
                    result, stamp = store.commit(rest[len("commit/"):])
                    self.send_text(f"{result}\t{stamp}\n")
                    self.plog(200, note=f"backup {result} {stamp}")
                else:
                    self.send_error(404)
            except ValueError as e:
                self.plog(400, note=str(e))
                self.send_error(400, str(e))

        # ----- UMD dumps -----
        def umd_get(self, rest, params):
            """What the PSP asks about dumps: list, file/<name> and
            status/<disc id>?size=N -> "<bytes we have>\t<finished dumps>"."""
            if rest == "list":
                dumps = umd.dumps()
                self.send_text("".join(f"{d['name']}\t{d['size']}\t{d['title']}\n" for d in dumps))
                self.plog(200, note=f"{len(dumps)} dumps")
            elif rest.startswith("file/"):
                self.send_file(rest[len("file/"):], umd.dump_path)
            elif rest.startswith("status/"):
                try:
                    size = int(params.get("size", ["0"])[0])
                    got, dumps = umd.status(rest[len("status/"):], size)
                except ValueError as e:
                    self.plog(400, note=str(e))
                    return self.send_error(400, str(e))
                self.send_text(f"{got}\t{dumps}\n")
                self.plog(200, note=f"{got} bytes here, {dumps} dumps")
            else:
                self.send_error(404)

        def umd_post(self, rest, params):
            """A dump arriving from the PSP: begin/<disc id>, put/<token>,
            commit/<token>, cancel/<token>."""
            try:
                if rest.startswith("begin/"):
                    size = int(params.get("size", ["0"])[0])
                    token, got = umd.begin(rest[len("begin/"):], size,
                                           params.get("title", [""])[0])
                    self.read_body(0)
                    self.send_text(f"{token}\t{got}\n")
                    self.plog(200, note=f"dump of {rest[6:]} ({size} bytes) from {got}")
                elif rest.startswith("put/"):
                    t0 = time.monotonic()
                    offset = int(params.get("offset", ["-1"])[0])
                    data = self.read_body(MAX_SPAN)
                    nxt = umd.put(rest[len("put/"):], offset, data)
                    self.send_text(f"ok\t{nxt}\n")
                    self.plog(200, len(data), start=t0, note=f"at {offset}")
                elif rest.startswith("commit/"):
                    name = umd.commit(rest[len("commit/"):])
                    self.send_text(f"saved\t{name}\n")
                    self.plog(200, note=f"dump stored as {name}")
                elif rest.startswith("cancel/"):
                    umd.cancel(rest[len("cancel/"):])
                    self.send_text("ok\n")
                    self.plog(200, note="dump thrown away")
                else:
                    self.send_error(404)
            except ValueError as e:
                # "expected offset N" tells the PSP where to carry on from
                status = 409 if str(e).startswith("expected offset") else 400
                self.plog(status, note=str(e))
                self.send_error(status, str(e))

        def saves_upload(self):
            """ZIP with one or more saves from the web page -> library."""
            params = urllib.parse.parse_qs(urllib.parse.urlparse(self.path).query)
            try:
                added = store.add_zip(self.read_body(MAX_UPLOAD), params.get("note", [""])[0])
            except ValueError as e:
                return self.send_json({"message": str(e)}, 400)
            self.send_json({"added": added})

        def send_save_zip(self, rel):
            src = store.save_folder(rel)
            files = store.files(rel)
            if not src or files is None:
                return self.send_error(404)
            save_dir = rel.split("/")[1] if rel.startswith("backups/") else rel.split("/")[2]
            name = save_dir + (("_" + rel.split("/")[2]) if rel.startswith("backups/") else "")
            self.send_response(200)
            self.send_header("Content-Type", "application/zip")
            self.send_header("Content-Disposition",
                             f"attachment; filename*=UTF-8''{urllib.parse.quote(name + '.zip')}")
            self.end_headers()
            with zipfile.ZipFile(self.wfile, "w", zipfile.ZIP_DEFLATED) as zf:
                for f, _size in files:
                    zf.write(os.path.join(src, *f.split("/")), f"PSP/SAVEDATA/{save_dir}/{f}")

        def send_zip(self, folder):
            # only plain folder names inside games_dir
            src = os.path.join(games_dir, folder)
            if "/" in folder or folder.startswith(".") or not os.path.isdir(src):
                return self.send_error(404)
            self.send_response(200)
            self.send_header("Content-Type", "application/zip")
            quoted = urllib.parse.quote(folder + ".zip")
            self.send_header("Content-Disposition", f"attachment; filename*=UTF-8''{quoted}")
            self.end_headers()
            # stream without a temp file; layout matches the SD card root
            with zipfile.ZipFile(self.wfile, "w", zipfile.ZIP_STORED, allowZip64=True) as zf:
                for name in sorted(os.listdir(src)):
                    zf.write(os.path.join(src, name), f"PSP/GAME/{folder}/{name}")

    return Handler


PAGE = """<!DOCTYPE html>
<html lang="sk">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>PSP Manager</title>
<style>
  :root { color-scheme: light dark; --accent: #3b6fd8; --line: #8884; }
  body { font: 15px/1.4 system-ui, sans-serif; margin: 0 auto; max-width: 1100px; padding: 16px; }
  h1 { font-size: 20px; margin: 0 0 12px; }
  h2 { font-size: 16px; margin: 0 0 8px; }
  h3 { font-size: 15px; margin: 0 0 6px; }
  section { border: 1px solid var(--line); border-radius: 8px; padding: 12px; margin-bottom: 14px; }
  .row { display: flex; gap: 8px; flex-wrap: wrap; align-items: center; }
  input[type=search] { flex: 1; min-width: 200px; padding: 6px 8px; }
  button { padding: 6px 12px; cursor: pointer; }
  button.primary { background: var(--accent); color: #fff; border: 0; border-radius: 4px; }
  table { width: 100%; border-collapse: collapse; }
  th, td { text-align: left; padding: 4px 6px; border-bottom: 1px solid var(--line); }
  th { position: sticky; top: 0; background: Canvas; }
  .scroll { max-height: 50vh; overflow: auto; margin-top: 8px; }
  .muted { opacity: .65; }
  .err { color: #d33; }
  progress { width: 140px; }
  .grid { display: grid; grid-template-columns: 1fr 1fr; gap: 14px; }
  @media (max-width: 800px) { .grid { grid-template-columns: 1fr; } }
</style>
</head>
<body>
<h1>PSP Manager <span class="muted" id="free"></span></h1>

<section id="dbsection">
  <h2>Datab&aacute;za hier</h2>
  <div class="row">
    <span id="dbstate"></span>
    <select id="lists"></select>
    <button onclick="buildDb()">Build Database</button>
    <button onclick="dropDb()">Drop Database</button>
    <span id="dbmsg" class="muted"></span>
  </div>
</section>

<section>
  <h2>Hry</h2>
  <div class="row">
    <input type="search" id="q" placeholder="H&lcaron;ada&tcaron; hru&hellip;" oninput="search()">
    <button class="primary" onclick="queueSelected()">Stiahnu&tcaron; vybran&eacute;</button>
    <button onclick="queueAll()">Stiahnu&tcaron; v&scaron;etky</button>
    <span id="count" class="muted"></span>
  </div>
  <div class="scroll">
    <table>
      <thead><tr><th><input type="checkbox" id="checkall" onchange="checkAll(this.checked)"></th>
        <th>N&aacute;zov</th><th>Regi&oacute;n</th><th>Ve&lcaron;kos&tcaron;</th><th>ID</th><th></th></tr></thead>
      <tbody id="games"></tbody>
    </table>
  </div>
</section>

<div class="grid">
  <section>
    <div class="row"><h2>Fronta</h2><button onclick="clearQueue()">Vy&ccaron;isti&tcaron;</button></div>
    <table><tbody id="jobs"></tbody></table>
  </section>
  <section>
    <h2>Stiahnut&eacute; na serveri</h2>
    <p class="muted">ZIP rozba&lcaron; do kore&ndash;a SD karty (obsahuje PSP/GAME/&hellip;).</p>
    <table><tbody id="installed"></tbody></table>
  </section>
</div>

<section>
  <h2>Savy</h2>
  <div class="grid">
    <div>
      <h3>Z&aacute;lohy z PSP</h3>
      <p class="muted">Z&aacute;lohuje&scaron; ich v appke na PSP (Saves &gt; On this PSP). Ka&zcaron;d&aacute; zmena sa ulo&zcaron;&iacute; ako nov&aacute; verzia.</p>
      <table><tbody id="backups"></tbody></table>
    </div>
    <div>
      <h3>100% savy a in&eacute; stiahnut&eacute;</h3>
      <div class="row">
        <input type="file" id="savezip" accept=".zip">
        <input type="text" id="savenote" placeholder="Pozn&aacute;mka, napr. 100% save">
        <button class="primary" onclick="uploadSave()">Nahra&tcaron; ZIP</button>
      </div>
      <p class="muted" id="savemsg">ZIP so savom (prie&ccaron;inok s PARAM.SFO), hru server zist&iacute; s&aacute;m. Na PSP ho n&aacute;jde&scaron; v Saves &gt; 100% saves.</p>
      <table><tbody id="library"></tbody></table>
    </div>
  </div>
  <div class="row" style="margin-top:10px">
    <span>N&aacute;js&tcaron; save na internete:</span>
    <input type="search" id="findq" placeholder="N&aacute;zov hry" oninput="$('findlinks').innerHTML = findLinks(this.value)">
    <span id="findlinks"></span>
  </div>
</section>

<section>
  <h2>UMD dumpy</h2>
  <p class="muted">Dump spust&iacute;&scaron; v appke na PSP (Menu &gt; Dump the UMD in the drive) &ndash; cez Wi-Fi aj cez USB.
    Pokojne ho preru&scaron; a pusti znova, pokra&ccaron;uje tam, kde skon&ccaron;il. Dumpuj len vlastn&eacute; hry.</p>
  <table><tbody id="umd"></tbody></table>
</section>

<script>
const $ = id => document.getElementById(id);
const esc = s => String(s).replace(/[&<>"']/g, c => ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
let searchTimer;

async function api(path, body) {
  const opts = body === undefined ? {} : {method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body)};
  const r = await fetch(path, opts);
  return r.json();
}

function search() {
  clearTimeout(searchTimer);
  searchTimer = setTimeout(async () => {
    const games = await api('/api/games?q=' + encodeURIComponent($('q').value));
    $('count').textContent = games.length + ' hier';
    $('games').innerHTML = games.map(g => `<tr>
      <td><input type="checkbox" value="${g.id}" ${g.installed ? 'disabled' : ''}></td>
      <td>${esc(g.name)}</td><td>${esc(g.region)}</td><td>${g.size_mb} MB</td>
      <td class="muted">${esc(g.game_id)}</td><td>${g.installed ? '&#10003; stiahnut&aacute;' : ''}</td></tr>`).join('');
    $('checkall').checked = false;
  }, 200);
}

function checkAll(on) {
  document.querySelectorAll('#games input:not(:disabled)').forEach(c => c.checked = on);
}

async function queueSelected() {
  const ids = [...document.querySelectorAll('#games input:checked')].map(c => +c.value);
  if (!ids.length) return alert('Vyber aspoň jednu hru.');
  await api('/api/queue', {ids});
  refresh();
}

async function queueAll() {
  if (!confirm('Stiahnuť všetky hry z databázy? Môže to byť stovky GB.')) return;
  const r = await api('/api/queue', {all: true});
  alert('Pridaných do fronty: ' + r.added);
  refresh();
}

async function clearQueue() { await api('/api/queue/clear', {}); refresh(); }

async function buildDb() {
  const r = await api('/api/db/build', {list: $('lists').value});
  $('dbmsg').textContent = r.message; refresh(); search();
}

async function dropDb() {
  if (!confirm('Zmazať databázu hier?')) return;
  const r = await api('/api/db/drop', {});
  $('dbmsg').textContent = r.message; refresh(); search();
}

async function refresh() {
  const s = await api('/api/status');
  $('free').textContent = '· voľné miesto: ' + s.free_gb + ' GB';
  $('dbstate').textContent = s.db_built ? 'Databáza: hotová' : 'Databáza: nevytvorená';
  const lists = $('lists');
  if (!lists.options.length) {
    lists.innerHTML = s.lists.map(l => `<option ${l.startsWith('EU_PSP_games_sort_by_Name') ? 'selected' : ''}>${esc(l)}</option>`).join('');
  }
  $('jobs').innerHTML = s.jobs.length ? s.jobs.map(j => `<tr><td>${esc(j.name)}</td><td>${
      j.status === 'error' ? `<span class="err">chyba: ${esc(j.error)}</span>`
    : j.status === 'done' ? '&#10003; hotovo'
    : j.status === 'queued' ? '<span class="muted">čaká</span>'
    : j.progress == null ? esc(j.status) + '…'
    : `<progress max="100" value="${j.progress}"></progress> ${Math.round(j.progress)} %`
  }</td></tr>`).join('') : '<tr><td class="muted">Prázdna</td></tr>';
  $('installed').innerHTML = s.installed.length ? s.installed.map(g => `<tr><td>${esc(g.folder)}</td>
    <td>${g.size_mb} MB</td><td><a href="/download/${encodeURIComponent(g.folder)}">ZIP</a></td>
    <td class="muted">save: ${findLinks(g.folder.replace(/_[A-Z]{4}[0-9]{5}$/, ''))}</td></tr>`).join('')
    : '<tr><td class="muted">Zatiaľ nič</td></tr>';
}

function findLinks(title) {
  title = String(title || '').trim();
  if (!title) return '';
  const q = encodeURIComponent(title);
  return `<a target="_blank" rel="noopener" href="https://gamefaqs.gamespot.com/search?game=${q}">GameFAQs</a> &middot; ` +
         `<a target="_blank" rel="noopener" href="https://duckduckgo.com/?q=${q}+PSP+100%25+save+data">h&lcaron;ada&tcaron; 100% save</a>`;
}

function saveName(s) {
  return `<b>${esc(s.title || s.dir)}</b><br><span class="muted">${esc(s.save_title)}${s.detail ? ' &middot; ' + esc(s.detail) : ''} &middot; ${esc(s.dir)}</span>`;
}

function stampText(st) {   // 20261219-153000 -> 19.12.2026 15:30
  const m = /^([0-9]{4})([0-9]{2})([0-9]{2})-([0-9]{2})([0-9]{2})/.exec(st);
  return m ? `${+m[3]}.${+m[2]}.${m[1]} ${m[4]}:${m[5]}` : st;
}

async function loadSaves() {
  const s = await api('/api/saves');
  $('backups').innerHTML = s.backups.length ? s.backups.map(b => `<tr><td>${saveName(b)}</td>
    <td><select id="v_${esc(b.dir)}">${b.versions.map(v => `<option value="${esc(v)}">${stampText(v)}</option>`).join('')}</select>
    <span class="muted">${b.versions.length} verzi${b.versions.length === 1 ? 'a' : b.versions.length < 5 ? 'e' : '&iacute;'}</span></td>
    <td><a href="#" onclick="return saveZip('${esc(b.dir)}')">ZIP</a> &middot;
        <a href="#" onclick="return delVersion('${esc(b.dir)}')">zmaza&tcaron;</a><br>${findLinks(b.title)}</td></tr>`).join('')
    : '<tr><td class="muted">Zatia&lcaron; &ziacute;iadne</td></tr>';
  $('library').innerHTML = s.library.length ? s.library.map(l => `<tr><td>${saveName(l)}${l.note ? '<br>' + esc(l.note) : ''}</td>
    <td class="muted">${esc(l.stamp)}</td>
    <td><a href="/download-save/${encodeURI(l.path)}">ZIP</a> &middot;
        <a href="#" onclick="return delSave('${esc(l.path)}')">zmaza&tcaron;</a></td></tr>`).join('')
    : '<tr><td class="muted">Zatia&lcaron; nič</td></tr>';
}

function saveZip(dir) {
  location.href = '/download-save/' + encodeURI(`backups/${dir}/${$('v_' + dir).value}`);
  return false;
}

async function delVersion(dir) {
  const v = $('v_' + dir).value;
  if (confirm(`Zmaza\u0165 z\u00e1lohu ${dir} z ${stampText(v)}?`))
    { await api('/api/saves/delete', {path: `backups/${dir}/${v}`}); loadSaves(); }
  return false;
}

async function delSave(path) {
  if (confirm('Zmaza\u0165 tento save z kni\u017enice?')) { await api('/api/saves/delete', {path}); loadSaves(); }
  return false;
}

async function uploadSave() {
  const f = $('savezip').files[0];
  if (!f) return alert('Vyber ZIP so savom.');
  $('savemsg').textContent = 'Nahr\u00e1vam\u2026';
  const r = await fetch('/api/saves/upload?note=' + encodeURIComponent($('savenote').value), {method: 'POST', body: f});
  const j = await r.json();
  $('savemsg').textContent = r.ok ? 'Pridan\u00e9: ' + j.added.map(a => (a.title || a.dir) + ' (' + a.dir + ')').join(', ')
                                  : 'Chyba: ' + j.message;
  $('savezip').value = '';
  loadSaves();
}

function sizeText(bytes) {
  return bytes >= 2 ** 30 ? (bytes / 2 ** 30).toFixed(2) + ' GB' : Math.round(bytes / 2 ** 20) + ' MB';
}

async function loadUmd() {
  const s = await api('/api/umd');
  const rows = s.uploads.map(u => `<tr><td><b>${esc(u.name)}</b><br>
    <span class="muted">nahr&aacute;va sa z PSP &middot; za&ccaron;até ${esc(u.started)}</span></td>
    <td><progress max="100" value="${u.size ? 100 * u.got / u.size : 0}"></progress>
      ${sizeText(u.got)} / ${sizeText(u.size)}</td>
    <td><a href="#" onclick="return delUmd(null, '${esc(u.token)}')">zahodi&tcaron;</a></td></tr>`);
  rows.push(...s.dumps.map(d => {
    const j = d.job;
    const state = !j || j.status === 'done' ? ''
      : j.status === 'running' ? ` &middot; <progress max="100" value="${j.total ? 100 * j.done / j.total : 0}"></progress> komprimujem`
      : j.status === 'queued' ? ' &middot; <span class="muted">&ccaron;ak&aacute; na kompresiu</span>'
      : `&middot; <span class="err">kompresia zlyhala: ${esc(j.error)}</span>`;
    return `<tr><td><b>${esc(d.title)}</b><br><span class="muted">${esc(d.name)} &middot; ${esc(d.date)}</span></td>
      <td>${sizeText(d.size)} &middot; ${d.format.toUpperCase()}${state}</td>
      <td><a href="/download-iso/${encodeURIComponent(d.name)}">stiahnu&tcaron;</a>${d.format === 'iso' ?
        ` &middot; <a href="#" onclick="return csoUmd('${esc(d.name)}', false)">na CSO</a>` +
        ` &middot; <a href="#" onclick="return csoUmd('${esc(d.name)}', true)">na CSO a zmaza&tcaron; ISO</a>` : ''}
        &middot; <a href="#" onclick="return delUmd('${esc(d.name)}')">zmaza&tcaron;</a></td></tr>`;
  }));
  $('umd').innerHTML = rows.length ? rows.join('') : '<tr><td class="muted">Zatia&lcaron; &zcaron;iadne</td></tr>';
}

async function delUmd(name, token) {
  if (!confirm(token ? 'Zahodiť rozrobený dump? Začne odznova.' : 'Zmazať ' + name + '?')) return false;
  const r = await api('/api/umd/delete', token ? {token} : {name});
  if (r.message !== 'Deleted') alert(r.message);
  loadUmd();
  return false;
}

async function csoUmd(name, replace) {
  if (replace && !confirm('Po kompresii zmazať pôvodné ISO?')) return false;
  const r = await api('/api/umd/compress', {name, replace});
  if (r.message !== 'Compressing') alert(r.message);
  loadUmd();
  return false;
}

refresh(); search(); loadSaves(); loadUmd();
setInterval(refresh, 2000);
setInterval(loadSaves, 20000);
setInterval(loadUmd, 5000);
</script>
</body>
</html>
"""


def main():
    parser = argparse.ArgumentParser(description="PSP Manager web interface")
    parser.add_argument("--host", default="0.0.0.0", help="address to listen on (default 0.0.0.0)")
    parser.add_argument("--port", type=int, default=8080)
    parser.add_argument("--password", default=os.environ.get("PSP_MANAGER_PASSWORD"),
                        help="require this password (HTTP basic auth, any user name); "
                             "or set PSP_MANAGER_PASSWORD")
    parser.add_argument("--saves-dir", default=os.path.join(DATA_DIR, "SAVES"),
                        help="where save backups and the save library are kept")
    parser.add_argument("--games-dir", default=os.path.join(DATA_DIR, "GAMES"),
                        help="where downloaded games are stored")
    parser.add_argument("--umd-dir", default=os.path.join(DATA_DIR, "UMD"),
                        help="where UMD dumps from the PSP are stored")
    parser.add_argument("--cso", choices=["off", "keep", "replace"], default="off",
                        help="compress a finished dump to CSO: off (only when you ask on the "
                             "page), keep (automatically, keeping the ISO) or replace "
                             "(automatically, removing the ISO)")
    args = parser.parse_args()

    games_dir = os.path.abspath(args.games_dir)
    os.makedirs(games_dir, exist_ok=True)
    cleanup_work_dir(WORK_DIR)  # leftovers from an interrupted run

    queue = DownloadQueue(games_dir)
    server = ThreadingHTTPServer((args.host, args.port), make_handler(queue, games_dir, args.password,
                                                                SaveStore(args.saves_dir),
                                                                UmdStore(args.umd_dir, args.cso)))
    print(f"PSP Manager web: http://{args.host}:{args.port}  (games in {games_dir})")
    if not args.password:
        print("Warning: no --password set, anyone who can reach this port can use it.")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
