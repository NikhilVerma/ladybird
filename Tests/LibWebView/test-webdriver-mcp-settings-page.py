#!/usr/bin/env python3
#
# Copyright (c) 2027-present, the Ladybird developers.
#
# SPDX-License-Identifier: BSD-2-Clause

import argparse
import fcntl
import json
import runpy
import socket
import subprocess
import tempfile
import time

from pathlib import Path

helpers = runpy.run_path(str(Path(__file__).with_name("test-webdriver-delete-session.py")))

# Each checkbox, the key that the settings file keeps it under, and whether it is on at first.
GRANTS = {
    "#mcp-read-content": ("mcpReadContent", True),
    "#mcp-read-screenshots": ("mcpReadScreenshots", True),
    "#mcp-read-cookies": ("mcpReadCookies", False),
    "#mcp-allow-navigate": ("mcpAllowNavigate", False),
    "#mcp-allow-interact": ("mcpAllowInteract", False),
    "#mcp-allow-evaluate": ("mcpAllowEvaluate", False),
    "#mcp-write-cookies": ("mcpWriteCookies", False),
    "#mcp-import-cookies": ("mcpImportCookies", False),
}


def run_test(webdriver_binary):
    with tempfile.TemporaryDirectory() as directory:
        config = Path(directory) / "config"
        config.mkdir()
        settings_path = config / "Settings.json"
        process, port = helpers["launch_webdriver"](webdriver_binary, "--headless", "--profile-path", directory)
        session = None
        try:
            session = helpers["create_session"](port)

            def command(path, body):
                status, payload, raw = helpers["request"](port, "POST", f"/session/{session}/{path}", body)
                assert status == 200, raw
                return payload["value"]

            def script(source, *args):
                return command("execute/sync", {"script": source, "args": list(args)})

            def wait_until(find, expected):
                deadline = time.monotonic() + helpers["EVENT_TIMEOUT_SECONDS"]
                while (found := find()) != expected:
                    assert time.monotonic() < deadline, f"Expected {expected!r}, but found {found!r}"
                    time.sleep(0.02)

            def saved(key, default=False):
                try:
                    return json.loads(settings_path.read_text()).get(key, default)
                except (FileNotFoundError, json.JSONDecodeError):
                    return default

            def text(selector):
                return script("return document.querySelector(arguments[0]).textContent;", selector)

            def value(selector):
                return script("return document.querySelector(arguments[0]).value;", selector)

            def click(selector):
                """Clicks as a user does: with the pointer, in the middle of the control."""
                (element,) = command("element", {"using": "css selector", "value": selector}).values()
                command(f"element/{element}/click", {})

            def is_checked(selector):
                return script("return document.querySelector(arguments[0]).checked;", selector)

            def options_are_shown():
                return script("""
                    const options = document.querySelector('#mcp-options');
                    return !options.classList.contains('hidden') && options.getBoundingClientRect().height > 0;
                """)

            command("url", {"url": "about:settings#agents"})
            wait_until(lambda: script("return document.querySelector('#tab-agents')?.classList.contains('active');"), True)
            assert script("return document.querySelector('#tab-button-agents').textContent.trim();") == "AI agents"
            assert not is_checked("#mcp-enabled") and not options_are_shown()
            wait_until(lambda: text("#mcp-status"), "Off")

            click("#mcp-enabled")
            wait_until(lambda: is_checked("#mcp-enabled"), True)
            wait_until(lambda: saved("mcpEnabled"), True)
            wait_until(options_are_shown, True)
            wait_until(lambda: text("#mcp-status"), "Listening")
            wait_until(lambda: text("#mcp-clients"), "No agent is connected.")
            print("PASS: The switch turns the server on, saves the setting, and shows the options")

            for selector, (key, at_first) in GRANTS.items():
                assert is_checked(selector) == at_first and saved(key, at_first) == at_first, selector
                click(selector)
                wait_until(lambda: saved(key, at_first), not at_first)
                assert is_checked(selector) != at_first
                click(selector)
                wait_until(lambda: saved(key, at_first), at_first)
                assert is_checked(selector) == at_first
            print("PASS: Every grant follows its checkbox")

            def has_no_effect():
                return script("return document.querySelector('#mcp-control-grants').classList.contains('mcp-without-effect');")

            wait_until(lambda: script("return document.querySelector('input[name=mcp-access-level]:checked')?.value;"), "readOnly")
            assert has_no_effect()
            click("input[name=mcp-access-level][value=control]")
            wait_until(lambda: saved("mcpAccessLevel", "readOnly"), "control")
            assert not has_no_effect()
            click("input[name=mcp-access-level][value=readOnly]")
            wait_until(lambda: saved("mcpAccessLevel", "readOnly"), "readOnly")
            assert has_no_effect()
            print("PASS: The access level follows its two choices")

            for kind, key in (("blocked", "mcpBlockedSites"), ("allowed", "mcpAllowedSites")):
                (field,) = command("element", {"using": "css selector", "value": f"#mcp-{kind}-site"}).values()
                command(f"element/{field}/value", {"text": "https://Mail.Example/inbox"})
                click(f"#mcp-add-{kind}-site")
                wait_until(lambda: saved(key, []), ["mail.example"])
                wait_until(lambda: text(f"#mcp-{kind}-sites .item-name"), "mail.example")
                click(f"#mcp-{kind}-sites button")
                wait_until(lambda: saved(key, []), [])
                wait_until(lambda: script("return document.querySelector(arguments[0]).hidden;", f"#mcp-{kind}-sites"), True)
            print("PASS: Sites can be added to both lists and removed from them")

            # What the section says about connecting is true: the command is the bridge of this build, and the socket
            # is the one the server listens on.
            command_line = value("#mcp-command")
            assert command_line.startswith("/") and Path(command_line).name == "ladybird-mcp", command_line
            assert Path(command_line).exists(), command_line
            assert value("#mcp-claude-command") == f"claude mcp add ladybird -- {command_line}"
            assert value("#mcp-codex-command") == f"codex mcp add ladybird -- {command_line}"
            assert json.loads(value("#mcp-json")) == {"mcpServers": {"ladybird": {"command": command_line}}}
            socket_path = text("#mcp-socket-path")
            assert Path(socket_path).is_socket(), socket_path

            # An agent that connects shows up by the name it gives itself, and goes again when it leaves.
            agent = socket.socket(socket.AF_UNIX)
            agent.connect(socket_path)
            agent.sendall(
                json.dumps(
                    {
                        "jsonrpc": "2.0",
                        "id": 1,
                        "method": "initialize",
                        "params": {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "test-agent", "version": "1"}},
                    }
                ).encode()
                + b"\n"
            )
            wait_until(lambda: text("#mcp-clients"), "1 agent is connected: test-agent")
            agent.close()
            wait_until(lambda: text("#mcp-clients"), "No agent is connected.")
            print("PASS: The section shows how to connect and who is connected")

            click("#mcp-enabled")
            wait_until(lambda: saved("mcpEnabled"), False)
            wait_until(options_are_shown, False)
            wait_until(lambda: text("#mcp-status"), "Off")
            assert not Path(socket_path).exists()
            print("PASS: The switch turns the server off again")

            # Another browser holds the socket: the status says so, and it says "Listening" once that browser is gone.
            with open(f"{socket_path}.lock", "w") as lock:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                click("#mcp-enabled")
                wait_until(lambda: text("#mcp-status"), "Another Ladybird already listens on this socket")
                assert not Path(socket_path).exists()
            wait_until(lambda: text("#mcp-status"), "Listening")
            assert Path(socket_path).is_socket(), socket_path
            click("#mcp-enabled")
            wait_until(lambda: text("#mcp-status"), "Off")
            print("PASS: The status names another browser that holds the socket")
        finally:
            if session is not None:
                helpers["request"](port, "DELETE", f"/session/{session}")
            process.terminate()
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                process.kill()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("webdriver_binary")
    arguments = parser.parse_args()
    run_test(arguments.webdriver_binary)
    print("PASS: test-webdriver-mcp-settings-page")


if __name__ == "__main__":
    main()
