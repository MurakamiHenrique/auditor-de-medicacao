"""Abre o painel do aparelho (tools/web/index.html) no navegador: aba Cuidador e aba Técnico.

    python tools/cuidador.py            # Windows, macOS ou Linux

A página conversa com a placa direto pela USB (Web Serial), por isso precisa do Google Chrome ou do
Microsoft Edge. Ela é servida em http://127.0.0.1, um contexto seguro exigido pelo Web Serial; nada
sai do computador. Feche o panel.py antes: só um programa usa a porta por vez.
As linhas recebidas da placa são gravadas em logs/AAAAMMDD-HHMMSS-web.jsonl, como no panel.py.
Use --preview para ver a página com dados de exemplo, sem placa.
"""
import argparse
from datetime import datetime
import functools
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import threading
import webbrowser

ROOT = Path(__file__).resolve().parents[1]
WEB = ROOT / "tools" / "web"
LOGS = ROOT / "logs"
MAX_BODY = 1_000_000


class Handler(SimpleHTTPRequestHandler):
    lock = threading.Lock()
    log_file = None
    log_path = None
    origins = ()

    def log_message(self, *args):
        pass

    def do_POST(self):
        # Only the page served here may append: browsers send Origin on cross-site POSTs.
        if self.path != "/log" or self.headers.get("Origin", self.origins[0]) not in self.origins:
            self.send_error(403); return
        size = int(self.headers.get("Content-Length") or 0)
        if not 0 < size <= MAX_BODY:
            self.send_error(413); return
        data = self.rfile.read(size)
        with Handler.lock:
            if Handler.log_file is None:
                LOGS.mkdir(exist_ok=True)
                Handler.log_path = LOGS / (datetime.now().strftime("%Y%m%d-%H%M%S") + "-web.jsonl")
                Handler.log_file = Handler.log_path.open("ab", buffering=0)
            Handler.log_file.write(data)
        self.send_response(204)
        self.send_header("X-Log-File", f"logs/{Handler.log_path.name}")
        self.end_headers()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--port", type=int, default=8765)
    parser.add_argument("--preview", action="store_true", help="dados de exemplo, sem placa")
    args = parser.parse_args()
    Handler.origins = (f"http://127.0.0.1:{args.port}", f"http://localhost:{args.port}")
    server = ThreadingHTTPServer(("127.0.0.1", args.port), functools.partial(Handler, directory=str(WEB)))
    url = f"{Handler.origins[0]}/" + ("?preview" if args.preview else "")
    print(f"Painel em {url}  (Ctrl+C para encerrar)")
    webbrowser.open(url)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        if Handler.log_file:
            Handler.log_file.close()


if __name__ == "__main__":
    main()
