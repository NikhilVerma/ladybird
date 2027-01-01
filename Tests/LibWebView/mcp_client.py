#!/usr/bin/env python3
#
# Copyright (c) 2027-present, the Ladybird developers.
#
# SPDX-License-Identifier: BSD-2-Clause

import argparse
import base64
import html
import http.server
import json
import os
import re
import runpy
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse

from contextlib import ExitStack
from contextlib import contextmanager
from functools import partial
from pathlib import Path

devtools = runpy.run_path(str(Path(__file__).with_name("test-devtools-client-follows-the-tab.py")))
LEGACY = ("2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05")
MODERN = "2026-07-28"
ALL = "read,navigate,interact,evaluate"


class Handler(http.server.SimpleHTTPRequestHandler):
    def log_message(self, format, *args):
        pass

    def do_GET(self):
        # The test server redirects the browser to the URL after "to=".
        if self.path.startswith("/redirect?to="):
            self.send_response(302)
            self.send_header("Location", urllib.parse.unquote(self.path.split("=", 1)[1]))
            self.end_headers()
            return
        # The server sets two cookies. Scripts can read only one of them.
        if self.path.startswith("/set-cookies"):
            body = b"<!doctype html><title>Cookies</title><h1>Cookies set</h1>"
            self.send_response(200)
            self.send_header("Content-Type", "text/html")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Set-Cookie", "seen=plain-value-17; Path=/")
            self.send_header("Set-Cookie", "session=secret-login-9931; Path=/; HttpOnly")
            self.end_headers()
            self.wfile.write(body)
            return
        # The server shows the cookies that the browser sent. Those include the ones that scripts cannot read.
        if self.path.startswith("/echo-cookies"):
            sent = html.escape(self.headers.get("Cookie", "none"))
            body = f"<!doctype html><title>Echo</title><p>sent: {sent}</p>".encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/html")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)
            return
        super().do_GET()


def run_suite(test):
    parser = argparse.ArgumentParser()
    parser.add_argument("ladybird_binary", type=Path)
    parser.add_argument("--bridge", type=Path)
    args = parser.parse_args()
    if args.ladybird_binary.is_dir():
        args.ladybird_binary /= "ladybird"
    try:
        with tempfile.TemporaryDirectory() as directory:
            pages = Path(directory) / "pages"
            shutil.copytree(Path(__file__).with_name("mcp"), pages)
            handler = partial(Handler, directory=str(pages))
            with devtools["LocalHTTPServer"](("127.0.0.1", 0), handler) as server:
                threading.Thread(target=server.serve_forever, daemon=True).start()
                try:
                    test(args, f"http://127.0.0.1:{server.server_port}", pages)
                finally:
                    server.shutdown()
    except Exception as error:
        print(f"FAIL: {Path(sys.argv[0]).stem}: {error}", file=sys.stderr)
        raise
    print(f"PASS: {Path(sys.argv[0]).stem}")


@contextmanager
def browser(args, url, allow=ALL, settings=None, profile=None):
    """Runs a browser with an MCP server. With `settings`, the profile starts with them, and `client.settings_path`
    names the file that the browser keeps them in. With `profile`, the browser uses that directory as its profile,
    so a second browser can start with what the first one stored."""
    with tempfile.TemporaryDirectory(dir="/tmp") as directory, ExitStack() as stack:
        path = f"{directory}/mcp.sock"
        profile = Path(profile) if profile else Path(directory) / "profile"
        profile.mkdir(exist_ok=True)
        settings_path = profile / "config" / "Settings.json"
        if settings is not None:
            settings_path.parent.mkdir(exist_ok=True)
            settings_path.write_text(json.dumps(settings))
        command = [args.ladybird_binary, "--headless=manual", f"--profile-path={profile}", f"--mcp={path}"]
        if allow is not None:
            command.append(f"--mcp-allow={allow}")
        process = subprocess.Popen([*command, url])
        stack.callback(devtools["stop"], process)
        deadline = time.monotonic() + devtools["TIMEOUT_SECONDS"]
        while True:
            if process.poll() is not None:
                raise RuntimeError(f"Browser exited with status {process.returncode}")
            connection = socket.socket(socket.AF_UNIX)
            try:
                connection.connect(path)
                break
            except (FileNotFoundError, ConnectionRefusedError):
                connection.close()
                if time.monotonic() >= deadline:
                    raise TimeoutError(f"Waiting for {path}") from None
                time.sleep(0.05)
        stack.enter_context(connection)
        assert os.stat(path).st_mode & 0o777 == 0o600, "Expected socket mode 0600"
        if args.bridge:
            connection.close()
            bridge = subprocess.Popen([args.bridge, f"--socket={path}"], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
            assert bridge.stdin is not None and bridge.stdout is not None
            stack.enter_context(bridge.stdin)
            stack.enter_context(bridge.stdout)
            stack.callback(devtools["stop"], bridge)
            client = Client(bridge.stdout, bridge.stdin)
            client.settings_path = settings_path
            client.socket_path = path
            yield client
            assert bridge.poll() is None, "The bridge exited"
        else:
            client = Client(connection, connection)
            client.settings_path = settings_path
            client.socket_path = path
            yield client
        assert process.poll() is None, "The browser exited"


class Client:
    def __init__(self, reader, writer):
        self.reader = reader
        self.writer = writer
        self.buffer = bytearray()
        self.sequence = 0
        self.modern = False
        self.settings_path = None
        self.socket_path = None

    def send(self, data):
        if isinstance(self.writer, socket.socket):
            self.writer.sendall(data)
        else:
            self.writer.write(data)
            self.writer.flush()

    def receive(self, expected_id):
        deadline = time.monotonic() + 45
        while b"\n" not in self.buffer:
            if not select.select([self.reader], [], [], max(0, deadline - time.monotonic()))[0]:
                raise TimeoutError(f"Waiting for response {expected_id}")
            chunk = os.read(self.reader.fileno(), 65536)
            if not chunk:
                raise EOFError(f"Connection closed before response {expected_id}")
            self.buffer.extend(chunk)
        line, _, self.buffer = self.buffer.partition(b"\n")
        reply = json.loads(line)
        assert reply["jsonrpc"] == "2.0" and reply["id"] == expected_id, str(reply)[:500]
        assert ("error" in reply) != ("result" in reply), str(reply)[:500]
        return reply

    def request(self, method, params=None, *, notify=False, error=None):
        message = {"jsonrpc": "2.0", "method": method, "params": dict(params or {})}
        if self.modern:
            message["params"]["_meta"] = {"io.modelcontextprotocol/protocolVersion": MODERN}
        if not notify:
            self.sequence += 1
            message["id"] = self.sequence
        self.send((json.dumps(message) + "\n").encode())
        if notify:
            return
        reply = self.receive(self.sequence)
        if error is not None:
            assert reply["error"]["code"] == error, reply
            return
        assert "result" in reply, (method, reply)
        result = reply["result"]
        if self.modern:
            assert result["resultType"] == "complete", method
        return result

    def initialize(self, version=LEGACY[0]):
        result = self.request(
            "initialize",
            {
                "protocolVersion": version,
                "capabilities": {},
                "clientInfo": {"name": "ladybird-tests", "version": "1"},
            },
        )
        assert result["protocolVersion"] == (version if version in LEGACY else LEGACY[0]), result
        self.request("notifications/initialized", notify=True)
        return result

    def discover(self):
        self.modern = True
        return self.request("server/discover")

    def call(self, tool, *, expect_error=False, **args):
        result = self.request("tools/call", {"name": tool, "arguments": args})
        text = []
        images = []
        for block in result["content"]:
            if block["type"] == "text":
                text.append(block["text"])
            else:
                assert block["type"] == "image", block["type"]
                images.append((block["mimeType"], base64.b64decode(block["data"], validate=True)))
        text = "\n".join(text)
        # NB: With expect_error=None, the call may end either way: what matters to the caller is what it left behind.
        if expect_error is not None:
            assert result.get("isError", False) is expect_error, (tool, text[:500])
        if expect_error:
            assert text.strip(), tool
        return text, images

    def text(self, tool, **args):
        return self.call(tool, **args)[0]

    def ready(self, url):
        deadline = time.monotonic() + devtools["TIMEOUT_SECONDS"]
        while True:
            tabs = self.text("tabs_list")
            for line in tabs.splitlines():
                if url in line and "loading" not in line:
                    match = re.search(r"\bt\d+\b", line)
                    assert match, line
                    return match[0]
            if time.monotonic() >= deadline:
                raise TimeoutError(f"Waiting for {url} in {tabs!r}")
            time.sleep(0.05)


def ref(snapshot, name):
    for line in snapshot.splitlines():
        if f'"{name}"' in line and (match := re.search(r"\[(e\d+)\]", line)):
            return match[1]
    raise AssertionError(f"Missing reference for {name!r} in {snapshot}")
