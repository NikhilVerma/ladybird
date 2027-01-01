#!/usr/bin/env python3
"""
Read a Chrome profile's cookies on macOS and print them as the JSON that the
Ladybird MCP `cookies` tool's `import` action takes.

This is the agent-side half of moving a signed-in session into Ladybird: it
decrypts Chrome's own cookie store, which a browser import feature cannot reach
from inside. The browser half is one MCP call that writes the result.

  python3 -I Meta/Fork/import_chrome_cookies.py [--profile Default] [--host-substring claude] > cookies.json

Then hand cookies.json to the MCP server, for example through the bridge:

  jq -c '{jsonrpc:"2.0",id:1,method:"tools/call",
          params:{name:"cookies",arguments:{action:"import",cookies:.cookies}}}' cookies.json \
    | ladybird-mcp

macOS only. Chrome must allow this terminal to read its Keychain key; the first
run shows a system prompt. Values never print to the terminal: they go only into
the JSON on stdout. Chrome keeps the store open, so this reads a copy.
"""

import argparse
import hashlib
import json
import os
import shutil
import sqlite3
import subprocess
import sys
import tempfile

CHROME = os.path.expanduser("~/Library/Application Support/Google/Chrome")


def keychain_key() -> bytes:
    password = subprocess.run(
        ["security", "find-generic-password", "-wa", "Chrome"],
        capture_output=True, text=True, check=True,
    ).stdout.strip()
    return hashlib.pbkdf2_hmac("sha1", password.encode(), b"saltysalt", 1003, 16)


def decrypt(blob: bytes, key: bytes) -> bytes | None:
    # macOS Chrome cookies start with a version tag, then AES-128-CBC ciphertext.
    if blob[:3] not in (b"v10", b"v11"):
        return None
    result = subprocess.run(
        ["openssl", "enc", "-aes-128-cbc", "-d", "-K", key.hex(), "-iv", "20" * 16, "-nopad"],
        input=blob[3:], capture_output=True,
    )
    data = result.stdout
    if not data:
        return None
    pad = data[-1]
    if 1 <= pad <= 16:
        data = data[:-pad]
    # Chrome 24 and later put a 32-byte hash of the host in front of the value.
    if len(data) > 32:
        data = data[32:]
    return data


def same_site(value: int) -> str:
    # Chrome stores -1 unspecified, 0 none, 1 lax, 2 strict.
    return {0: "none", 1: "lax", 2: "strict"}.get(value, "default")


def read_cookies(profile: str, host_substring: str | None) -> list[dict]:
    store = os.path.join(CHROME, profile, "Cookies")
    if not os.path.exists(store):
        raise SystemExit(f"No cookie store for profile {profile!r} at {store}")

    key = keychain_key()
    work = tempfile.mkdtemp()
    copy = os.path.join(work, "Cookies")
    shutil.copy2(store, copy)

    connection = sqlite3.connect(copy)
    connection.text_factory = bytes
    rows = connection.execute(
        "SELECT host_key, name, path, encrypted_value, is_secure, is_httponly, "
        "samesite, has_expires, expires_utc FROM cookies"
    ).fetchall()
    connection.close()
    shutil.rmtree(work, ignore_errors=True)

    cookies = []
    skipped = 0
    for host, name, path, enc, secure, http_only, samesite, has_expires, expires_utc in rows:
        host = host.decode(errors="replace")
        name = name.decode(errors="replace")
        path = path.decode(errors="replace")
        if host_substring and host_substring not in host:
            continue
        value = decrypt(enc, key)
        if value is None:
            skipped += 1
            continue
        try:
            value = value.decode("utf-8")
        except UnicodeDecodeError:
            skipped += 1
            continue

        cookie = {
            "domain": host,
            "name": name,
            "value": value,
            "path": path or "/",
            "secure": bool(secure),
            "http_only": bool(http_only),
            "same_site": same_site(samesite),
            "host_only": not host.startswith("."),
        }
        if has_expires and expires_utc:
            # Chrome counts microseconds from 1601-01-01; shift to the Unix epoch.
            cookie["expiry"] = int(expires_utc / 1_000_000 - 11_644_473_600)
        cookies.append(cookie)

    print(f"read {len(cookies)} cookies from profile {profile!r}, skipped {skipped}", file=sys.stderr)
    return cookies


def main() -> None:
    parser = argparse.ArgumentParser(description="Export Chrome cookies as Ladybird MCP import JSON.")
    parser.add_argument("--profile", default="Default", help="Chrome profile directory name")
    parser.add_argument("--host-substring", default=None,
                        help="Only cookies whose host contains this text, e.g. claude")
    arguments = parser.parse_args()

    cookies = read_cookies(arguments.profile, arguments.host_substring)
    json.dump({"cookies": cookies}, sys.stdout)
    sys.stdout.write("\n")


if __name__ == "__main__":
    main()
