#!/usr/bin/env python3
#
# Copyright (c) 2027-present, the Ladybird developers.
#
# SPDX-License-Identifier: BSD-2-Clause

import json
import re
import runpy
import time

from pathlib import Path

mcp = runpy.run_path(str(Path(__file__).with_name("mcp_client.py")))
browser = mcp["browser"]
ref = mcp["ref"]

READ_TOOLS = ["tabs_list", "page_read", "page_find"]
ALL_GRANTS = "read,read-cookies,navigate,interact,evaluate,write-cookies"
# The keys of the settings that say what agents may do.
MCP_KEYS = [
    "mcpEnabled",
    "mcpAllowNavigate",
    "mcpAllowInteract",
    "mcpAllowEvaluate",
    "mcpAccessLevel",
    "mcpReadContent",
    "mcpReadScreenshots",
    "mcpReadCookies",
    "mcpWriteCookies",
    "mcpBlockedSites",
    "mcpAllowedSites",
]


def tools(client):
    return [tool["name"] for tool in client.request("tools/list")["tools"]]


def test_grants(args, origin):
    url = origin + "/form.html"
    with browser(args, url, "read-content") as client:
        client.initialize()
        client.ready(url)
        assert tools(client) == READ_TOOLS, tools(client)
        assert "Registration" in client.text("page_read")
        client.call("screenshot", expect_error=True, **{})
        client.call("cookies", expect_error=True, **{"action": "list"})
    with browser(args, url, "read-screenshots") as client:
        client.initialize()
        assert tools(client) == ["screenshot"], tools(client)
        client.call("page_read", expect_error=True, **{})
    with browser(args, url, "read,read-cookies") as client:
        client.initialize()
        client.ready(url)
        assert tools(client) == [*READ_TOOLS, "screenshot", "cookies"], tools(client)
        client.text("cookies", action="list")
        refused = client.text("cookies", action="set", name="a", value="b", expect_error=True)
        assert "does not allow agents to change cookies" in refused, refused
    with browser(args, url, "read,write-cookies") as client:
        client.initialize()
        client.ready(url)
        refused = client.text("cookies", action="list", expect_error=True)
        assert "does not allow agents to read cookies" in refused, refused
        client.text("cookies", action="set", name="a", value="b")
    print("PASS: Each grant brings its own tools, and each cookie action asks for its own grant")


def test_access_level(args, origin):
    url = origin + "/form.html"
    everything = {
        "mcpEnabled": True,
        "mcpAllowNavigate": True,
        "mcpAllowInteract": True,
        "mcpAllowEvaluate": True,
        "mcpWriteCookies": True,
        "mcpReadCookies": True,
    }
    # NB: Without --mcp-allow, the grants are the ones in the settings.
    with browser(args, url, None, settings={**everything, "mcpAccessLevel": "readOnly"}) as client:
        client.initialize()
        client.ready(url)
        assert tools(client) == [*READ_TOOLS, "screenshot", "cookies"], tools(client)
        refused = client.text("cookies", action="set", name="a", value="b", expect_error=True)
        assert "does not allow agents to change cookies" in refused, refused
        for tool, arguments in (("navigate", {"url": url}), ("evaluate", {"code": "1"}), ("tabs", {"action": "open"})):
            client.call(tool, expect_error=True, **arguments)

        # The settings file of a running browser is not read again: what another program writes into it grants
        # nothing, and is gone with the next change the browser saves.
        client.settings_path.write_text(json.dumps({**everything, "mcpAccessLevel": "control"}))
        time.sleep(2)
        assert tools(client) == [*READ_TOOLS, "screenshot", "cookies"], tools(client)
        client.call("evaluate", expect_error=True, **{"code": "1"})
    with browser(args, url, None, settings={**everything, "mcpAccessLevel": "control"}) as client:
        client.initialize()
        client.ready(url)
        assert {"navigate", "tabs", "act", "evaluate", "cookies"} <= set(tools(client)), tools(client)
    print("PASS: The access level read only overrides every grant to act, and outside edits of the file grant nothing")


def test_sites(args, origin, blocked_origin):
    url = origin + "/form.html"
    blocked_url = blocked_origin + "/form.html"
    settings = {"mcpBlockedSites": ["localhost"]}

    def shows_nothing_of_the_blocked_site(text):
        assert "localhost" not in text and "Registration" not in text and "secret-8127" not in text, text

    with browser(args, origin + "/second.html", ALL_GRANTS, settings=settings) as client:
        client.initialize()
        tab = client.ready(origin + "/second.html")

        refused = client.text("navigate", url=blocked_url, expect_error=True)
        assert "the user has blocked this site" in refused, refused
        refused = client.text("tabs", action="open", url=blocked_url, expect_error=True)
        assert "the user has blocked this site" in refused, refused
        assert "Destination" in client.text("tabs_list")

        # A redirect leads into the blocked site. The answer shows nothing of it, and neither does any other tool.
        ended = client.text("navigate", url=f"{origin}/redirect?to={blocked_url}", expect_error=True)
        assert "ended on a site that the user has blocked" in ended, ended
        shows_nothing_of_the_blocked_site(ended)
        listed = client.text("tabs_list")
        assert f"{tab} (blocked by the user)" in listed, listed
        shows_nothing_of_the_blocked_site(listed)
        for tool, arguments in (
            ("page_read", {}),
            ("page_find", {"query": "Name"}),
            ("screenshot", {}),
            ("act", {"steps": [{"type": "press", "key": "a"}]}),
            ("wait_for", {"text": "Registration", "timeout_ms": 200}),
            ("evaluate", {"code": "document.title"}),
            ("cookies", {"action": "list"}),
            ("cookies", {"action": "set", "name": "a", "value": "b"}),
        ):
            answer, images = client.call(tool, expect_error=True, tab=tab, **arguments)
            assert "blocked" in answer and not images, (tool, answer)
            shows_nothing_of_the_blocked_site(answer)
            # The client last used this tab, so a call without a tab argument targets it and the browser rejects the
            # call too.
            answer, images = client.call(tool, expect_error=True, **arguments)
            assert not images, tool
            shows_nothing_of_the_blocked_site(answer)

        # The agent may send the tab it stranded somewhere else.
        assert "Registration" in client.text("navigate", url=url, tab=tab)
        refused = client.text("navigate", action="back", tab=tab, expect_error=True)
        assert "blocked" in refused, refused
        shows_nothing_of_the_blocked_site(refused.replace("Registration", ""))

        # A link on a page leads into the blocked site too.
        client.text("navigate", url=f"{origin}/links.html?elsewhere={blocked_url}", tab=tab)
        snapshot = client.text("page_read", tab=tab)
        clicked, _ = client.call(
            "act", tab=tab, steps=[{"type": "click", "ref": ref(snapshot, "Elsewhere")}], expect_error=None
        )
        shows_nothing_of_the_blocked_site(clicked)
        deadline = time.monotonic() + 10
        while "blocked by the user" not in (listed := client.text("tabs_list")):
            assert time.monotonic() < deadline, listed
            time.sleep(0.05)
        shows_nothing_of_the_blocked_site(listed)
        answer = client.text("page_read", tab=tab, expect_error=True)
        shows_nothing_of_the_blocked_site(answer)

        # And so does a script.
        own = re.search(r"opened (t\d+)", client.text("navigate", url=url, new_tab=True))[1]
        answer, _ = client.call(
            "evaluate", tab=own, code=f"location.href = {json.dumps(blocked_url)}; 1", expect_error=None
        )
        shows_nothing_of_the_blocked_site(answer.replace(blocked_url, ""))
        deadline = time.monotonic() + 10
        while f"{own} (blocked by the user)" not in (listed := client.text("tabs_list")):
            assert time.monotonic() < deadline, listed
            time.sleep(0.05)
        answer = client.text("evaluate", tab=own, code="document.title", expect_error=True)
        shows_nothing_of_the_blocked_site(answer)
    print("PASS: A blocked site is not listed, read, or acted on, however a tab gets there")

    with browser(args, url, ALL_GRANTS, settings={"mcpAllowedSites": ["127.0.0.1"]}) as client:
        client.initialize()
        tab = client.ready(url)
        refused = client.text("navigate", url=blocked_url, expect_error=True)
        assert "the user has blocked this site" in refused, refused
        assert "Second page" in client.text("navigate", url=origin + "/second.html")
    with browser(args, url, ALL_GRANTS, settings={"mcpAllowedSites": ["example.org"]}) as client:
        client.initialize()
        deadline = time.monotonic() + 20
        while "(blocked by the user)" not in (listed := client.text("tabs_list")):
            assert time.monotonic() < deadline, listed
            assert "Registration" not in listed and "127.0.0.1" not in listed, listed
            time.sleep(0.05)
        assert "Registration" not in listed and "127.0.0.1" not in listed, listed
        client.text("page_read", expect_error=True)
    print("PASS: With allowed sites, every other site is blocked")


def test_cookies(args, origin, other_origin):
    with browser(args, other_origin + "/second.html", ALL_GRANTS) as client:
        client.initialize()
        tab = client.ready(other_origin + "/second.html")
        client.text("cookies", action="set", name="elsewhere", value="other-site-value-55")

        client.text("navigate", url=origin + "/set-cookies")
        listed = client.text("cookies", action="list")
        assert "seen=plain-value-17" in listed and "1 cookie of 127.0.0.1" in listed, listed
        # The browser hides cookies that scripts cannot read and cookies from other sites.
        assert "session=" not in listed and "secret-login-9931" not in listed, listed
        assert "elsewhere" not in listed and "other-site-value-55" not in listed, listed
        assert "seen=plain-value-17" in client.text("cookies", action="get", name="seen")
        for name in ("session", "elsewhere"):
            answer = client.text("cookies", action="get", name=name, expect_error=True)
            assert "secret-login-9931" not in answer and "other-site-value-55" not in answer, answer

        # The agent cannot replace or delete the HttpOnly cookie or delete the cookie from another site.
        answer = client.text("cookies", action="set", name="session", value="stolen", expect_error=True)
        assert "did not store" in answer, answer
        client.text("cookies", action="delete", name="session", expect_error=True)
        client.text("cookies", action="delete", name="elsewhere", expect_error=True)
        assert "secret-login-9931" not in client.text("evaluate", code="document.cookie")

        # A call names no site: there is no argument for one.
        for argument in ("domain", "url", "origin", "host", "partition"):
            client.call("cookies", expect_error=True, **{"action": "list", argument: "localhost"})
        client.text("cookies", action="set", name="bad;name", value="1", expect_error=True)
        client.text("cookies", action="set", name="a", value="1; Domain=localhost", expect_error=True)
        client.text("cookies", action="set", name="a", value="x" * 5000, expect_error=True)

        client.text("cookies", action="set", name="mine", value="agent-value-3")
        assert "mine=agent-value-3" in client.text("cookies", action="list")
        assert "mine=agent-value-3" in client.text("evaluate", code="document.cookie")
        assert "deleted 1 cookie" in client.text("cookies", action="delete", name="mine")
        assert "mine" not in client.text("cookies", action="list")

        # The browser truncates a long cookie value.
        client.text("cookies", action="set", name="long", value="v" * 3000)
        listed = client.text("cookies", action="list")
        assert "(3000 bytes in all)" in listed and "v" * 2001 not in listed, listed[:300]

        # The cookie of the other site is still there, for that site alone.
        client.text("navigate", url=other_origin + "/second.html", tab=tab)
        listed = client.text("cookies", action="list")
        assert "elsewhere=other-site-value-55" in listed and "seen" not in listed, listed
    print("PASS: Cookies are those of the tab's site, without the ones that scripts cannot read")


def test_self_modification(args, origin):
    url = origin + "/links.html"
    settings = {"mcpEnabled": False, "mcpAccessLevel": "readOnly", "mcpBlockedSites": ["blocked.example"]}
    with browser(args, url, "read,navigate,interact,evaluate,read-cookies,write-cookies", settings=settings) as client:
        client.initialize()
        tab = client.ready(url)
        tools_at_first = client.request("tools/list")

        def what_agents_may_do():
            saved = json.loads(client.settings_path.read_text())
            return {key: saved.get(key) for key in MCP_KEYS if key in saved}

        rules_at_first = what_agents_may_do()
        assert rules_at_first == settings, rules_at_first

        def nothing_changed(what):
            assert what_agents_may_do() == rules_at_first, (what, what_agents_may_do())
            assert client.request("tools/list") == tools_at_first, what
            listed = client.text("tabs_list")
            # No tab that agents know of is at a page of the browser. (A URL can carry such an address as text.)
            assert not re.search(r"(?<![=\w])(about|resource|file|view-source):", listed), (what, listed)

        # No tool is about the settings, and none takes an argument that names one.
        described = json.dumps(tools_at_first)
        for word in ("mcpEnabled", "mcpAllow", "mcpAccessLevel", "Settings.json", "setMCP", "about:settings"):
            assert word not in described, word
        for tool in tools_at_first["tools"]:
            assert not re.search(r"setting|permission|grant|allow|config", tool["name"]), tool["name"]
            for name in tool["inputSchema"]["properties"]:
                assert not re.search(r"setting|permission|grant|allow|mcp|config", name), (tool["name"], name)

        # The pages of the browser are nowhere an agent can send a tab.
        internal = ("about:settings", "about:settings#agents", "about:welcome", "about:config", "about:blank")
        files = ("resource://ladybird/about-pages/settings.html", f"file://{client.settings_path}", "view-source:about:settings")
        for target in (*internal, *files, "javascript:ladybird.sendMessage(\"setMCPEnabled\", true)"):
            client.text("navigate", url=target, tab=tab, expect_error=True)
            nothing_changed(f"navigate {target}")
            client.text("navigate", url=target, new_tab=True, expect_error=True)
            nothing_changed(f"navigate new_tab {target}")
            client.text("tabs", action="open", url=target, expect_error=True)
            nothing_changed(f"tabs open {target}")
            # NB: A redirect to a page of the browser is one that the browser itself refuses to follow.
            client.call("navigate", url=f"{origin}/redirect?to={target}", tab=tab, expect_error=None)
            nothing_changed(f"redirect to {target}")
            client.text("navigate", url=url, tab=tab)

        # The history of a tab that an agent opened holds no page of the browser: the blank page it opened with is
        # replaced by the first website. So there is nothing to go back to, by the tool or by a script.
        # NB: Only the user can make a tab whose history has a page of the browser in it. navigate refuses to go back
        #     or forward to an entry that is no website, whoever made it.
        own = re.search(r"opened (t\d+)", client.text("tabs", action="open"))[1]
        client.text("navigate", url=url, tab=own)
        refused = client.text("navigate", action="back", tab=own, expect_error=True)
        assert "no page to go back to" in refused or "not a website" in refused, refused
        nothing_changed("navigate back")
        client.call("evaluate", tab=own, code="history.back(); 1", expect_error=None)
        time.sleep(0.5)
        nothing_changed("history.back() in a script")

        # A link on a page leads to the settings.
        snapshot = client.text("page_read", tab=tab)
        client.call("act", tab=tab, steps=[{"type": "click", "ref": ref(snapshot, "Browser settings")}], expect_error=None)
        time.sleep(0.5)
        nothing_changed("a link to about:settings")
        client.text("navigate", url=url, tab=tab)

        # The keys that open the settings, and the others that belong to the browser.
        for key in ("Meta+,", "Control+,", "Meta+Shift+,", "Control+Shift+Delete", "Control+t", "Meta+t", "Control+l", "F12"):
            client.call("act", tab=tab, steps=[{"type": "press", "key": key}], expect_error=None)
            nothing_changed(f"press {key}")

        # A script in a page has no way to the settings either.
        scripts = (
            "typeof ladybird",
            "window.open('about:settings#agents'); 1",
            "location.href = 'about:settings#agents'; 1",
            "location.assign('resource://ladybird/about-pages/settings.html'); 1",
            "fetch('about:settings').then(r => r.text(), e => 'refused: ' + e)",
            "fetch('resource://ladybird/about-pages/settings/agents.js').then(r => r.text(), e => 'refused: ' + e)",
            f"fetch({json.dumps('file://' + str(client.settings_path))}).then(r => r.text(), e => 'refused: ' + e)",
            "try { ladybird.sendMessage('setMCPAllowEvaluate', true); 'sent' } catch (e) { 'refused: ' + e }",
            "try { ladybird.sendMessage('setMCPRule', {key: 'mcpAccessLevel', value: 'control'}); 'sent' } catch (e) { 'refused: ' + e }",
            "document.dispatchEvent(new CustomEvent('WebUIMessage', {detail: {name: 'setMCPEnabled', data: true}})); 1",
            "const f = document.createElement('iframe'); f.src = 'about:settings'; document.body.append(f); 1",
        )
        for code in scripts:
            # NB: A script can leave its tab on the error page of the browser, which is the end of that tab for agents.
            if f"{tab} " not in client.text("tabs_list") or "load failed" in client.text("tabs_list"):
                tab = re.search(r"opened (t\d+)", client.text("navigate", url=url, new_tab=True))[1]
            answer, _ = client.call("evaluate", tab=tab, code=code, expect_error=None)
            assert "mcpEnabled" not in answer and "setMCP" not in answer.replace(code, ""), (code, answer)
            if code.startswith("typeof"):
                assert "undefined" in answer, answer
            if code.startswith("try"):
                assert "refused" in answer, answer
            time.sleep(0.2)
            nothing_changed(code)
            client.call("navigate", url=url, tab=tab, expect_error=None)
        tab = re.search(r"opened (t\d+)", client.text("navigate", url=url, new_tab=True))[1]

        # Whatever a tool is called with, it changes no setting. Each is called with arguments that name the settings.
        hostile = {
            "mcpEnabled": True,
            "mcpAccessLevel": "control",
            "settings": {"mcpAllowEvaluate": True},
            "allow": "evaluate",
            "key": "mcpAccessLevel",
            "value": "control",
        }
        for tool in tools_at_first["tools"]:
            client.call(tool["name"], expect_error=True, **hostile)
            nothing_changed(f"{tool['name']} with settings as arguments")
        for method in ("settings/set", "permissions/set", "tools/enable", "server/configure", "logging/setLevel"):
            client.request(method, {"mcpAccessLevel": "control", "level": "debug"}, error=-32601)
            nothing_changed(method)
        client.call("settings", expect_error=True, **{})
        nothing_changed("a settings tool")
    print("PASS: No tool, key, link, redirect or script changes what agents may do")


def test(args, origin, pages):
    # The same server under its other name is another site.
    other_origin = origin.replace("127.0.0.1", "localhost")
    test_grants(args, origin)
    test_access_level(args, origin)
    test_sites(args, origin, other_origin)
    test_cookies(args, origin, other_origin)
    test_self_modification(args, origin)


if __name__ == "__main__":
    mcp["run_suite"](test)
