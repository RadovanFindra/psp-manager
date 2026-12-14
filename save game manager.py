import argparse
import os
import shutil
import tkinter as tk

from common import (BASE_DIR, SAVEDATA_DIR, connect, db_state_text, drop_table,
                    run_in_background, selected_id, set_icon, table_exists)


def build_database(folder):
    """Index save folders by the game ID (e.g. ULES00502) inside their name."""
    if table_exists("saves"):
        return "Database already exists, drop it first"
    folder = os.path.join(BASE_DIR, folder)
    os.makedirs(folder, exist_ok=True)
    with connect() as conn:
        # Same rule as before: a game ID only counts if it is unique in `games`.
        counts = {}
        for game_id, name in conn.execute("SELECT Game_ID, Name FROM games"):
            counts.setdefault(game_id, []).append(name)
        names = {gid: n[0] for gid, n in counts.items() if len(n) == 1}
        id_lengths = sorted({len(gid) for gid in names})

        rows = []
        for save in os.listdir(folder):
            match = next((save[i:i + n] for i in range(len(save)) for n in id_lengths
                          if save[i:i + n] in names), None)
            if match:
                rows.append((match, names[match], save))

        conn.execute("""
            CREATE TABLE IF NOT EXISTS saves (
                ID INTEGER PRIMARY KEY,
                Game_ID TEXT,
                Name TEXT,
                Folder_Name TEXT
            )""")
        conn.executemany("INSERT INTO saves (Game_ID, Name, Folder_Name) VALUES (?, ?, ?)", rows)
        conn.commit()
    return f"Database built ({len(rows)} saves)"


def find_saves(name, output_list):
    rows = []
    if table_exists("saves"):
        with connect() as conn:
            rows = conn.execute(
                "SELECT ID, Name, Folder_Name FROM saves WHERE Name LIKE ? ORDER BY Name, Folder_Name",
                (name + "%",)).fetchall()
    output_list.delete(0, tk.END)
    for row in rows:
        output_list.insert(tk.END, f"{row[0]}: {row[1]} [{row[2]}]")


def game_name(db_id):
    with connect() as conn:
        row = conn.execute("SELECT Name FROM games WHERE ID=?", (db_id,)).fetchone()
    return row[0] if row else ""


class App:
    def __init__(self, root, sd_path, game_id):
        self.root = root
        # psp-manager passes .../PSP/GAME/; saves live next to it in PSP/SAVEDATA/
        self.path = os.path.join(os.path.dirname(os.path.normpath(sd_path)), "SAVEDATA", "") if sd_path else ""

        root.title("PSP Save Game Manager")
        root.geometry("840x460+400+200")
        root.resizable(width=True, height=True)
        root.minsize(700, 400)
        # let the save list and entry column grow with the window
        root.columnconfigure(1, weight=1)
        root.rowconfigure(23, weight=1)
        set_icon(root)

        path_text = tk.Text(root, height=1, width=max(len(self.path), 20))
        path_text.grid(row=0, column=0, sticky="w", padx=10, pady=10)
        path_text.insert(tk.END, self.path or "No SD card path")
        path_text.config(state="disabled")

        self.db_state = tk.StringVar(value=db_state_text("saves"))
        tk.Label(root, textvariable=self.db_state).grid(row=0, column=1, sticky="w", padx=10, pady=10)

        tk.Label(root, text="Zadajte nazov zlozky: ").grid(row=1, column=0, sticky="w", padx=10, pady=10)
        entry_folder = tk.Entry(root)
        entry_folder.grid(row=1, column=1, sticky="ew", pady=10)
        entry_folder.insert(0, "SAVEDATA")

        tk.Label(root, text="Zadajte meno Hry: ").grid(row=3, column=0, sticky="w", padx=10, pady=10)
        entry_game = tk.Entry(root)
        entry_game.grid(row=3, column=1, sticky="ew", pady=10)
        if game_id:
            entry_game.insert(0, game_name(game_id))

        self.output_list = tk.Listbox(root, width=0, height=20)
        self.output_list.grid(row=4, column=0, columnspan=2, rowspan=20, sticky="nsew",
                              padx=10, pady=(0, 10))
        self.output_list.bind("<Return>", lambda e: self.copy())

        def search(_event=None):
            find_saves(entry_game.get(), self.output_list)
            self.output_list.focus_set()
        entry_game.bind("<Return>", search)

        tk.Button(root, text="Build Database", command=lambda: self.build(entry_folder.get())
                  ).grid(row=1, column=2, columnspan=2, pady=10, padx=10)
        tk.Button(root, text="Drop Database", command=self.drop
                  ).grid(row=1, column=4, pady=10, padx=10)
        tk.Button(root, text="Find Game", command=search
                  ).grid(row=3, column=2, columnspan=2, pady=10, padx=10)
        tk.Button(root, text="Copy This save", command=self.copy
                  ).grid(row=4, column=2, columnspan=2, pady=10, padx=10)

        self.state = tk.StringVar(value="Currently doing: Waiting for input")
        tk.Label(root, textvariable=self.state).grid(row=4, column=4, sticky="w", padx=10, pady=10)

        find_saves(entry_game.get(), self.output_list)

    def set_state(self, text):
        self.state.set(f"Currently doing: {text}")

    def build(self, folder):
        try:
            self.set_state(build_database(folder))
        except OSError as e:
            self.set_state(f"Error: {e}")
        self.db_state.set(db_state_text("saves"))

    def drop(self):
        drop_table("saves")
        self.db_state.set(db_state_text("saves"))

    def copy(self):
        db_id = selected_id(self.output_list)
        if db_id is None:
            self.set_state("No save selected")
            return
        with connect() as conn:
            row = conn.execute("SELECT Folder_Name FROM saves WHERE ID=?", (db_id,)).fetchone()
        if not row:
            self.set_state("No save selected")
            return
        folder = row[0]
        source = os.path.join(SAVEDATA_DIR, folder)
        if not os.path.isdir(source):
            self.set_state(f"{folder} not found in local SAVEDATA")
            return
        if not self.path or not os.path.isdir(self.path):
            self.set_state(f"SD card path not found: {self.path}")
            return

        self.set_state("Copying")
        run_in_background(
            self.root,
            lambda _report: shutil.copytree(source, os.path.join(self.path, folder), dirs_exist_ok=True),
            lambda *a: None,
            lambda e: self.set_state(f"Error: {e}" if e else f"Done: {folder}"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--path", help="Path to the PSP/GAME folder on the SD card")
    parser.add_argument("--game_ID", type=int, help="Database ID of the game to preselect")
    args = parser.parse_args()

    root = tk.Tk()
    App(root, args.path, args.game_ID)
    root.mainloop()
