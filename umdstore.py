"""UMD dump store for the web server: resumable ISO uploads from the PSP and
optional CSO compression on the PC.

Layout under the UMD folder (default UMD/ next to this file):

    <Title>_<DISCID>.iso              a finished dump
    <Title>_<DISCID>.cso              the same dump compressed
    incoming/<token>.part             a dump being uploaded
    incoming/<token>.json             {"name", "disc_id", "title", "size", "started"}

The token is derived from the disc ID and the disc size, so a dump that was
interrupted (dead Wi-Fi, flat battery, PSP switched off) is found again and
continues at the byte the server already has - even after the server restarts.
"""
import hashlib
import json
import os
import re
import struct
import threading
import time
import zlib

MAX_ISO = 2 * 2**30 + 64 * 2**20   # a dual layer UMD is ~1.8 GB; refuse nonsense
DISC_ID_RE = re.compile(r"^[A-Za-z0-9_\-]{1,32}$")
SECTOR = 2048                      # UMD sector, also one CSO block


def _clean_name(text):
    """A file name that survives Windows, Linux and a FAT32 card."""
    text = " ".join(str(text).split())
    text = re.sub(r'[<>:"/\\|?*\x00-\x1f]', "", text)
    return text.strip(". ")[:80]


def iso_name(title, disc_id):
    """<Title>_<DISCID>, or just the disc ID when the title is unusable."""
    name = _clean_name(title)
    return f"{name}_{disc_id}" if name else disc_id


def token_for(disc_id, size):
    return hashlib.sha1(f"{disc_id}:{size}".encode()).hexdigest()[:16]


def write_cso(src, dst, progress=None):
    """ISO -> CSO v1 (the format PRO/ARK CFW reads). A block that does not get
    smaller is stored as it is, which is what every other packer does too."""
    total = os.path.getsize(src)
    blocks = (total + SECTOR - 1) // SECTOR
    index_bytes = (blocks + 1) * 4
    with open(src, "rb") as fin, open(dst, "wb") as fout:
        fout.write(struct.pack("<4sIQIBBH", b"CISO", 0x18, total, SECTOR, 1, 0, 0))
        fout.write(bytes(index_bytes))             # placeholder, rewritten at the end
        index = []
        offset = 0x18 + index_bytes
        for i in range(blocks):
            raw = fin.read(SECTOR)
            if len(raw) < SECTOR:                  # the last block is padded
                raw += bytes(SECTOR - len(raw))
            packed = zlib.compress(raw, 9)[2:-4]   # raw deflate: no zlib header/checksum
            if len(packed) >= SECTOR:
                index.append(offset | 0x80000000)  # high bit: stored uncompressed
                fout.write(raw)
                offset += SECTOR
            else:
                index.append(offset)
                fout.write(packed)
                offset += len(packed)
            if progress and i % 2048 == 0:
                progress(i * SECTOR, total)
        index.append(offset)                       # end marker: ends the last block
        fout.seek(0x18)
        fout.write(struct.pack(f"<{len(index)}I", *index))
    if progress:
        progress(total, total)
    return os.path.getsize(dst)


class UmdStore:
    """Dumps on disk, plus the uploads and compressions running right now."""

    def __init__(self, root, auto_cso="off"):
        self.root = os.path.abspath(root)
        self.incoming = os.path.join(self.root, "incoming")
        self.auto_cso = auto_cso               # off | keep | replace
        self.lock = threading.Lock()
        self.locks = {}                        # token -> lock, one writer per dump
        self.cso_jobs = {}                     # iso name -> {"status", "done", "total", "error"}
        self.cso_queue = []
        self.cso_wake = threading.Event()
        os.makedirs(self.incoming, exist_ok=True)
        threading.Thread(target=self._cso_worker, daemon=True).start()

    # ----- paths -----
    def _part(self, token):
        return os.path.join(self.incoming, token + ".part")

    def _meta_path(self, token):
        return os.path.join(self.incoming, token + ".json")

    def _meta(self, token):
        if not re.fullmatch(r"[0-9a-f]{16}", token or ""):
            return None
        try:
            with open(self._meta_path(token), encoding="utf-8") as f:
                return json.load(f)
        except (OSError, ValueError):
            return None

    def dump_path(self, name):
        """Absolute path of a finished dump (<name>.iso / .cso), or None."""
        if not name or "/" in name or "\\" in name or name.startswith("."):
            return None
        if not name.endswith((".iso", ".cso")):
            return None
        full = os.path.realpath(os.path.join(self.root, name))
        if not full.startswith(os.path.realpath(self.root) + os.sep):
            return None
        return full if os.path.isfile(full) else None

    def _token_lock(self, token):
        with self.lock:
            return self.locks.setdefault(token, threading.Lock())

    # ----- upload from the PSP -----
    def begin(self, disc_id, size, title=""):
        """Start (or pick up) the dump of one disc. Returns (token, bytes we have)."""
        if not DISC_ID_RE.match(disc_id or ""):
            raise ValueError("bad disc ID")
        if not 0 < size <= MAX_ISO:
            raise ValueError("bad disc size")
        if size % SECTOR:
            raise ValueError("disc size is not a whole number of sectors")
        token = token_for(disc_id, size)
        with self._token_lock(token):
            meta = self._meta(token) or {}
            meta.update(disc_id=disc_id, size=size,
                        started=meta.get("started") or time.strftime("%Y-%m-%d %H:%M"))
            if title or not meta.get("title"):
                meta["title"] = " ".join(str(title).split())[:80]
            meta["name"] = iso_name(meta["title"], disc_id)
            with open(self._meta_path(token), "w", encoding="utf-8") as f:
                json.dump(meta, f)
            part = self._part(token)
            if not os.path.exists(part):
                open(part, "wb").close()
            got = os.path.getsize(part)
            if got > size:                     # left over from something else
                with open(part, "r+b") as f:
                    f.truncate(size)
                got = size
        return token, got

    def put(self, token, offset, data):
        """Write one span at `offset` and return the offset after it. A span
        that was already written is accepted again (the PSP rewinds after a
        lost connection and sends it a second time); one that would leave a
        hole is refused, naming the offset to carry on from."""
        meta = self._meta(token)
        if not meta:
            raise ValueError("unknown dump")
        if offset < 0:
            raise ValueError("bad offset")
        with self._token_lock(token):
            part = self._part(token)
            got = os.path.getsize(part)
            if offset > got:
                raise ValueError(f"expected offset {got}")
            if offset + len(data) > meta["size"]:
                raise ValueError("more data than the disc holds")
            with open(part, "r+b") as f:
                f.seek(offset)
                f.write(data)
            return max(got, offset + len(data))

    def commit(self, token):
        """Finish a complete dump. Returns the file name it was stored as."""
        meta = self._meta(token)
        if not meta:
            raise ValueError("unknown dump")
        with self._token_lock(token):
            part = self._part(token)
            got = os.path.getsize(part)
            if got != meta["size"]:
                raise ValueError(f"dump is not complete ({got} of {meta['size']} bytes)")
            name = self._free_name(meta["name"])
            os.replace(part, os.path.join(self.root, name))
            try:
                os.remove(self._meta_path(token))
            except OSError:
                pass
        with self.lock:
            self.locks.pop(token, None)
        if self.auto_cso in ("keep", "replace"):
            self.compress(name, replace=self.auto_cso == "replace")
        return name

    def cancel(self, token):
        """Throw away an unfinished dump."""
        if not self._meta(token):
            raise ValueError("unknown dump")
        with self._token_lock(token):
            for path in (self._part(token), self._meta_path(token)):
                try:
                    os.remove(path)
                except OSError:
                    pass
        with self.lock:
            self.locks.pop(token, None)

    def _free_name(self, base):
        """<base>.iso, or <base>-2.iso ... when that dump is already there."""
        name, n = base + ".iso", 1
        while os.path.exists(os.path.join(self.root, name)):
            n += 1
            name = f"{base}-{n}.iso"
        return name

    # ----- listing -----
    def dumps(self):
        """Finished dumps, newest first."""
        out = []
        for entry in os.listdir(self.root):
            if not entry.endswith((".iso", ".cso")):
                continue
            full = os.path.join(self.root, entry)
            if not os.path.isfile(full):
                continue
            stat = os.stat(full)
            base = entry[:-4]
            out.append({
                "name": entry,
                "title": base.rsplit("_", 1)[0] if "_" in base else base,
                "size": stat.st_size,
                "date": time.strftime("%Y-%m-%d %H:%M", time.localtime(stat.st_mtime)),
                "format": entry[-3:],
                "job": self.cso_jobs.get(entry),
            })
        return sorted(out, key=lambda d: d["date"], reverse=True)

    def uploads(self):
        """Dumps being uploaded right now (or left over from a broken one)."""
        out = []
        for entry in sorted(os.listdir(self.incoming)):
            if not entry.endswith(".json"):
                continue
            token = entry[:-len(".json")]
            meta = self._meta(token)
            if not meta:
                continue
            try:
                got = os.path.getsize(self._part(token))
            except OSError:
                got = 0
            out.append({"token": token, "name": meta.get("name", token), "got": got,
                        "size": meta.get("size", 0), "started": meta.get("started", "")})
        return out

    def status(self, disc_id, size):
        """For the PSP, before it starts: how many bytes of this disc the
        server already has, and how many finished dumps of it are stored."""
        if not DISC_ID_RE.match(disc_id or ""):
            raise ValueError("bad disc ID")
        got = 0
        if 0 < size <= MAX_ISO:
            try:
                got = os.path.getsize(self._part(token_for(disc_id, size)))
            except OSError:
                got = 0
        done = re.compile(rf"^(?:.*_)?{re.escape(disc_id)}(?:-\d+)?$")
        return got, sum(1 for d in self.dumps() if done.match(d["name"][:-4]))

    def delete(self, name):
        path = self.dump_path(name)
        if not path:
            raise ValueError("not found")
        if (self.cso_jobs.get(name) or {}).get("status") in ("queued", "running"):
            raise ValueError("this dump is being compressed")
        os.remove(path)
        self.cso_jobs.pop(name, None)

    # ----- CSO compression -----
    def compress(self, name, replace=False):
        """Queue <name>.iso for compression to <name>.cso."""
        if not name.endswith(".iso") or not self.dump_path(name):
            raise ValueError("not an ISO dump")
        with self.lock:
            job = self.cso_jobs.get(name)
            if job and job["status"] in ("queued", "running"):
                return False
            self.cso_jobs[name] = {"status": "queued", "done": 0, "total": 0,
                                   "error": "", "replace": bool(replace)}
            self.cso_queue.append(name)
        self.cso_wake.set()
        return True

    def _cso_worker(self):
        while True:
            with self.lock:
                name = self.cso_queue.pop(0) if self.cso_queue else None
            if name is None:
                self.cso_wake.wait()
                self.cso_wake.clear()
                continue
            job, src = self.cso_jobs.get(name), self.dump_path(name)
            if not job or not src:
                continue
            dst = src[:-4] + ".cso"
            job.update(status="running", total=os.path.getsize(src))
            try:
                write_cso(src, dst + ".part", lambda d, t: job.update(done=d, total=t))
                os.replace(dst + ".part", dst)
                if job.get("replace"):
                    os.remove(src)
            except Exception as e:   # reported in the web page, not lost in the thread
                job.update(status="error", error=f"{type(e).__name__}: {e}")
                try:
                    os.remove(dst + ".part")
                except OSError:
                    pass
            else:
                job.update(status="done", done=job["total"])
