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
            'textbox "Date" [REF] type=date min=2027-01-01 max=2027-12-31 value="2027-01-02"',
            'textbox "Time" [REF] type=time min=11:00 max=21:00 step=900 value="12:30"',
            'textbox "Month" [REF] type=month value="2027-01"',
            'textbox "Week" [REF] type=week value="2027-W01"',
            'textbox "Moment" [REF] type=datetime-local value="2027-01-02T12:30"',
            'spinbutton "Count" [REF] type=number min=1 max=10 value=7',
            'slider "Level" [REF] type=range min=0 max=50 step=5 value=40',
            'button "Color" [REF] type=color value="#ff0000"',
            'button "Upload" [REF] type=file',
            'searchbox "Find" [REF] value="needle"',
            'textbox "Site" [REF] type=url value="https://example.org/"',
            'textbox "Phone" [REF] type=tel value="555"',
            'textbox "Mail" [REF] type=email value="a@example.org"',
        ]:
            pattern = re.escape(line).replace("REF", r"e\d+")
            assert re.search(pattern, everything), (line, everything)
        assert len(re.findall(r"^\s*textbox \[e\d+\]", everything, re.M)) == 1, everything
        for snapshot in (everything, client.text("page_read", mode="full", region="page"), client.text("page_read", mode="text", region="page")):
            assert "hidden-token-4471" not in snapshot, snapshot
        # Refs are short numbers.
        assert all(len(found) <= 5 for found in re.findall(r"\[(e\d+)\]", everything)), everything
        # A plain text field has no kind to print, and a field without limits prints none.
        assert re.search(r'textbox "Name" \[e\d+\] required', everything), everything
        assert re.search(r"^\s*textbox \[e\d+\] type=time$", everything, re.M), everything
        print("PASS: Every form field is listed with its label, its kind, its limits, and its value")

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
        assert re.search(r"\d+ more lines? outside the viewport, \d+ below", viewport), viewport
        assert "hides" not in viewport, viewport
        print("PASS: Viewport clipping and whole-page reading")

        # Links that the page parks at a negative position are no lines "outside the viewport": no scroll shows them.
        parked = client.text("navigate", url=origin + "/parked.html")
        note = next(line for line in parked.splitlines() if line.startswith("--- the viewport"))
        assert "shows the whole page" in note and "outside the viewport" not in note, note
        assert "3 more lines in parts that the page hides or keeps off the page, which no scroll shows (3 links)" in note, note
        assert "Shown link" in parked and "Parked one" not in parked, parked
        assert "Parked one" in client.text("page_read", region="page")
        # The html element of this page is as high as the viewport, and the page goes on below it.
        tall = client.text("navigate", url=origin + "/parked.html?tall")
        note = next(line for line in tall.splitlines() if line.startswith("--- the viewport"))
        height = re.search(r"from 0 px down a page (\d+) px high", note)
        assert height and int(height[1]) >= 3000, note
        assert "1 more line outside the viewport, 1 below (1 link)" in note, note
        assert "3 more lines in parts that the page hides or keeps off the page, which no scroll shows (3 links)" in note, note
        print("PASS: The cut note tells lines below the viewport from lines the page hides, and gives the page height")

        # An answer of navigate leads with the main content and folds the site menu into one line.
        article = client.text("navigate", url=origin + "/article.html")
        body = article[article.index("<page-content") :].splitlines()
        assert body[1].startswith("main"), article
        folded = next(line.strip() for line in body if line.strip().startswith("navigation"))
        site = ref(article, "Site")
        assert folded == f'navigation "Site" [{site}] (6 links): page_read scope="{site}" to expand', folded
        assert "Weather" not in article and "Analytical Engine" in article and "Source" in article, article
        assert "main content comes first" in article, article
        expanded = client.text("page_read", scope=site)
        assert all(name in expanded for name in ("Home", "News", "Sport", "Weather", "Travel", "Culture")), expanded
        # A plain page_read prints the page in its own order, with the menu open.
        plain_read = client.text("page_read")
        assert "Weather" in plain_read and "to expand" not in plain_read, plain_read
        assert plain_read.index("navigation") < plain_read.index("main"), plain_read
        print("PASS: An answer of navigate leads with the main content and folds the navigation")

    with browser(args, "about:blank", "read") as client:
        client.initialize()
        assert not client.text("tabs_list").strip()
        client.text("page_read", expect_error=True)
        print("PASS: Internal pages are hidden and unreadable")


if __name__ == "__main__":
    run_suite(test)
