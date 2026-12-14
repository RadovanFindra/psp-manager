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
import os
import shutil
import threading
import traceback
import urllib.parse
import zipfile
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from common import BASE_DIR, connect, drop_table, table_exists
from installer import (build_database, cleanup_work_dir, game_info, game_lists,
                       install_game, is_installed)

WORK_DIR = os.path.join(BASE_DIR, ".work")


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


def psp_game_list(games_dir):
    """[(folder, total bytes)] of finished games, for the PSP client."""
    games = []
    if os.path.isdir(games_dir):
        for folder in sorted(os.listdir(games_dir)):
            files = psp_file_list(games_dir, folder)
            if files and any(rel == "EBOOT.PBP" for rel, _ in files):
                games.append((folder, sum(size for _, size in files)))
    return games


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


def make_handler(queue, games_dir, password):
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass  # status polling would flood the log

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
            elif url.path == "/psp/games":
                self.send_text("".join(f"{f}\t{size}\n" for f, size in psp_game_list(games_dir)))
            elif url.path.startswith("/psp/files/"):
                files = psp_file_list(games_dir, urllib.parse.unquote(url.path[len("/psp/files/"):]))
                if files is None:
                    return self.send_error(404)
                self.send_text("".join(f"{rel}\t{size}\n" for rel, size in files))
            elif url.path.startswith("/psp/file/"):
                self.send_file(urllib.parse.unquote(url.path[len("/psp/file/"):]))
            elif url.path.startswith("/download/"):
                self.send_zip(urllib.parse.unquote(url.path[len("/download/"):]))
            else:
                self.send_error(404)

        def do_POST(self):
            if not self.guard():
                return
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
            else:
                self.send_error(404)

        def send_text(self, text):
            body = text.encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/plain; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def send_file(self, rel):
            """One game file for the PSP client; supports "Range: bytes=N-" for resume."""
            path = safe_game_path(games_dir, rel)
            if not path or not os.path.isfile(path):
                return self.send_error(404)
            size = os.path.getsize(path)
            start = 0
            rng = self.headers.get("Range", "")
            if rng.startswith("bytes=") and rng[6:].rstrip("-").isdigit():
                start = int(rng[6:].rstrip("-"))
                if start >= size:
                    self.send_response(416)
                    self.send_header("Content-Range", f"bytes */{size}")
                    self.end_headers()
                    return
                self.send_response(206)
                self.send_header("Content-Range", f"bytes {start}-{size - 1}/{size}")
            else:
                self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(size - start))
            self.end_headers()
            with open(path, "rb") as f:
                f.seek(start)
                try:
                    shutil.copyfileobj(f, self.wfile, 256 * 1024)
                except (BrokenPipeError, ConnectionResetError):
                    pass  # PSP cancelled or lost Wi-Fi; it resumes later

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
    <td>${g.size_mb} MB</td><td><a href="/download/${encodeURIComponent(g.folder)}">ZIP</a></td></tr>`).join('')
    : '<tr><td class="muted">Zatiaľ nič</td></tr>';
}

refresh(); search();
setInterval(refresh, 2000);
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
    parser.add_argument("--games-dir", default=os.path.join(BASE_DIR, "GAMES"),
                        help="where downloaded games are stored")
    args = parser.parse_args()

    games_dir = os.path.abspath(args.games_dir)
    os.makedirs(games_dir, exist_ok=True)
    cleanup_work_dir(WORK_DIR)  # leftovers from an interrupted run

    queue = DownloadQueue(games_dir)
    server = ThreadingHTTPServer((args.host, args.port), make_handler(queue, games_dir, args.password))
    print(f"PSP Manager web: http://{args.host}:{args.port}  (games in {games_dir})")
    if not args.password:
        print("Warning: no --password set, anyone who can reach this port can use it.")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
