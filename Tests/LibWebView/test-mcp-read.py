#!/usr/bin/env python3
#
# Copyright (c) 2027-present, the Ladybird developers.
#
# SPDX-License-Identifier: BSD-2-Clause

import base64
import re

from mcp_client import browser
from mcp_client import ref
from mcp_client import run_suite


def test(args, origin, pages):
    url = origin + "/form.html"
    with browser(args, url, "read,navigate") as client:
        client.initialize()
        tab = client.ready(url)
        tabs = client.text("tabs_list")
        assert "Registration" in tabs and "active" in tabs, tabs
        default = client.text("page_read", tab=tab)
        assert f'page {tab} "Registration" {url}' in default, default
        assert f'<page-content origin="{origin}">' in default and default.rstrip().endswith("</page-content>"), default
        assert "Complete all sections" not in default and "/second.html" not in default, default
        assert "Password" in default and "secret-8127" not in default, default
        name = ref(default, "Name")
        assert "required" in next(line for line in default.splitlines() if f"[{name}]" in line)
        assert client.text("page_read", mode="interactive", region="viewport") == default
        full = client.text("page_read", mode="full", urls=True)
        assert "Complete all sections" in full and "-> /second.html" in full and "source=" not in full, full
        text = client.text("page_read", mode="text")
        assert "Complete all sections" in text and not re.search(r"\[e\d+(?:p\d+)?\]", text), text
        assert "secret-8127" not in full + text + client.text("page_find", query="Password")
        scoped = client.text("page_read", scope=name)
        assert f"[{name}]" in scoped and "Newsletter" not in scoped, scoped
        short = client.text("page_read", mode="full", max_chars=180)
        assert len(short) < len(full) and "Continue" not in short and "page_read" in short, short
        assert short.rstrip().endswith("</page-content>"), short
        found = client.text("page_find", query="nEwSl", role="checkbox")
        assert ref(found, "Newsletter") == ref(default, "Newsletter") and "main" in found, found
        assert "Newsletter" not in client.text("page_find", query="Newsletter", role="button")
        limited = client.text("page_find", query="s", role="radio", max_results=1)
        assert ("Basic" in limited) != ("Plus" in limited), limited
        print("PASS: Tab, snapshot modes, scope, truncation, search, and password redaction")

        _, images = client.call("screenshot", max_width=320)
        [(mime, data)] = images
        assert mime in ("image/png", "image/jpeg"), mime
        assert data.startswith(b"\x89PNG\r\n\x1a\n" if mime == "image/png" else b"\xff\xd8")
        # Use the browser as the image decoder, as in the WebDriver screenshot test.
        encoded = base64.b64encode(data).decode()
        (pages / "decode.html").write_text(f"""<!doctype html>
<title>Decode</title>
<h1>Waiting</h1>
<img onload="document.querySelector('h1').textContent = this.naturalWidth + 'x' + this.naturalHeight"
     src="data:{mime};base64,{encoded}">
""")
        client.text("navigate", url=origin + "/decode.html")
        decoded = client.text("page_read")
        size = re.search(r'heading "(\d+)x(\d+)"', decoded)
        assert size and 0 < int(size[1]) <= 320 and int(size[2]) > 0, decoded[:500]
        print("PASS: The screenshot decodes at the requested width limit")

        client.text("navigate", url=origin + "/long.html")
        viewport = client.text("page_read")
        assert "Top marker" in viewport and "Bottom marker" not in viewport and "page_read" in viewport, viewport
        ref(client.text("page_read", region="page"), "Bottom marker")
        print("PASS: Viewport clipping and whole-page reading")

    with browser(args, "about:blank", "read") as client:
        client.initialize()
        assert not client.text("tabs_list").strip()
        client.text("page_read", expect_error=True)
        print("PASS: Internal pages are hidden and unreadable")


if __name__ == "__main__":
    run_suite(test)
