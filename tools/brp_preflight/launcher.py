"""One-button Windows launcher for the BRP-TU baremetal station."""
import queue
import sys
import threading
import tkinter as tk
from tkinter import ttk

from brp_preflight import prepare_station


def main():
    root = tk.Tk()
    root.title("Подготовка станции БРП")
    root.geometry("510x265")
    root.minsize(440, 245)
    style = ttk.Style(root)
    style.configure("Title.TLabel", font=("Segoe UI", 17, "bold"))
    style.configure("Status.TLabel", font=("Segoe UI", 10))
    body = ttk.Frame(root, padding=24)
    body.pack(expand=True, fill="both")
    ttk.Label(body, text="Подготовка станции БРП", style="Title.TLabel").pack(anchor="w")
    ttk.Label(body, text="После подготовки БРП откроется автоматически.",
              wraplength=420).pack(anchor="w", pady=(7, 16))
    status = tk.StringVar(value="Подключите приборы и закройте БРП, если он открыт.")
    ttk.Label(body, textvariable=status, style="Status.TLabel",
              wraplength=420).pack(anchor="w")
    activity = ttk.Progressbar(body, mode="indeterminate")
    messages = queue.Queue()
    busy = False

    def worker():
        try:
            prepare_station(lambda message: messages.put(("status", message)))
        except Exception as error:
            messages.put(("error", str(error)))
        else:
            messages.put(("done", ""))

    def process_messages():
        nonlocal busy
        while True:
            try:
                event, message = messages.get_nowait()
            except queue.Empty:
                break
            if event == "done":
                root.destroy()
                return
            status.set(message)
            if event == "error":
                busy = False
                activity.stop()
                activity.pack_forget()
                button.state(["!disabled"])
        root.after(70, process_messages)

    def start():
        nonlocal busy
        busy = True
        button.state(["disabled"])
        status.set("Ищу БРП и приборы")
        activity.pack(fill="x", pady=(10, 0))
        activity.start(12)
        threading.Thread(target=worker, daemon=True).start()

    def close():
        if busy:
            status.set("Дождитесь окончания подготовки.")
        else:
            root.destroy()

    button = ttk.Button(body, text="Проверить и подготовить", command=start)
    button.pack(side="bottom", anchor="e", pady=(12, 0))
    root.protocol("WM_DELETE_WINDOW", close)
    if sys.argv[1:] == ["--smoke-ui"]:
        root.after(300, root.destroy)
    else:
        root.after(70, process_messages)
    root.mainloop()


if __name__ == "__main__":
    main()
