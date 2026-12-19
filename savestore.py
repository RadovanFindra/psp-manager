"""Save data store for the web server: backups of the PSP's saves (with
history) and a library of downloaded saves (e.g. 100% saves).

Layout under the saves folder (default SAVES/ next to this file):

    backups/<SAVEDIR>/<YYYYmmdd-HHMMSS>/...   one folder per backup version
    library/<id>/<SAVEDIR>/...                 uploaded saves
    library/<id>/meta.json                     {"note": ..., "added": ...}
    incoming/<token>/<SAVEDIR>/...             a backup being uploaded by the PSP

<SAVEDIR> is the folder name in PSP/SAVEDATA (e.g. ULUS10041DATA00); the
game ID is its first 9 characters. Titles come from each save's PARAM.SFO.
"""
import hashlib
import io
import json
import os
import re
import secrets
import shutil
import struct
import threading
import time
import zipfile

KEEP_VERSIONS = 30            # backups kept per save folder (oldest are removed)
MAX_UPLOAD = 256 * 2**20      # largest ZIP / unpacked size accepted from the web page
SAVE_DIR_RE = re.compile(r"^[A-Za-z0-9_\-]{1,40}$")
STAMP_RE = re.compile(r"^\d{8}-\d{6}(-\d+)?$")
GAME_ID_RE = re.compile(r"^[A-Z]{4}\d{5}")


def parse_sfo(data):
    """PARAM.SFO -> {key: str or int}."""
    if data[:4] != b"\0PSF" or len(data) < 20:
        return {}
    _ver, key_start, data_start, count = struct.unpack_from("<IIII", data, 4)
    out = {}
    for i in range(count):
        try:
            key_off, fmt, length, _max, data_off = struct.unpack_from("<HHIII", data, 20 + i * 16)
        except struct.error:
            break
        k0 = key_start + key_off
        key = data[k0:data.index(b"\0", k0)].decode("ascii", "replace")
        raw = data[data_start + data_off:data_start + data_off + length]
        if fmt == 0x0404:
            out[key] = struct.unpack("<I", raw[:4])[0] if len(raw) >= 4 else 0
        elif fmt in (0x0204, 0x0004):
            out[key] = raw.split(b"\0", 1)[0].decode("utf-8", "replace")
    return out


def _clean(text, limit):
    text = " ".join(str(text).replace("\t", " ").split())
    return text[:limit]


def save_info(path, dirname=None):
    """What a save folder is: dir, game ID, game title, save title, detail."""
    sfo = {}
    try:
        with open(os.path.join(path, "PARAM.SFO"), "rb") as f:
            sfo = parse_sfo(f.read(64 * 1024))
    except OSError:
        pass
    dirname = dirname or os.path.basename(path)
    m = GAME_ID_RE.match(dirname)
    return {
        "dir": dirname,
        "game_id": m.group(0) if m else "",
        "title": _clean(sfo.get("TITLE", ""), 80),
        "save_title": _clean(sfo.get("SAVEDATA_TITLE", ""), 80),
        "detail": _clean(sfo.get("SAVEDATA_DETAIL", ""), 120),
        "size": folder_size(path),
    }


def folder_size(path):
    total = 0
    for dirpath, _dirs, files in os.walk(path):
        for name in files:
            try:
                total += os.path.getsize(os.path.join(dirpath, name))
            except OSError:
                pass
    return total


def folder_hash(path):
    """Hash of names and contents: tells whether a backup changed anything."""
    h = hashlib.sha256()
    for dirpath, dirs, files in os.walk(path):
        dirs.sort()
        for name in sorted(files):
            full = os.path.join(dirpath, name)
            h.update(os.path.relpath(full, path).replace(os.sep, "/").encode() + b"\0")
            with open(full, "rb") as f:
                for block in iter(lambda: f.read(1 << 20), b""):
                    h.update(block)
            h.update(b"\0")
    return h.hexdigest()


def safe_rel(rel):
    """rel as path parts if it is a harmless relative path, else None."""
    parts = rel.replace("\\", "/").split("/")
    if not rel or any(p in ("", ".", "..") or p.startswith(".") for p in parts):
        return None
    return parts


class SaveStore:
    def __init__(self, root):
        self.root = os.path.abspath(root)
        self.lock = threading.Lock()
        self.sessions = {}            # token -> (save dir, created)
        for sub in ("backups", "library", "incoming"):
            os.makedirs(os.path.join(self.root, sub), exist_ok=True)
        shutil.rmtree(os.path.join(self.root, "incoming"), ignore_errors=True)   # unfinished uploads
        os.makedirs(os.path.join(self.root, "incoming"), exist_ok=True)

    # ----- paths -----
    def path(self, rel):
        """Absolute path of a save folder or file under backups/ or library/, or None."""
        parts = safe_rel(rel)
        if not parts or parts[0] not in ("backups", "library"):
            return None
        full = os.path.realpath(os.path.join(self.root, *parts))
        return full if full.startswith(os.path.realpath(self.root) + os.sep) else None

    def save_folder(self, rel):
        """Folder of one save version: backups/<dir>/<stamp> or library/<id>/<dir>."""
        parts = safe_rel(rel)
        if not parts or len(parts) != 3:
            return None
        full = self.path(rel)
        return full if full and os.path.isdir(full) else None

    # ----- listing -----
    def versions(self, save_dir):
        base = os.path.join(self.root, "backups", save_dir)
        if not SAVE_DIR_RE.match(save_dir) or not os.path.isdir(base):
            return []
        return sorted((s for s in os.listdir(base) if STAMP_RE.match(s)), reverse=True)

    def backups(self):
        out = []
        base = os.path.join(self.root, "backups")
        for save_dir in sorted(os.listdir(base)):
            stamps = self.versions(save_dir)
            if not stamps:
                continue
            info = save_info(os.path.join(base, save_dir, stamps[0]), save_dir)
            info.update(kind="backup", path=f"backups/{save_dir}/{stamps[0]}",
                        versions=stamps, stamp=stamps[0])
            out.append(info)
        return out

    def library(self):
        out = []
        base = os.path.join(self.root, "library")
        for entry in sorted(os.listdir(base)):
            folder = os.path.join(base, entry)
            if not os.path.isdir(folder) or entry.startswith("."):
                continue
            meta = {}
            try:
                with open(os.path.join(folder, "meta.json"), encoding="utf-8") as f:
                    meta = json.load(f)
            except (OSError, ValueError):
                pass
            for save_dir in sorted(os.listdir(folder)):
                if os.path.isdir(os.path.join(folder, save_dir)):
                    info = save_info(os.path.join(folder, save_dir), save_dir)
                    info.update(kind="library", path=f"library/{entry}/{save_dir}", id=entry,
                                note=_clean(meta.get("note", ""), 80), stamp=meta.get("added", ""))
                    out.append(info)
        return out

    def files(self, rel):
        """[(relative path, bytes)] of a save version, or None."""
        src = self.save_folder(rel)
        if not src:
            return None
        out = []
        for dirpath, dirs, files in os.walk(src):
            dirs.sort()
            for name in sorted(files):
                full = os.path.join(dirpath, name)
                out.append((os.path.relpath(full, src).replace(os.sep, "/"), os.path.getsize(full)))
        return out

    # ----- backups from the PSP -----
    def begin(self, save_dir):
        if not SAVE_DIR_RE.match(save_dir):
            raise ValueError("bad save folder name")
        token = secrets.token_hex(8)
        os.makedirs(os.path.join(self.root, "incoming", token, save_dir))
        with self.lock:
            now = time.time()
            for t, (d, created) in list(self.sessions.items()):   # forget abandoned uploads
                if now - created > 3600:
                    shutil.rmtree(os.path.join(self.root, "incoming", t), ignore_errors=True)
                    del self.sessions[t]
            self.sessions[token] = (save_dir, now)
        return token

    def put(self, token, rel, data):
        with self.lock:
            session = self.sessions.get(token)
        parts = safe_rel(rel)
        if not session or not parts:
            raise ValueError("unknown upload or bad file name")
        dest = os.path.join(self.root, "incoming", token, session[0], *parts)
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        with open(dest, "wb") as f:
            f.write(data)

    def commit(self, token):
        """Keep the upload as a new version unless it equals the latest one.
        Returns ("saved" | "unchanged", stamp)."""
        with self.lock:
            session = self.sessions.pop(token, None)
        if not session:
            raise ValueError("unknown upload")
        save_dir = session[0]
        src = os.path.join(self.root, "incoming", token, save_dir)
        try:
            stamps = self.versions(save_dir)
            if stamps and folder_hash(src) == folder_hash(
                    os.path.join(self.root, "backups", save_dir, stamps[0])):
                return "unchanged", stamps[0]
            stamp = time.strftime("%Y%m%d-%H%M%S")
            base = os.path.join(self.root, "backups", save_dir)
            os.makedirs(base, exist_ok=True)
            n = 1
            while os.path.exists(os.path.join(base, stamp)):
                n += 1
                stamp = time.strftime("%Y%m%d-%H%M%S") + f"-{n}"
            shutil.move(src, os.path.join(base, stamp))
            for old in self.versions(save_dir)[KEEP_VERSIONS:]:
                shutil.rmtree(os.path.join(base, old), ignore_errors=True)
            return "saved", stamp
        finally:
            shutil.rmtree(os.path.join(self.root, "incoming", token), ignore_errors=True)

    # ----- library uploads from the web page -----
    def add_zip(self, data, note=""):
        """Import every save folder (a folder with PARAM.SFO) found in a ZIP.
        Returns the list of added save infos."""
        if len(data) > MAX_UPLOAD:
            raise ValueError("ZIP is too big")
        try:
            zf = zipfile.ZipFile(io.BytesIO(data))
        except zipfile.BadZipFile:
            raise ValueError("not a ZIP file")
        members = [m for m in zf.infolist() if not m.is_dir()]
        if sum(m.file_size for m in members) > MAX_UPLOAD:
            raise ValueError("ZIP unpacks to too much data")
        # folders (inside the zip) that hold a PARAM.SFO
        roots = {}
        for m in members:
            name = m.filename.replace("\\", "/")
            if name.split("/")[-1].upper() == "PARAM.SFO" and safe_rel(name.strip("/") or "x"):
                roots[name[:-len("PARAM.SFO")].rstrip("/")] = m
        if not roots:
            raise ValueError("no save found (no PARAM.SFO in the ZIP)")
        entry = time.strftime("%Y%m%d-%H%M%S") + "-" + secrets.token_hex(2)
        base = os.path.join(self.root, "library", entry)
        added = []
        try:
            for prefix, sfo_member in sorted(roots.items()):
                sfo = parse_sfo(zf.read(sfo_member))
                save_dir = sfo.get("SAVEDATA_DIRECTORY") or prefix.split("/")[-1]
                if not SAVE_DIR_RE.match(save_dir or ""):
                    raise ValueError(f"cannot tell the save folder name of {prefix or 'the ZIP'}")
                dest = os.path.join(base, save_dir)
                for m in members:
                    name = m.filename.replace("\\", "/")
                    if prefix and not name.startswith(prefix + "/"):
                        continue
                    rel = name[len(prefix) + 1:] if prefix else name
                    # a nested save folder belongs to its own entry
                    if any(r != prefix and r.startswith(prefix + "/" if prefix else "") and
                           name.startswith(r + "/") for r in roots):
                        continue
                    parts = safe_rel(rel)
                    if not parts:
                        continue
                    out = os.path.join(dest, *parts)
                    os.makedirs(os.path.dirname(out), exist_ok=True)
                    with zf.open(m) as src, open(out, "wb") as f:
                        shutil.copyfileobj(src, f)
                added.append(save_info(dest, save_dir))
            with open(os.path.join(base, "meta.json"), "w", encoding="utf-8") as f:
                json.dump({"note": _clean(note, 80), "added": time.strftime("%Y-%m-%d %H:%M")}, f)
        except Exception:
            shutil.rmtree(base, ignore_errors=True)
            raise
        return added

    def delete(self, rel):
        """Remove one backup version (backups/<dir>/<stamp>) or library save."""
        parts = safe_rel(rel)
        folder = self.save_folder(rel)
        if not folder:
            raise ValueError("not found")
        shutil.rmtree(folder)
        parent = os.path.dirname(folder)
        leftovers = [n for n in os.listdir(parent) if n != "meta.json"]
        if not leftovers:                       # last version / last save of the entry
            shutil.rmtree(parent)
        return parts[0]
