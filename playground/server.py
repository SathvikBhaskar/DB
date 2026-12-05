"""Bounded HTTP adapter for the Ignis portfolio demo (no user accounts or durable hosting)."""

from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import signal
import subprocess
import tempfile
import threading
import time
import unicodedata

STATIC = Path(__file__).resolve().with_name("static")
TOKEN = re.compile(r"[A-Za-z0-9_-]{32}")
TTL = 15 * 60
MAX_SESSIONS = 24
MAX_COMMANDS = 80
MAX_BODY = 2048


class DemoError(Exception):
    def __init__(self, status, message):
        self.status = status
        self.message = message


def field(body, name, limit):
    value = body.get(name)
    if not isinstance(value, str) or not value or len(value) > limit:
        raise DemoError(400, f"{name.title()} must be 1–{limit} characters.")
    if any(unicodedata.category(ch) in {"Cc", "Cs", "Zl", "Zp"} for ch in value):
        raise DemoError(400, f"{name.title()} must be plain, single-line text.")
    return value


class Playground:
    def __init__(self, binary, root):
        self.binary = binary
        self.inspector = str(Path(binary).with_name("ignis-inspect"))
        self.root = root
        self.sessions = {}
        self.next_sweep = 0
        self.lock = threading.Lock()

    def prune(self):
        now = time.monotonic()
        for token, session in list(self.sessions.items()):
            if session[0] <= now:
                shutil.rmtree(self.root / token)
                del self.sessions[token]

    def command(self, directory, *args):
        # No shell, fixed operation names, and never a user-supplied directory.
        result = subprocess.run(
            [self.binary, str(directory), *args],
            capture_output=True, timeout=3, text=True, encoding="utf-8",
        )
        if args[0] == "get" and result.returncode == 2:
            return {"found": False}
        if result.returncode:
            raise DemoError(500, "The storage command failed. Try a new demo session.")
        if args[0] == "get":
            return {"found": True, "value": result.stdout.removesuffix("\n")}
        return {"ok": True}

    def apply(self, route, token, body):
        with self.lock:
            self.prune()
            if route == "/api/session":
                if len(self.sessions) >= MAX_SESSIONS:
                    raise DemoError(503, "All demo slots are in use. Try again in a few minutes.")
                token = secrets.token_urlsafe(24)
                self.sessions[token] = [time.monotonic() + TTL, MAX_COMMANDS]
                (self.root / token).mkdir(mode=0o700)
                return {"session": token, "expiresIn": TTL, "remaining": MAX_COMMANDS}
            session = self.sessions.get(token)
            if session is None:
                raise DemoError(410, "This demo session expired. Start a new one.")
            directory = self.root / token
            if route == "/api/end":
                shutil.rmtree(directory)
                del self.sessions[token]
                return {"ok": True}
            if route in ("/api/recovery", "/api/inspect"):
                cost = 12 if route == "/api/inspect" else 7
                ops = ()
            else:
                operation = body.get("operation")
                if operation not in ("put", "get", "delete", "flush"):
                    raise DemoError(400, "Choose Put, Get, Delete, or Flush.")
                args = [] if operation == "flush" else [field(body, "key", 64)]
                if operation == "put":
                    args.append(field(body, "value", 256))
                ops = (operation, *args)
                cost = 1
            if session[1] < cost:
                raise DemoError(429, "This session is out of commands. Start a new one.")
            session[1] -= cost
            if ops:
                return {**self.command(directory, *ops), "remaining": session[1]}

            if route == "/api/inspect":
                with tempfile.TemporaryDirectory(dir=directory) as scratch:
                    result = subprocess.run([self.inspector, scratch], capture_output=True,
                                            timeout=6, check=False)
                    if result.returncode != 0:
                        raise DemoError(500, "The Engine Inspector could not complete the trace.")
                    trace = json.loads(result.stdout)
                    return {**trace, "remaining": session[1]}

            # Use a separate database: the guided demo never changes the visitor's keys.
            with tempfile.TemporaryDirectory(dir=directory) as scenario:
                self.command(scenario, "put", "planet", "Saturn")
                steps = [{"step": "Reopen after write", **self.command(scenario, "get", "planet")}]
                self.command(scenario, "put", "planet", "Jupiter")
                self.command(scenario, "flush")
                steps.append({"step": "Reopen after overwrite and flush",
                              **self.command(scenario, "get", "planet")})
                self.command(scenario, "delete", "planet")
                steps.append({"step": "Reopen after delete", **self.command(scenario, "get", "planet")})
            return {"steps": steps, "remaining": session[1]}


class Handler(BaseHTTPRequestHandler):
    server_version = "IgnisPlayground"
    sys_version = ""

    def setup(self):
        self.request.settimeout(5)
        super().setup()

    def respond(self, status, content, media):
        self.send_response(status)
        self.send_header("Content-Type", media)
        self.send_header("Content-Length", str(len(content)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Referrer-Policy", "no-referrer")
        self.send_header("Content-Security-Policy",
                         "default-src 'self'; object-src 'none'; base-uri 'none'; frame-ancestors 'none'")
        self.end_headers()
        self.wfile.write(content)

    def json(self, status, body):
        self.respond(status, json.dumps(body).encode(), "application/json; charset=utf-8")

    def do_GET(self):
        assets = {
            "/": ("index.html", "text/html"),
            "/app.css": ("app.css", "text/css"),
            "/app.js": ("app.js", "text/javascript"),
            "/inspector.js": ("inspector.js", "text/javascript"),
            "/favicon.svg": ("favicon.svg", "image/svg+xml"),
        }
        if self.path == "/healthz":
            self.json(200, {"status": "ok"})
        elif self.path in assets:
            name, media = assets[self.path]
            self.respond(200, (STATIC / name).read_bytes(), media + "; charset=utf-8")
        else:
            self.json(404, {"error": "Not found."})

    def do_POST(self):
        try:
            if self.path not in ("/api/session", "/api/end", "/api/command", "/api/recovery", "/api/inspect"):
                raise DemoError(404, "Not found.")
            if self.headers.get("Sec-Fetch-Site") not in (None, "same-origin"):
                raise DemoError(403, "Open the playground directly.")
            if self.headers.get_content_type() != "application/json":
                raise DemoError(415, "Send a JSON request.")
            lengths = self.headers.get_all("Content-Length", [])
            if (self.headers.get("Transfer-Encoding") is not None or len(lengths) != 1
                    or not re.fullmatch(r"[0-9]{1,6}", lengths[0])):
                raise DemoError(400, "Missing or invalid body length.")
            length = int(lengths[0])
            if not 1 <= length <= MAX_BODY:
                raise DemoError(413, "The request body is too large or empty.")
            try:
                body = json.loads(self.rfile.read(length).decode("utf-8"))
            except (ValueError, RecursionError):
                raise DemoError(400, "Invalid JSON.") from None
            if not isinstance(body, dict):
                raise DemoError(400, "Send a JSON object.")
            authorization = self.headers.get("Authorization", "")
            token = authorization.removeprefix("Bearer ")
            if (self.path != "/api/session" and
                    (not authorization.startswith("Bearer ") or not TOKEN.fullmatch(token))):
                raise DemoError(401, "Start a demo session first.")
            self.json(200, self.server.playground.apply(self.path, token, body))
        except DemoError as e:
            self.json(e.status, {"error": e.message})
        except TimeoutError:
            self.json(408, {"error": "The request timed out."})
        except subprocess.TimeoutExpired:
            self.json(504, {"error": "The engine timed out. Please try again."})
        except (OSError, UnicodeError):
            self.log_error("A playground storage or transport error occurred")
            self.json(500, {"error": "The demo is temporarily unavailable."})


class Server(ThreadingHTTPServer):
    # Keep the public demo bounded, including idle connections at the HTTP adapter.
    daemon_threads = False

    def __init__(self, address, playground):
        self.playground = playground
        self.slots = threading.BoundedSemaphore(16)
        super().__init__(address, Handler)

    def service_actions(self):
        demo = self.playground
        now = time.monotonic()
        if now >= demo.next_sweep and demo.lock.acquire(blocking=False):
            try:
                demo.prune()
                demo.next_sweep = now + 30
            finally:
                demo.lock.release()

    def process_request(self, request, address):
        if not self.slots.acquire(blocking=False):
            try:
                request.setblocking(False)
                request.sendall(b"HTTP/1.0 503 Service Unavailable\r\nContent-Length: 0\r\n\r\n")
            except OSError:
                pass
            self.shutdown_request(request)
            return
        try:
            super().process_request(request, address)
        except Exception:
            self.slots.release()
            raise

    def process_request_thread(self, request, address):
        try:
            super().process_request_thread(request, address)
        finally:
            self.slots.release()


def main():
    binary = str(Path(os.environ.get("IGNIS_BINARY", "build/ignis")).resolve())
    for executable in (binary, str(Path(binary).with_name("ignis-inspect"))):
        subprocess.run([executable, "--help"], check=True, capture_output=True, timeout=3)
    with tempfile.TemporaryDirectory(prefix="ignis-playground-") as storage:
        with Server((os.environ.get("HOST", "127.0.0.1"), int(os.environ.get("PORT", "8080"))),
                    Playground(binary, Path(storage))) as server:
            signal.signal(signal.SIGTERM, lambda *_: threading.Thread(target=server.shutdown).start())
            print(f"Ignis Playground listening on port {server.server_port}", flush=True)
            try:
                server.serve_forever()
            except KeyboardInterrupt:
                pass


if __name__ == "__main__":
    main()
