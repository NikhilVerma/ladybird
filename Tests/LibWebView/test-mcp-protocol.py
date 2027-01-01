#!/usr/bin/env python3
#
# Copyright (c) 2027-present, the Ladybird developers.
#
# SPDX-License-Identifier: BSD-2-Clause

from mcp_client import ALL
from mcp_client import LEGACY
from mcp_client import MODERN
from mcp_client import browser
from mcp_client import ref
from mcp_client import run_suite

READ = {"tabs_list", "page_read", "page_find", "screenshot"}
NAVIGATE = {"navigate", "tabs"}
INTERACT = {"act", "wait_for", "dialog"}


def check_server(result):
    assert result["serverInfo"]["name"] == "ladybird" and result["serverInfo"]["version"], result
    assert "tools" in result["capabilities"], result
    instructions = result["instructions"].lower()
    assert "untrusted" in instructions and "page_read" in instructions, instructions


def check_tools(client, expected):
    result = client.request("tools/list")
    if client.modern:
        assert type(result["ttlMs"]) is int and result["ttlMs"] >= 0, result
    names = [tool["name"] for tool in result["tools"]]
    assert sorted(names) == sorted(expected), names


def test(args, origin, pages):
    url = origin + "/form.html"
    for version in (*LEGACY, "2099-01-01"):
        with browser(args, url, None) as client:
            check_server(client.initialize(version))
            # The next response must belong to ping, even after an unknown notification.
            client.request("notifications/unknown", notify=True)
            assert client.request("ping") == {}
            check_tools(client, READ)
            client.ready(url)
        print(f"PASS: Legacy negotiation for {version} and notification silence")

    tiers = [
        ("read", READ),
        ("read,navigate", READ | NAVIGATE),
        ("read,navigate,interact", READ | NAVIGATE | INTERACT),
        (ALL, READ | NAVIGATE | INTERACT | {"evaluate"}),
    ]
    for allow, expected in tiers:
        with browser(args, url, allow) as client:
            result = client.discover()
            check_server(result)
            assert MODERN in result["supportedVersions"], result
            check_tools(client, expected)
            client.request("unknown", error=-32601)
            client.send(b"{invalid\n")
            assert client.receive(None)["error"]["code"] == -32700
            client.ready(url)
            submit = ref(client.text("page_read"), "Submit")
            calls = {
                "navigate": {"url": origin + "/second.html"},
                "tabs": {"action": "open", "url": url},
                "act": {"steps": [{"type": "click", "ref": submit}]},
                "wait_for": {"text": "Registration"},
                "dialog": {"action": "dismiss"},
                "evaluate": {"code": "6 * 7"},
            }
            for tool, arguments in calls.items():
                if tool not in expected:
                    reason = client.text(tool, expect_error=True, **arguments).lower()
                    assert any(word in reason for word in ("allow", "permission", "denied", "disabled", "grant")), (
                        reason
                    )
        print(f"PASS: Discovery, protocol errors, and tool permissions for {allow}")


if __name__ == "__main__":
    run_suite(test)
