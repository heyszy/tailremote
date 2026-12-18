"""Checks the inline boot screen in web/index.html while app.js and style.css are slow, missing, or broken."""

from __future__ import annotations

import functools
import http.server
import threading
import time
import urllib.parse
from pathlib import Path
from typing import Any, Callable

from .cdp import CDPClient
from .web_harness import SmokeHTTPHandler

BOOT_STATE_JS = """(() => {
  const boot = document.getElementById('boot');
  const viewer = document.getElementById('viewer');
  const reload = document.getElementById('bootReload');
  return {
    boot: Boolean(boot),
    text: document.getElementById('bootText')?.textContent || '',
    failed: Boolean(boot?.classList.contains('failed')),
    reload: Boolean(reload && !reload.hidden),
    viewer: Boolean(viewer && !viewer.hidden),
    styled: Boolean(document.body) && getComputedStyle(document.body).margin === '0px',
    painted: performance.getEntriesByName('first-contentful-paint').length > 0,
  };
})()"""


class BootHTTPHandler(SmokeHTTPHandler):
    # Maps a request target (with query) or bare path to "drop", "crash", or an Event to wait for.
    faults: dict[str, Any] = {}

    def end_headers(self) -> None:
        # Match the real hosts; heuristic caching would let a page load skip the injected fault.
        self.send_header("Cache-Control", "no-cache")
        super().end_headers()

    def do_GET(self) -> None:
        fault = self.faults.get(self.path, self.faults.get(urllib.parse.urlsplit(self.path).path + "*"))
        if fault == "drop":
            self.close_connection = True
            return
        if fault == "crash":
            body = b"throw new Error('boot crash');"
            self.send_response(200)
            self.send_header("Content-Type", "text/javascript; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if isinstance(fault, threading.Event):
            fault.wait(timeout=15.0)
        super().do_GET()


def check_boot_screen(cdp: CDPClient, web_dir: Path) -> None:
    faults: dict[str, Any] = {}
    handler_cls = type("BoundBootHTTPHandler", (BootHTTPHandler,), {"faults": faults})
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), functools.partial(handler_cls, directory=str(web_dir)))
    threading.Thread(target=server.serve_forever, daemon=True).start()
    url = f"http://127.0.0.1:{server.server_address[1]}/"

    def run(
        name: str,
        new_faults: dict[str, Any],
        expect: Callable[[dict[str, Any]], bool],
        then: Callable[[str], None] | None = None,
    ) -> None:
        faults.clear()
        faults.update(new_faults)
        target_id = cdp.call("Target.createTarget", {"url": url})["targetId"]
        try:
            session_id = cdp.call("Target.attachToTarget", {"targetId": target_id, "flatten": True})["sessionId"]
            wait_for(name, session_id, expect)
            if then:
                then(session_id)
        finally:
            cdp.call("Target.closeTarget", {"targetId": target_id})

    def wait_for(name: str, session_id: str, expect: Callable[[dict[str, Any]], bool]) -> None:
        state: dict[str, Any] = {}
        deadline = time.monotonic() + 12.0
        while time.monotonic() < deadline:
            state = cdp.evaluate(BOOT_STATE_JS, session_id) or {}
            if state and expect(state):
                return
            time.sleep(0.05)
        raise RuntimeError(f"Boot screen check failed ({name}): {state!r}")

    def booted(s: dict[str, Any]) -> bool:
        return not s["boot"] and s["viewer"] and s["styled"]

    def failed(s: dict[str, Any]) -> bool:
        return s["boot"] and s["failed"] and s["reload"]

    def reload_recovers(session_id: str) -> None:
        faults.clear()
        cdp.evaluate("document.getElementById('bootReload').click()", session_id)
        wait_for("reload button", session_id, booted)

    try:
        for asset in ("/app.js", "/style.css"):
            gate = threading.Event()
            run(
                f"{asset} pending",
                {asset: gate},
                lambda s: s["boot"] and s["painted"] and bool(s["text"]) and not s["viewer"] and not s["failed"],
                lambda session_id: (gate.set(), wait_for(f"{asset} arrives", session_id, booted)),
            )
            run(f"{asset} dropped once", {asset: "drop"}, booted)
        run("app.js crashes", {"/app.js": "crash"}, failed, reload_recovers)
        run("app.js never loads", {"/app.js*": "drop"}, failed, reload_recovers)
    finally:
        server.shutdown()
        server.server_close()
