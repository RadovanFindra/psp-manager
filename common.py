"""Shared helpers for psp-manager.py and save game manager.py."""
import os
import queue
import sqlite3
import threading
from contextlib import closing

# Resolve everything relative to this file, so the scripts work from any cwd.
BASE_DIR = os.path.dirname(os.path.abspath(__file__))
# Mutable data (database, games, saves, logs). Docker sets PSP_DATA_DIR=/data.
DATA_DIR = os.environ.get("PSP_DATA_DIR") or BASE_DIR
DB_PATH = os.path.join(DATA_DIR, "games.sqlite")
SAVEDATA_DIR = os.path.join(BASE_DIR, "SAVEDATA")
FIRMWARE_DIR = os.path.join(BASE_DIR, "important_files", "firmware")
ICON_PATH = os.path.join(BASE_DIR, "psp.ico")


def connect():
    """Open the database; use as `with connect() as conn:` (closes on exit)."""
    return closing(sqlite3.connect(DB_PATH))


def table_exists(table):
    with connect() as conn:
        row = conn.execute(
            "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?", (table,)
        ).fetchone()
    return row is not None


def db_state_text(table):
    return f"Database State: {'Builded' if table_exists(table) else 'Not Builded'}"


def drop_table(table):
    with connect() as conn:
        conn.execute(f"DROP TABLE IF EXISTS {table}")
        conn.commit()


def set_icon(window):
    import tkinter as tk  # imported lazily so the web server works without Tk
    try:
        window.iconbitmap(ICON_PATH)
    except tk.TclError:
        pass  # .ico icons are only supported on Windows


def selected_id(listbox):
    """Return the DB ID of the active listbox row ("123: Name ..."), or None."""
    import tkinter as tk
    text = listbox.get(tk.ACTIVE)
    head = text.split(":", 1)[0] if text else ""
    return int(head) if head.isdigit() else None


def run_in_background(root, work, on_progress, on_finish):
    """Run work(report) in a thread without touching Tk from that thread.

    work receives a report(*args) callback; each call is forwarded to
    on_progress(*args) on the Tk main loop. When work ends, on_finish(error)
    is called on the main loop with None or the raised exception.
    """
    messages = queue.Queue()

    def worker():
        try:
            work(lambda *args: messages.put(("progress", args)))
        except Exception as e:  # reported to the UI, not lost in the thread
            messages.put(("finish", e))
        else:
            messages.put(("finish", None))

    def poll():
        while True:
            try:
                kind, value = messages.get_nowait()
            except queue.Empty:
                break
            if kind == "progress":
                on_progress(*value)
            else:
                on_finish(value)
                return
        root.after(100, poll)

    threading.Thread(target=worker, daemon=True).start()
    poll()
