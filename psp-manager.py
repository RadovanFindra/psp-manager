import os
import shutil
import subprocess
import sys
import tkinter as tk
from tkinter import filedialog, messagebox, ttk

import send2trash

from common import (BASE_DIR, FIRMWARE_DIR, connect, db_state_text, drop_table,
                    run_in_background, selected_id, set_icon, table_exists)
from installer import PC_GAMES_DIR, build_database, install_game

PKG_PATH = os.path.join(BASE_DIR, "game.pkg")
TEMP_DIR = os.path.join(BASE_DIR, "temp")
SAVE_MANAGER_SCRIPT = os.path.join(BASE_DIR, "save game manager.py")


def find_games(name, output_list):
    rows = []
    if table_exists("games"):
        with connect() as conn:
            rows = conn.execute(
                "SELECT ID, Name, Region, Size FROM games WHERE Name LIKE ? ORDER BY Name",
                (name + "%",)).fetchall()
    output_list.delete(0, tk.END)
    for row in rows:
        output_list.insert(tk.END, f"{row[0]}: {row[1]} {row[2]} {row[3]}Mb")


def select_folder():
    folder = filedialog.askdirectory()
    if folder and os.path.isdir(folder) and "PSP" in os.listdir(folder):
        return folder
    return None


# ---------- UI ----------

class App:
    def __init__(self, root):
        self.root = root
        self.busy = False

        root.title("PSP Games Downloader")
        root.geometry("840x460+400+200")
        root.resizable(width=True, height=True)
        root.minsize(700, 400)
        # let the game list and entry column grow with the window
        root.columnconfigure(1, weight=1)
        root.rowconfigure(23, weight=1)
        set_icon(root)

        folder = select_folder()
        self.path = os.path.join(folder, "PSP", "GAME", "") if folder else None

        path_text = tk.Text(root, height=1, width=len(self.path or "No folder selected"))
        path_text.grid(row=0, column=0, sticky="w", padx=10, pady=10)
        path_text.insert(tk.END, self.path or "No folder selected")
        path_text.config(state="disabled")

        self.db_state = tk.StringVar(value=db_state_text("games"))
        tk.Label(root, textvariable=self.db_state).grid(row=0, column=1, sticky="w", padx=10, pady=10)

        tk.Label(root, text="Zadajte meno suboru: ").grid(row=1, column=0, sticky="w", padx=10, pady=10)
        entry_file = tk.Entry(root)
        entry_file.grid(row=1, column=1, sticky="ew", pady=10)
        entry_file.insert(0, "important_files/EU_PSP_games_sort_by_Name.tsv")

        tk.Label(root, text="Zadajte meno Hry: ").grid(row=3, column=0, sticky="w", padx=10, pady=10)
        entry_game = tk.Entry(root)
        entry_game.grid(row=3, column=1, sticky="ew", pady=10)

        self.output_list = tk.Listbox(root, width=0, height=20)
        self.output_list.grid(row=4, column=0, columnspan=2, rowspan=20, sticky="nsew",
                              padx=10, pady=(0, 10))
        self.output_list.bind("<Return>", lambda e: self.download())

        def search(_event=None):
            find_games(entry_game.get(), self.output_list)
            self.output_list.focus_set()
        entry_game.bind("<Return>", search)

        tk.Button(root, text="Build Database", command=lambda: self.build(entry_file.get())
                  ).grid(row=1, column=2, columnspan=2, pady=10, padx=10)
        tk.Button(root, text="Drop Database", command=self.drop
                  ).grid(row=1, column=4, columnspan=2, pady=10, padx=10)
        tk.Button(root, text="Find Game", command=search
                  ).grid(row=3, column=2, columnspan=2, pady=10, padx=10)
        tk.Button(root, text="Save Game's", command=self.open_save_manager
                  ).grid(row=3, column=4, pady=10, padx=10)
        self.download_button = tk.Button(root, text="Download", command=self.download)
        self.download_button.grid(row=4, column=2, columnspan=2, pady=10, padx=10)
        self.download_pc_button = tk.Button(root, text="Download to PC",
                                            command=lambda: self.download(to_pc=True))
        self.download_pc_button.grid(row=5, column=4, pady=10, padx=10)

        self.state = tk.StringVar(value="Currently doing: Waiting for input")
        tk.Label(root, textvariable=self.state).grid(row=4, column=4, sticky="w", padx=10, pady=10)

        self.progress = ttk.Progressbar(root, orient=tk.HORIZONTAL, length=120)

        self.firmware = tk.StringVar(value="6.60")
        tk.Button(root, text="Upgrade Firmware", command=self.update_firmware
                  ).grid(row=6, column=3, pady=10, padx=10)
        tk.OptionMenu(root, self.firmware, "6.60", "6.61").grid(row=6, column=4, sticky="w", padx=10, pady=10)

        root.protocol("WM_DELETE_WINDOW", self.close)

    def set_state(self, text):
        self.state.set(f"Currently doing: {text}")

    def build(self, file_name):
        try:
            self.set_state(build_database(file_name))
        except (OSError, IndexError) as e:
            self.set_state(f"Error: {e}")
        self.db_state.set(db_state_text("games"))

    def drop(self):
        drop_table("games")
        self.db_state.set(db_state_text("games"))

    def open_save_manager(self):
        args = [sys.executable, SAVE_MANAGER_SCRIPT, "--path", self.path or ""]
        db_id = selected_id(self.output_list)
        if db_id is not None:
            args += ["--game_ID", str(db_id)]
        subprocess.Popen(args, cwd=BASE_DIR)

    def download(self, to_pc=False):
        db_id = selected_id(self.output_list)
        if self.busy:
            return
        if db_id is None:
            self.set_state("Select a game first")
            return
        if to_pc:
            dest = PC_GAMES_DIR
            os.makedirs(dest, exist_ok=True)
        elif not self.path or not os.path.isdir(self.path):
            self.set_state("PSP/GAME folder on SD card not found")
            return
        else:
            dest = self.path

        self.busy = True
        self.download_button.config(state="disabled")
        self.download_pc_button.config(state="disabled")
        self.progress["value"] = 0
        self.progress.grid(row=5, column=2, columnspan=2)
        self.set_state("Downloading")

        def on_progress(stage, percent):
            self.set_state(stage)
            if percent is None:
                self.progress.grid_remove()
            else:
                self.progress["value"] = percent

        def on_finish(error):
            self.busy = False
            self.download_button.config(state="normal")
            self.download_pc_button.config(state="normal")
            self.progress.grid_remove()
            if error:
                self.set_state(f"Error: {error}")
            else:
                self.set_state(f"Done! Saved in {dest}" if to_pc else "Done!")

        run_in_background(self.root, lambda report: install_game(db_id, dest, report),
                          on_progress, on_finish)

    def update_firmware(self):
        if not self.path or not os.path.isdir(self.path):
            self.set_state("PSP/GAME folder on SD card not found")
            return
        source = os.path.join(FIRMWARE_DIR, self.firmware.get() + ".PBP")
        dest_dir = os.path.join(self.path, "UPDATE")

        def work(_report):
            os.makedirs(dest_dir, exist_ok=True)
            shutil.copy(source, os.path.join(dest_dir, "EBOOT.PBP"))

        self.set_state("Copying firmware")
        run_in_background(self.root, work, lambda *a: None,
                          lambda e: self.set_state(f"Error: {e}" if e else "Firmware copied"))

    def close(self):
        if self.busy and not messagebox.askyesno("PSP Manager", "A download is running. Quit anyway?"):
            return
        if os.path.exists(PKG_PATH):
            send2trash.send2trash(PKG_PATH)
        if os.path.exists(TEMP_DIR):
            shutil.rmtree(TEMP_DIR, ignore_errors=True)
        self.root.destroy()


if __name__ == "__main__":
    root = tk.Tk()
    App(root)
    root.mainloop()
