"""Painel local USB para configurar o auditor. Agenda, inferencia e avisos rodam no ESP32."""
from datetime import datetime
import json
from pathlib import Path
import queue
import threading
import time
import tkinter as tk
from tkinter import ttk, messagebox, filedialog
import serial
from console import all_ports, find_board_ports, open_serial
from protocol import CAMERA, DAYS, MIN_SIDE, LineBuffer, decode_event, encode_command, pgm_image, redact, split_organizer

STATES = {"idle": "CONFIGURAÇÃO — agenda parada", "armed": "AGENDADO — aguardando o horário",
          "monitoring": "VERIFICANDO A DOSE", "removed": "RETIRADA CONFIRMADA",
          "not_loaded": "COMPARTIMENTO VAZIO NO HORÁRIO", "alert": "ALERTA — dose ainda presente",
          "late_removed": "RETIRADA COM ATRASO", "fault": "FALHA — retirada não confirmada"}
LABELS = {"present": "PRESENTE", "empty": "VAZIO", "unknown": "INCONCLUSIVA"}
ZOOM = 480 / CAMERA[0]  # canvas pixels per camera pixel
WHOLE, SAME = "Organizador inteiro (divide em 7)", "Um compartimento para todos os dias"


def day_name(event):
    day = event.get("day", -1)
    return DAYS[day] if isinstance(day, int) and 0 <= day < len(DAYS) else None


def describe(event, cmd=None):
    """One readable log line per event. None hides it: status already fills the bar above the log."""
    kind = event.get("event")
    if kind == "status":
        return None
    if kind == "reply":
        return f"{'OK' if event.get('ok') else 'ERRO'} {cmd or ''}: {event.get('message', '')}"
    if kind == "observation":
        label = LABELS.get(event.get("label"), event.get("label"))
        if not event.get("captured"):
            return f"Leitura {label}: câmera sem imagem"
        text = (f"{(day_name(event) or '?')[:3]} | Leitura {label} | mancha {event['blob']} células (mínimo {event['min_cells']}), "
                f"diferença {event['change']:.0f} (limite {event['threshold']:.0f}), "
                f"brilho {event['offset']:+.0f}, entorno {event['distance_context']:.1f}")
        if not event.get("stable"):
            text += (f" | INSTÁVEL: movimento ROI {event['motion_roi']:.1f}, "
                     f"entorno {event['motion_context']:.1f} (limite 8)")
        return text + f" | {event['duration_ms']:.0f} ms"
    if kind == "transition":
        day = day_name(event)
        return (f"Estado: {STATES.get(event['from'], event['from'])} → {STATES.get(event['state'], event['state'])}"
                + (f" ({day})" if day else "") + (" [TESTE]" if event.get("demo") else ""))
    if kind == "notify":
        if "error" in event:
            return "Telegram: " + event["error"]
        if event.get("delivered"):
            return f"Telegram: entregue{' com foto' if event.get('photo') else ''} (tentativa {event['attempt']})"
        return (f"Telegram: falhou (HTTP {event['status']}, tentativa {event['attempt']}); "
                + ("desistiu" if event.get("final") else "vai tentar de novo"))
    if kind == "wifi":
        return f"Wi-Fi conectado ({event['rssi']} dBm)" if event.get("connected") else "Wi-Fi desconectado"
    if kind == "clock":
        return (f"Hora obtida por {event.get('source')}: "
                + datetime.fromtimestamp(event["epoch"]).strftime("%d/%m %H:%M:%S"))
    if kind == "telegram_command":
        return f"Telegram: cuidador pediu {event.get('command')}"
    if kind == "boot":
        return f"Placa iniciada: versão {event.get('version')}, motivo {event.get('reset_reason')}"
    return json.dumps(event, ensure_ascii=False)


class Panel:
    def __init__(self, root):
        self.root = root
        self.link = None
        self.events = queue.Queue()
        self.stop = threading.Event()
        self.reader = None
        self.log = None
        self.image_data = None
        self.seq = 0
        self.last_contact = 0
        self.draw_start = None
        self.rois = [[0, 0, 0, 0] for _ in DAYS]  # camera pixels, Sunday first
        self.drawing = None
        self.pending = {}
        self.loaded_settings = False
        root.title("Auditor visual de medicação • configuração USB")
        root.geometry("1000x800")
        top = ttk.Frame(root, padding=10); top.pack(fill="x")
        self.port = ttk.Combobox(top, width=28)
        self.port.pack(side="left")
        self.ports()
        ttk.Button(top, text="Atualizar portas", command=self.ports).pack(side="left")
        ttk.Button(top, text="Conectar", command=self.connect).pack(side="left")
        ttk.Button(top, text="Desconectar", command=self.disconnect).pack(side="left")
        ttk.Button(top, text="Estado", command=lambda: self.send("status")).pack(side="left")
        self.state = tk.StringVar(value="USB desconectada")
        ttk.Label(root, textvariable=self.state, font=("Arial", 16, "bold"), wraplength=950).pack(pady=6)
        ttk.Label(root, text="Organizador semanal • cada dia verifica o compartimento do dia • avisos pelo Telegram • "
                             "retirada visual não comprova ingestão").pack()
        body = ttk.Frame(root, padding=10); body.pack(fill="x")
        visual = ttk.Frame(body); visual.pack(side="left", anchor="n")
        self.canvas = tk.Canvas(visual, width=480, height=360, background="#203040", highlightthickness=0)
        self.canvas.pack()
        self.canvas.bind("<ButtonPress-1>", self.begin_roi)
        self.canvas.bind("<B1-Motion>", self.drag_roi)
        self.canvas.bind("<ButtonRelease-1>", self.end_roi)
        ttk.Label(visual, text="Capture a imagem e arraste sobre ela para marcar os compartimentos.").pack()
        ttk.Button(visual, text="Capturar imagem USB", command=lambda: self.send("snapshot")).pack(side="left")
        ttk.Button(visual, text="Salvar PGM", command=self.save_image).pack(side="left")
        tabs = ttk.Notebook(body); tabs.pack(side="left", fill="both", expand=True, padx=(16, 0))
        self.camera_tab(tabs)
        self.schedule_tab(tabs)
        self.network_tab(tabs)
        self.info = tk.StringVar(value="Configure Wi-Fi, Telegram, pinagem, ROI e a referência VAZIO. "
                                       "Depois disso o aparelho funciona sem o computador.")
        ttk.Label(root, textvariable=self.info, wraplength=950).pack(fill="x", padx=10)
        self.output = tk.Text(root, height=10, state="disabled", wrap="word")
        self.output.pack(fill="both", expand=True, padx=10, pady=10)
        root.protocol("WM_DELETE_WINDOW", self.close)
        root.after(100, self.poll)

    def camera_tab(self, tabs):
        tab = ttk.Frame(tabs, padding=8); tabs.add(tab, text="Câmera")
        self.profile = ttk.Combobox(tab, state="readonly", width=33,
                                   values=["0 — pinagem não confirmada", "1 — AI Thinker / ESP32-CAM", "2 — WROVER KIT (placa RoboCore do grupo)"])
        self.profile.current(0); self.profile.pack(fill="x")
        ttk.Button(tab, text="Aplicar perfil de pinagem", command=lambda: self.send("set", profile=self.profile.current())).pack(fill="x")
        ttk.Label(tab, text="Arrastar na imagem marca:").pack(anchor="w", pady=(8, 0))
        self.target = ttk.Combobox(tab, state="readonly", width=33, values=[WHOLE, SAME, *DAYS])
        self.target.current(0); self.target.pack(fill="x")
        self.reverse = tk.BooleanVar(value=False)
        ttk.Checkbutton(tab, text="Domingo embaixo/à direita na imagem", variable=self.reverse,
                        command=self.flip).pack(anchor="w")
        self.roi_text = tk.StringVar(value="Nenhum compartimento marcado")
        ttk.Label(tab, textvariable=self.roi_text, wraplength=300).pack(anchor="w")
        ttk.Button(tab, text="Desmarcar o dia escolhido", command=self.clear_day).pack(fill="x")
        ttk.Button(tab, text="Salvar compartimentos (apaga as referências)",
                   command=lambda: self.send("set", rois=self.rois)).pack(fill="x", pady=(3, 0))
        ttk.Button(tab, text="1. Calibrar VAZIO (organizador todo vazio)",
                   command=lambda: self.send("calibrate", label="empty")).pack(fill="x", pady=(8, 3))
        ttk.Button(tab, text="2. Conferir comprimidos (opcional, não salva)",
                   command=lambda: self.send("calibrate", label="present")).pack(fill="x")
        ttk.Button(tab, text="Testar leitura de todos (envia ao Telegram)",
                   command=lambda: self.send("sample", notify=True)).pack(fill="x", pady=3)
        ttk.Button(tab, text="Limpar calibração", command=lambda: self.send("clear_calibration")).pack(fill="x")

    def schedule_tab(self, tabs):
        tab = ttk.Frame(tabs, padding=8); tabs.add(tab, text="Agenda")
        self.fields = {}
        for key, label, default in [("hour", "Hora (0–23)", "8"), ("minute", "Minuto", "0"),
                                     ("window_s", "Tolerância (segundos)", "60"),
                                     ("interval_s", "Intervalo entre leituras (s)", "5"),
                                     ("late_s", "Observar após o alerta (s)", "1800")]:
            row = ttk.Frame(tab); row.pack(fill="x", pady=1)
            ttk.Label(row, text=label).pack(side="left")
            var = tk.StringVar(value=default); self.fields[key] = var
            ttk.Entry(row, textvariable=var, width=8).pack(side="right")
        self.enabled = tk.BooleanVar(value=True)
        ttk.Checkbutton(tab, text="Verificação diária ativa", variable=self.enabled).pack(anchor="w", pady=3)
        ttk.Button(tab, text="Salvar agenda", command=self.schedule).pack(fill="x", pady=3)
        row = ttk.Frame(tab); row.pack(fill="x", pady=(6, 0))
        ttk.Label(row, text="Compartimento do teste").pack(side="left")
        self.test_day = ttk.Combobox(row, state="readonly", width=10, values=["Hoje", *DAYS])
        self.test_day.current(0); self.test_day.pack(side="right")
        ttk.Button(tab, text="Teste: verificar em 10 s", command=self.test).pack(fill="x")
        ttk.Button(tab, text="Cancelar verificação em andamento", command=lambda: self.send("cancel")).pack(fill="x", pady=3)
        ttk.Label(tab, text="Sem Wi-Fi, use o botão abaixo para ajustar a hora pela USB.", wraplength=300).pack(pady=(8, 0))
        ttk.Button(tab, text="Ajustar hora manualmente", command=lambda: self.send("time", epoch=int(time.time()))).pack(fill="x")

    def network_tab(self, tabs):
        tab = ttk.Frame(tabs, padding=8); tabs.add(tab, text="Wi-Fi e Telegram")
        self.net = {}
        for key, label, secret in [("ssid", "Rede Wi-Fi (SSID)", False), ("password", "Senha do Wi-Fi", True),
                                    ("token", "Token do bot (BotFather)", True), ("chat_id", "chat_id do cuidador", False)]:
            ttk.Label(tab, text=label).pack(anchor="w")
            var = tk.StringVar(); self.net[key] = var
            ttk.Entry(tab, textvariable=var, show="•" if secret else "").pack(fill="x")
            if key == "password":
                ttk.Button(tab, text="Salvar Wi-Fi", command=self.save_wifi).pack(fill="x", pady=(3, 10))
        ttk.Button(tab, text="Salvar Telegram", command=self.save_telegram).pack(fill="x", pady=3)
        ttk.Button(tab, text="Enviar mensagem de teste", command=lambda: self.send("test_notify")).pack(fill="x")
        ttk.Label(tab, text="As credenciais ficam só no ESP32 e não aparecem no log.", wraplength=300).pack(pady=(8, 0))

    def ports(self):
        # Board first (CH340 etc.): COMx on Windows, /dev/cu.usbserial-* on macOS.
        self.port["values"] = all_ports()
        boards = find_board_ports()
        if boards and self.port.get() not in boards:
            self.port.set(boards[0])

    def write(self, text):
        self.output.configure(state="normal")
        self.output.insert("end", text + "\n")
        if int(self.output.index("end-1c").split(".")[0]) > 250:
            self.output.delete("1.0", "50.0")
        self.output.see("end"); self.output.configure(state="disabled")

    def connect(self):
        self.disconnect()
        try:
            self.link = open_serial(self.port.get())
            Path("logs").mkdir(exist_ok=True)
            path = Path("logs") / (datetime.now().strftime("%Y%m%d-%H%M%S") + ".jsonl")
            self.log = path.open("ab", buffering=0)
            self.info.set(f"Registros: {path.resolve()}")
            self.stop = threading.Event()
            self.loaded_settings = False
            self.last_contact = time.monotonic()
            self.reader = threading.Thread(target=self.receive, args=(self.link, self.log, self.stop), daemon=True)
            self.reader.start()
            self.send("status")
        except (OSError, serial.SerialException) as exc:
            self.disconnect(); messagebox.showerror("USB", str(exc))

    def receive(self, link, log, stop):
        lines = LineBuffer()
        try:
            while not stop.is_set():
                for line in lines.feed(link.read(4096)):
                    log.write(line + b"\n")
                    self.events.put((decode_event(line), line.decode("utf-8", errors="replace")))
        except (OSError, serial.SerialException) as exc:
            self.events.put(({"event": "disconnected"}, str(exc)))

    def disconnect(self):
        self.stop.set()
        if self.reader:
            self.reader.join(timeout=1)
        if self.link:
            self.link.close()
        if self.log:
            self.log.close()
        self.reader = self.link = self.log = None
        self.pending.clear()
        while not self.events.empty():
            self.events.get_nowait()
        self.state.set("USB desconectada")

    def send(self, cmd, **kwargs):
        if not self.link:
            messagebox.showerror("USB", "Conecte a placa primeiro."); return
        try:
            self.seq += 1
            payload = {"cmd": cmd, "id": self.seq, **kwargs}
            self.link.write(encode_command(payload))
            self.pending[self.seq] = (cmd, time.monotonic())
            args = {k: v for k, v in redact(payload).items() if k not in ("cmd", "id")}
            self.write(datetime.now().strftime("%H:%M:%S > ") + cmd
                       + (" " + json.dumps(args, ensure_ascii=False) if args else ""))
        except (ValueError, serial.SerialException) as exc:
            messagebox.showerror("Comando", str(exc))

    def schedule(self):
        try:
            values = {k: int(v.get()) for k, v in self.fields.items()}
        except ValueError:
            messagebox.showerror("Agenda", "Use números inteiros."); return
        self.send("set", enabled=self.enabled.get(), **values)

    def test(self):
        day = self.test_day.current() - 1
        self.send("arm", delay_s=10, **({"day": day} if day >= 0 else {}))

    def save_wifi(self):
        self.send("wifi", ssid=self.net["ssid"].get(), password=self.net["password"].get())
        self.net["password"].set("")

    def save_telegram(self):
        self.send("telegram", token=self.net["token"].get().strip(), chat_id=self.net["chat_id"].get().strip())
        self.net["token"].set("")

    def camera_point(self, event):
        return (max(0, min(CAMERA[0], round(event.x / ZOOM))), max(0, min(CAMERA[1], round(event.y / ZOOM))))

    def begin_roi(self, event):
        self.draw_start = self.camera_point(event)

    def drag_roi(self, event):
        if self.draw_start is None:
            return
        (x, y), (ex, ey) = self.draw_start, self.camera_point(event)
        self.drawing = [min(x, ex), min(y, ey), abs(ex - x), abs(ey - y)]
        self.draw_roi()

    def end_roi(self, event):
        self.drag_roi(event)
        self.draw_start, rect, self.drawing = None, self.drawing, None
        if not rect or rect[2] < 4 or rect[3] < 4:
            self.draw_roi(); return
        target = self.target.get()
        if target == WHOLE:
            self.rois = split_organizer(rect, self.reverse.get())
        elif target == SAME:
            self.rois = [list(rect) for _ in DAYS]
        else:
            self.rois[DAYS.index(target)] = rect
        self.draw_roi()

    def flip(self):
        # Same compartments, Sunday on the other end: only the day assignment is reversed.
        if all(r[2] for r in self.rois) and len({tuple(r) for r in self.rois}) == len(DAYS):
            self.rois.reverse(); self.draw_roi()

    def clear_day(self):
        target = self.target.get()
        if target in DAYS:
            self.rois[DAYS.index(target)] = [0, 0, 0, 0]
        else:
            self.rois = [[0, 0, 0, 0] for _ in DAYS]
        self.draw_roi()

    def draw_roi(self):
        self.canvas.delete("roi")
        z = ZOOM
        for day, (x, y, w, h) in enumerate(self.rois):
            if not w:
                continue
            small = w < MIN_SIDE or h < MIN_SIDE
            color = "#ff5c5c" if small else "#ffce45"
            self.canvas.create_rectangle(x * z, y * z, (x + w) * z, (y + h) * z, outline=color, width=2, tags="roi")
            self.canvas.create_text(x * z + 4, y * z + 3, text=DAYS[day][:3], anchor="nw", fill=color,
                                    font=("Arial", 10, "bold"), tags="roi")
        if self.drawing:
            x, y, w, h = self.drawing
            self.canvas.create_rectangle(x * z, y * z, (x + w) * z, (y + h) * z, outline="#5cd6ff", width=2, dash=(4, 2), tags="roi")
        marked = [DAYS[d][:3] for d, r in enumerate(self.rois) if r[2]]
        small = [DAYS[d][:3] for d, r in enumerate(self.rois) if r[2] and (r[2] < MIN_SIDE or r[3] < MIN_SIDE)]
        self.roi_text.set(("Marcados: " + " ".join(marked) if marked else "Nenhum compartimento marcado")
                          + (f" | PEQUENOS DEMAIS (mín. {MIN_SIDE} px): " + " ".join(small) if small else ""))

    def save_image(self):
        if self.image_data:
            filename = filedialog.asksaveasfilename(defaultextension=".pgm", filetypes=[("PGM", "*.pgm")])
            if filename:
                Path(filename).write_bytes(self.image_data)

    def show_status(self, event):
        s = event["settings"]
        state = STATES.get(event["state"], event["state"])
        if event["state"] == "armed" and event.get("next_epoch"):
            state += " " + datetime.fromtimestamp(event["next_epoch"]).strftime("(%d/%m %H:%M)")
        if event.get("demo"):
            state += " • TESTE"
        self.state.set(state)
        self.profile.current(s["profile"])
        if not self.loaded_settings:
            # Do not overwrite fields/ROI while the operator is editing them.
            for key, var in self.fields.items():
                var.set(str(s[key]))
            self.enabled.set(s["enabled"])
            self.rois = [list(r) for r in s["rois"]]
            self.draw_roi()
            self.loaded_settings = True
        last = event.get("last_result", "idle")
        when = datetime.fromtimestamp(event["last_result_epoch"]).strftime(" %d/%m %H:%M") if event.get("last_result_epoch") else ""
        wifi = f"conectado ({event['rssi']} dBm)" if event["wifi_connected"] else \
            ("desconectado" if event["wifi_configured"] else "não configurado")
        ready = " ".join(DAYS[d][:3] for d, x in enumerate(event.get("days", [])) if x.get("calibrated")) or "nenhum"
        self.info.set(f"Hora: {event['clock_source']} | Câmera: {event['camera_ready']} | Dias calibrados: {ready} | "
                      f"Wi-Fi: {wifi} | Telegram: {'ok' if event['telegram_configured'] else 'não configurado'}"
                      f" (pendentes {event['notify_pending']}) | Agenda: {s['hour']:02}:{s['minute']:02}, "
                      f"janela {s['window_s']} s{'' if s['enabled'] else ' (DESATIVADA)'} | "
                      f"Último resultado: {STATES.get(last, last) if last != 'idle' else '—'}{when}")

    def poll(self):
        while not self.events.empty():
            event, raw = self.events.get_nowait()
            if not event:
                self.write(raw); continue
            kind = event["event"]
            if kind == "disconnected":
                self.disconnect(); self.write("FALHA USB: " + raw); break
            self.last_contact = time.monotonic()
            if kind == "image":
                try:
                    self.image_data = pgm_image(event)
                    self.photo = tk.PhotoImage(data=self.image_data, format="PPM").zoom(3)
                    self.canvas.delete("frame")
                    self.canvas.create_image(0, 0, image=self.photo, anchor="nw", tags="frame")
                    self.draw_roi()
                except (ValueError, tk.TclError) as exc:
                    self.write("Imagem inválida: " + str(exc))
            else:
                cmd = self.pending.get(event.get("id"), (None,))[0] if kind == "reply" else None
                line = describe(event, cmd)
                if line:
                    self.write(datetime.now().strftime("%H:%M:%S ") + line)
            if kind == "reply":
                self.pending.pop(event.get("id"), None)
                if not event.get("ok"):
                    self.info.set("ERRO: " + event.get("message", ""))
            if kind == "status":
                self.show_status(event)
        now = time.monotonic()
        if self.link and now - self.last_contact > 25:
            self.state.set("SEM RESPOSTA DA PLACA — verifique USB e alimentação")
        for seq, (cmd, sent) in list(self.pending.items()):
            if now - sent > 30:
                self.write(f"Sem confirmação de {cmd} (id {seq}); consulte Estado antes de repetir.")
                del self.pending[seq]
        self.root.after(100, self.poll)

    def close(self):
        self.disconnect(); self.root.destroy()


if __name__ == "__main__":
    root = tk.Tk()
    Panel(root)
    root.mainloop()
