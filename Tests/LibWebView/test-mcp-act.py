#!/usr/bin/env python3
#
# Copyright (c) 2027-present, the Ladybird developers.
#
# SPDX-License-Identifier: BSD-2-Clause

import re

from mcp_client import browser
from mcp_client import ref
from mcp_client import run_suite


def test(args, origin, pages):
    url = origin + "/second.html"
    with browser(args, url) as client:
        client.discover()
        original = client.ready(url)

        def navigate(page):
            snapshot = client.text("navigate", url=f"{origin}/{page}.html")
            assert f"{origin}/{page}.html" in snapshot, snapshot
            return snapshot

        def click(target, **kwargs):
            return client.text("act", steps=[{"type": "click", "ref": target}], **kwargs)

        form = navigate("form")
        diff = client.text("act", steps=[{"type": "check", "ref": ref(form, "Newsletter")}])
        assert re.search(r"^\+.*Newsletter.*checked", diff, re.M) and re.search(r"^-.*Newsletter", diff, re.M), diff
        name = ref(form, "Name")
        client.text(
            "act",
            steps=[
                {"type": "fill", "ref": name, "text": "Old"},
                {"type": "fill", "ref": name, "text": "Ada"},
                {"type": "press", "key": "End"},
                {"type": "type", "text": "X"},
                {"type": "press", "key": "Tab"},
            ],
        )
        focused = client.text("page_read")
        assert re.search(r"Password.*focused", focused) and "secret-8127" not in focused, focused
        client.text(
            "act",
            steps=[
                {"type": "click", "ref": ref(form, "Plus")},
                {"type": "select", "ref": ref(form, "Country"), "value": "de"},
                {"type": "fill", "ref": ref(form, "Notes"), "text": "Hello"},
                {"type": "click", "ref": ref(form, "Submit")},
            ],
        )
        submitted = client.text("page_read", mode="full")
        for value in ("name=AdaX", "news=on", "plan=plus", "country=de", "notes=Hello", "password=provided"):
            assert value in submitted, submitted
        assert "secret-8127" not in submitted
        print("PASS: Form editing, keyboard input, selection, submission, and checkbox diff")

        destination = origin + "/second.html?source=registration"
        result = click(ref(form, "Continue"))
        assert f"navigated -> {destination}" in result, result
        client.text("wait_for", url=destination)
        assert "Second page" in client.text("page_read")
        print("PASS: Link navigation and URL wait")

        modal = navigate("modal")
        purchase = ref(modal, "Purchase")
        error = click(purchase, expect_error=True)
        assert "covered" in error and "Cookie consent" in error, error
        click(ref(modal, "Accept cookies"))
        assert "Purchased" not in client.text("page_read")
        click(purchase)
        assert "Purchased" in client.text("page_read")
        print("PASS: The dialog blocks clicks until dismissed")

        navigate("long")
        bottom = ref(client.text("page_read", region="page"), "Bottom marker")
        client.text("act", steps=[{"type": "scroll", "ref": bottom}])
        assert "Bottom marker" in client.text("page_read")
        start = ref(navigate("delay"), "Start")
        click(start)
        client.text("wait_for", text="Finished", timeout_ms=5000)
        assert "Finished" in client.text("page_read")
        error = click(start, expect_error=True)
        assert "stale" in error and start in error and "page_read" in error, error
        client.text("wait_for", text="Never present", timeout_ms=200, expect_error=True)
        print("PASS: Scroll, delayed change, timeout, and stale reference")

        dialogs = navigate("dialogs")
        for button, question, action, answer in [
            ("Alert", "Notice", "accept", "Acknowledged"),
            ("Confirm", "Proceed?", "dismiss", "Canceled"),
            ("Prompt", "Your name?", "accept", "Grace"),
        ]:
            event = click(ref(dialogs, button))
            assert "dialog open" in event and question in event, event
            client.text("dialog", action=action, **({"text": answer} if button == "Prompt" else {}))
            client.text("wait_for", text=answer)
            assert answer in client.text("page_read")
        assert "42" in client.text("evaluate", code="6 * 7")
        print("PASS: Alert, confirm, prompt, and script evaluation")

        client.text("tabs", action="open", url=url)
        opened = client.ready(url)
        assert opened != original
        client.text("tabs", action="close", id=original, expect_error=True)
        client.text("tabs", action="close", id=opened)
        remaining = client.text("tabs_list")
        assert re.findall(r"\bt\d+\b", remaining) == [original], remaining
        print("PASS: Only the tab opened by the client can be closed")


if __name__ == "__main__":
    run_suite(test)
