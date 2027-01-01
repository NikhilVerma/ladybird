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
        # A short text beside the controls is in the outline. Prose is not, and neither are link targets.
        assert 'text "Complete all sections before submitting."' in default, default
        assert "terms of this registration" not in default and "/second.html" not in default, default
        assert "Password" in default and "secret-8127" not in default, default
        name = ref(default, "Name")
        assert "required" in next(line for line in default.splitlines() if f"[{name}]" in line)
        assert client.text("page_read", mode="interactive", region="viewport") == default
        full = client.text("page_read", mode="full", urls=True)
        assert "Complete all sections" in full and "-> /second.html" in full and "source=" not in full, full
        text = client.text("page_read", mode="text")
        assert "Complete all sections" in text and not re.search(r"\[e\d+\]", text), text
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

        # Every field of a form is in the outline, whatever its type, with its label and its value.
        everything = client.text("page_read", region="page")
        for line in [
            'textbox "Date" [REF] value="2027-01-02"',
            'textbox "Time" [REF] value="12:30"',
            'textbox "Month" [REF] value="2027-01"',
            'textbox "Week" [REF] value="2027-W01"',
            'textbox "Moment" [REF] value="2027-01-02T12:30"',
            'spinbutton "Count" [REF] value=7',
            'slider "Level" [REF] value=40',
            'button "Color" [REF] value="#ff0000"',
            'button "Upload" [REF]',
            'searchbox "Find" [REF] value="needle"',
            'textbox "Site" [REF] value="https://example.org/"',
            'textbox "Phone" [REF] value="555"',
            'textbox "Mail" [REF] value="a@example.org"',
        ]:
            pattern = re.escape(line).replace("REF", r"e\d+")
            assert re.search(pattern, everything), (line, everything)
        assert len(re.findall(r"^\s*textbox \[e\d+\]", everything, re.M)) == 1, everything
        for snapshot in (everything, client.text("page_read", mode="full", region="page"), client.text("page_read", mode="text", region="page")):
            assert "hidden-token-4471" not in snapshot, snapshot
        # Refs are short numbers.
        assert all(len(found) <= 5 for found in re.findall(r"\[(e\d+)\]", everything)), everything
        print("PASS: Every form field is listed with its label and value")

        texts = client.text("navigate", url=origin + "/texts.html")
        assert 'text "351 points by"' in texts and 'text "1."' in texts, texts
        assert not re.search(r"^\s*generic \[e\d+\]\s*$", texts, re.M), texts
        assert all(len(found) <= 5 for found in re.findall(r"\[(e\d+)\]", texts)), texts
        targets = client.text("page_read", urls=True)
        assert re.search(r'link "Images" \[e\d+\]$', targets, re.M) and re.search(r'link "More" \[e\d+\]$', targets, re.M), targets
        assert re.search(r'link "Elsewhere" \[e\d+\] -> /second.html$', targets, re.M), targets
        found = client.text("page_find", query="first version")
        assert "its first version was A-0, which ran in 1952." in found, found
        assert found.count("first version") == 1, found
        pre = client.text("page_read", mode="text")
        assert '{\n  "delivery": "",\n  "size": "large"\n}' in pre, pre
        quiet = client.text("navigate", url=origin + "/plain.html", observe="none")
        assert quiet.strip() == f'page {tab} "Plain" {origin}/plain.html', quiet
        plain = client.text("page_read")
        assert "next to nothing to act on" in plain and '  "custname": "Ada",' in plain, plain
        print("PASS: Text beside controls, link targets, search in blocks, preformatted text, and pages without controls")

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
        assert re.search(r"the viewport shows \d+ by \d+ px, from 0 px down a page \d+ px high", viewport), viewport
        ref(client.text("page_read", region="page"), "Bottom marker")
        print("PASS: Viewport clipping and whole-page reading")

    with browser(args, "about:blank", "read") as client:
        client.initialize()
        assert not client.text("tabs_list").strip()
        client.text("page_read", expect_error=True)
        print("PASS: Internal pages are hidden and unreadable")


if __name__ == "__main__":
    run_suite(test)
