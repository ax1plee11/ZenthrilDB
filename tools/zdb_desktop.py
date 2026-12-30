"""Local verification and backup panel. No edits to table contents."""
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import tkinter as tk
from tkinter import filedialog, ttk
import uuid
from zdb_ops import Database


def run():
    window = tk.Tk()
    window.title("ZenthrilDB  /  Проверка и резервные копии")
    window.minsize(720, 440)
    layout = ttk.Frame(window, padding=22)
    layout.pack(fill="both", expand=True)
    layout.columnconfigure(1, weight=1)
    layout.rowconfigure(6, weight=1)
    ttk.Label(layout, text="ZenthrilDB   /   Обслуживание", font=("Segoe UI", 16)).grid(
        row=0, columnspan=3, sticky="w", pady=(0, 10))
    ttk.Label(layout, text="Перед запуском остановите запись в базу.").grid(
        row=1, columnspan=3, sticky="w", pady=6)
    exe = tk.StringVar(value="zenthrildb")
    path = tk.StringVar()
    for i, (label, var) in enumerate([("Программа CLI", exe), ("База .zdb", path)], start=2):
        ttk.Label(layout, text=label).grid(row=i, column=0, sticky="w")
        ttk.Entry(layout, textvariable=var).grid(row=i, column=1, sticky="ew", padx=8, pady=4)
        ttk.Button(layout, text="Выбрать", command=lambda v=var:
                   v.set(filedialog.askopenfilename() or v.get())).grid(row=i, column=2)
    bar = ttk.Frame(layout)
    bar.grid(row=4, columnspan=3, sticky="w", pady=12)
    status = tk.StringVar(value="Выберите базу для проверки")
    ttk.Label(layout, textvariable=status).grid(row=5, columnspan=3, sticky="w")
    output = tk.Text(layout, height=10, width=70, wrap="word", state="disabled")
    output.grid(row=6, columnspan=3, sticky="nsew", pady=8)
    pool = ThreadPoolExecutor(max_workers=1)

    def finish(task):
        if not task.done():
            window.after(100, finish, task)
            return
        try:
            message = json.dumps(task.result(), ensure_ascii=False, indent=2)
            status.set("Проверка пройдена")
        except Exception as error:
            status.set("Операция не завершена")
            message = str(error)
        output.configure(state="normal")
        output.delete("1.0", "end")
        output.insert("1.0", message)
        output.configure(state="disabled")
        for button in bar.winfo_children():
            button.configure(state="normal")

    def start(action):
        if not Path(path.get()).is_file() or not exe.get().strip():
            status.set("Укажите CLI и существующий файл базы")
            return
        db = Database(path.get(), exe.get())
        target = None
        if action == "backup":
            folder = filedialog.askdirectory()
            if not folder:
                return
            target = Path(folder) / ("backup-" + uuid.uuid4().hex)
        for button in bar.winfo_children():
            button.configure(state="disabled")
        status.set("Выполняется операция…")
        def work():
            if target:
                return dict(db.backup(target), directory=str(target))
            if action == "status":
                return db.status(64 * 1024 * 1024)
            return db.verify()
        finish(pool.submit(work))

    for label, action in [("Проверить", "verify"), ("WAL · порог 64 МиБ", "status"),
                          ("Создать копию", "backup")]:
        ttk.Button(bar, text=label, command=lambda a=action: start(a)).pack(side="left", padx=3)
    try:
        window.mainloop()
    finally:
        pool.shutdown(wait=True)


if __name__ == "__main__":
    run()
