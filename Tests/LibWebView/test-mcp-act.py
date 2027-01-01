#!/usr/bin/env python3
#
# Copyright (c) 2027-present, the Ladybird developers.
#
# SPDX-License-Identifier: BSD-2-Clause

import re
import time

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
            dialog = re.search(r"dialog open \[(d\d+)\]", event)[1]
            # An answer names the dialog it is for: none, or another, answers nothing.
            error = client.text("dialog", action=action, expect_error=True)
            assert "id" in error, error
            error = client.text("dialog", action=action, id="d999999", expect_error=True)
            assert dialog in error and "Nothing was answered" in error, error
            if button != "Prompt":
                error = client.text("dialog", action="accept", id=dialog, text="x", expect_error=True)
                assert "Nothing was answered" in error, error
            client.text("dialog", action=action, id=dialog, **({"text": answer} if button == "Prompt" else {}))
            client.text("wait_for", text=answer)
            assert answer in client.text("page_read")
        assert "42" in client.text("evaluate", code="6 * 7")
        print("PASS: Alert, confirm, prompt, and script evaluation")

        guards_url = origin + "/guards.html"

        def act(steps, **kwargs):
            return client.text("act", steps=steps, **kwargs)

        def script(code):
            return client.text("evaluate", code=code).partition("\n")[2]

        guards = navigate("guards")
        field = ref(guards, "Field")
        # The keys that use the clipboard are refused before any step runs.
        for key in ("Control+v", "Mod+c", "Meta+x", "Shift+Insert"):
            error = act([{"type": "fill", "ref": field, "text": "untouched"}, {"type": "press", "key": key}], expect_error=True)
            assert "clipboard" in error and "No step ran" in error, error
        assert script("document.getElementById('field').value") == "", "A refused call changed the page"
        # The page gets a chord, and the browser does not act on it: Alt+ArrowLeft is no step back in the history.
        result = act([{"type": "press", "ref": field, "key": "Alt+ArrowLeft"}, {"type": "press", "ref": field, "key": "Control+a"}])
        assert "navigated" not in result, result
        assert guards_url in client.text("tabs_list")
        assert script("document.getElementById('log').textContent") == "chord ctrl+a"
        assert script("history.length > 1") == "true"
        print("PASS: Clipboard keys are refused and browser shortcuts do nothing")

        # A long text arrives whole and in order, a few keys at a time.
        long_text = "".join(chr(ord("a") + index % 26) for index in range(300))
        act([{"type": "type", "ref": field, "text": long_text}], observe="none")
        assert script("document.getElementById('field').value") == long_text
        for steps, problem in [
            ([{"type": "type", "text": "x" * 10001}], "10000"),
            ([{"type": "type", "text": "x" * 6000}, {"type": "type", "text": "x" * 6000}], "10000"),
            ([{"type": "fill", "ref": field}], "needs text"),
            ([{"type": "fill", "ref": field, "text": 5}], "string"),
            ([{"type": "click", "ref": field, "nonsense": 1}], "nonsense"),
            ([{"type": "click", "x": "12", "y": 3}], "number"),
            ([{"type": "click", "x": 1e300, "y": 3}], "number"),
            ([{"type": "click"}], "needs a ref"),
            ([{"type": "fill", "ref": field, "text": "y" * 50001}], "too long"),
        ]:
            error = act([{"type": "fill", "ref": field, "text": "changed"}, *steps], expect_error=True)
            assert problem in error and "No step ran" in error, (problem, error)
        assert script("document.getElementById('field').value") == long_text, "A refused call changed the page"
        error = act([{"type": "click", "x": 5000, "y": 5000}], expect_error=True)
        assert "outside the viewport" in error, error
        print("PASS: A call is checked whole before it runs, and typing has a budget")

        # Keys go to the element that the step names, or nowhere.
        error = act([{"type": "type", "ref": ref(guards, "Jumpy"), "text": "secret"}], expect_error=True)
        assert "focus" in error, error
        assert script("document.getElementById('other').value") == ""
        twins = ref(guards, "Twins")
        error = act([{"type": "select", "ref": twins, "value": "Same"}], expect_error=True)
        assert "2 options" in error, error
        act([{"type": "select", "ref": twins, "value": "b"}])
        assert script("document.querySelector('select').value") == "b"
        act([{"type": "select", "ref": twins, "value": "Unique"}])
        assert script("document.querySelector('select').value") == "c"
        print("PASS: Keys need the focus, and an option must be the only match")

        # A script runs once, whatever it does.
        error = client.text("evaluate", code="window.runs += 1; throw new EvalError('blocked?')", expect_error=True)
        assert "EvalError" in error, error
        assert script("window.runs") == "1"
        assert script("window.runs += 1") == "2"
        print("PASS: A script runs exactly once")

        # A ref cannot identify a node on a replacement page. A zero timeout skips the wait.
        started = time.monotonic()
        client.text("wait_for", text="Never present", timeout_ms=0, expect_error=True)
        assert time.monotonic() - started < 2
        # Scrolling an element out of the viewport hides it from view but leaves it in the page.
        client.text("evaluate", code="document.body.style.paddingBottom = '5000px'; scrollTo(0, 4000); 1")
        client.text("wait_for", ref=field, state="hidden", timeout_ms=3000)
        client.text("wait_for", ref=field, state="visible", timeout_ms=300, expect_error=True)
        client.text("evaluate", code="scrollTo(0, 0); 1")
        client.text("wait_for", ref=field, state="visible", timeout_ms=3000)
        client.text("evaluate", code="setTimeout(() => location.href = 'second.html?late', 300); 1")
        error = client.text("wait_for", ref=field, state="hidden", timeout_ms=5000, expect_error=True)
        assert "another page" in error, error
        print("PASS: Waits follow the document and the viewport")

        # The browser skips the remaining steps after a step navigates away.
        guards = navigate("guards")
        result = act(
            [{"type": "click", "ref": ref(guards, "Leave")}, {"type": "type", "text": "secret"}, {"type": "press", "key": "Enter"}],
            expect_error=True,
        )
        assert "navigated: 2 steps not run, read the new page" in result and "Second page" in result, result
        assert script("document.body.textContent.includes('secret')") == "false"
        print("PASS: A batch stops when the tab goes elsewhere")

        # A failed load leaves the tab on a browser error page outside any website. The agent can still navigate
        # elsewhere.
        refused = "http://127.0.0.1:1/"
        error = client.text("navigate", url=refused, expect_error=True)
        assert error.startswith(f"could not load {refused}"), error
        failed = re.search(rf"^(t\d+) \(load failed\) {re.escape(refused)}", client.text("tabs_list"), re.M)
        assert failed and failed[1] == original, client.text("tabs_list")
        for tool, arguments in [
            ("page_read", {}),
            ("page_find", {"query": "a"}),
            ("act", {"steps": [{"type": "press", "key": "Tab"}]}),
            ("evaluate", {"code": "1"}),
            ("wait_for", {"url": "127.0.0.1"}),
            ("screenshot", {}),
        ]:
            for tab in ({}, {"tab": original}):
                error = client.text(tool, expect_error=True, **arguments, **tab)
                assert "the page failed to load; navigate somewhere else" in error, (tool, error)
        error = client.text("navigate", action="reload", expect_error=True)
        assert error.startswith(f"could not load {refused}"), error
        assert "Second page" in client.text("navigate", action="back")
        client.text("navigate", url=refused, expect_error=True)
        navigate("guards")
        print("PASS: A tab whose page failed to load can only be sent somewhere else")

        with browser(args, guards_url, "navigate,interact,evaluate") as blind:
            blind.discover()
            time.sleep(2)
            secret = "guards.html"
            answers = [
                blind.text("wait_for", url=secret, timeout_ms=0, expect_error=True),
                blind.text("wait_for", url="no-such-page", timeout_ms=0, expect_error=True),
                blind.text("act", steps=[{"type": "press", "key": "Tab"}, {"type": "press", "key": "a"}]),
                blind.text("act", steps=[{"type": "click", "ref": "e1"}], expect_error=True),
                blind.text("evaluate", code="location.href"),
                blind.text("evaluate", code="throw new Error(location.href)", expect_error=True),
            ]
            assert "permission denied" in answers[0] and answers[0] == answers[1], answers[:2]
            for answer in answers:
                assert secret not in answer and "127.0.0.1" not in answer and "Guards" not in answer, answer
        print("PASS: Without the read tier, no URL, text or state of a page comes back")

        navigate("dialogs")
        client.text("tabs", action="open", url=url)
        opened = client.ready(url)
        assert opened != original
        client.text("tabs", action="close", id=original, expect_error=True)
        closed = client.text("tabs", action="close", id=opened)
        assert f"closed {opened}" in closed and f"active tab: {original} " in closed, closed
        remaining = client.text("tabs_list")
        assert re.findall(r"\bt\d+\b", remaining) == [original], remaining
        print("PASS: Only the tab opened by the client can be closed")


if __name__ == "__main__":
    run_suite(test)
