/*
 * Copyright (c) 2027-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Error.h>
#include <AK/String.h>
#include <AK/StringView.h>
#include <AK/Vector.h>

namespace WebView::MCP {

// What an MCP client may do with the browser. The browser enforces this: a tool outside the allowed tiers is neither
// listed nor run, and a site outside the allowed ones is neither listed, read, nor acted on.
struct Permissions {
    enum class Tier : u8 {
        Read,
        Screenshot,
        // Reading cookies, writing them or importing them: the one tool for all three asks for the grant that each of
        // its actions needs.
        Cookies,
        Navigate,
        Interact,
        Evaluate,
    };

    // The text, the structure and the address of pages.
    bool read { true };
    bool screenshots { true };
    bool read_cookies { false };
    bool navigate { false };
    bool interact { false };
    bool evaluate { false };
    bool write_cookies { false };
    // Loading cookies for any site into the browser, HttpOnly cookies among them. The cookies of another browser sign
    // this browser in wherever that browser is signed in, so this grant is apart from the grant to change cookies.
    bool import_cookies { false };

    // The hosts that agents may not use, and, if there are any, the only hosts that they may use. A host stands for its
    // subdomains too. The hosts are in lower case.
    Vector<String> blocked_sites;
    Vector<String> allowed_sites;

    bool allows(Tier tier) const
    {
        switch (tier) {
        case Tier::Read:
            return read;
        case Tier::Screenshot:
            return screenshots;
        case Tier::Cookies:
            return read_cookies || write_cookies || import_cookies;
        case Tier::Navigate:
            return navigate;
        case Tier::Interact:
            return interact;
        case Tier::Evaluate:
            return evaluate;
        }
        VERIFY_NOT_REACHED();
    }

    // Takes away everything that changes a page, a tab or a cookie. This is the access level "read only".
    void forbid_control()
    {
        navigate = false;
        interact = false;
        evaluate = false;
        write_cookies = false;
        import_cookies = false;
    }

    static bool is_host_of_site(StringView host, StringView site)
    {
        if (host.equals_ignoring_ascii_case(site))
            return true;
        return host.length() > site.length() && host.ends_with(site, CaseSensitivity::CaseInsensitive) && host[host.length() - site.length() - 1] == '.';
    }

    // Whether the user lets agents use the host at all.
    bool allows_host(StringView host) const
    {
        // NB: A host name may end in a dot, which names the same host.
        host = host.trim("."sv, TrimMode::Right);
        for (auto const& site : blocked_sites) {
            if (is_host_of_site(host, site))
                return false;
        }
        if (allowed_sites.is_empty())
            return true;
        for (auto const& site : allowed_sites) {
            if (is_host_of_site(host, site))
                return true;
        }
        return false;
    }

    static StringView tier_name(Tier tier)
    {
        switch (tier) {
        case Tier::Read:
            return "read"sv;
        case Tier::Screenshot:
            return "screenshots"sv;
        case Tier::Cookies:
            return "cookies"sv;
        case Tier::Navigate:
            return "navigate"sv;
        case Tier::Interact:
            return "interact"sv;
        case Tier::Evaluate:
            return "evaluate"sv;
        }
        VERIFY_NOT_REACHED();
    }

    // Parses the value of --mcp-allow: a comma-separated list that names every grant.
    // NB: "read" was the one grant to read before there were three, so it still stands for what it stood for then:
    //     the content of pages and screenshots of them.
    static ErrorOr<Permissions> from_list(StringView list)
    {
        Permissions permissions;
        permissions.read = false;
        permissions.screenshots = false;
        for (auto name : list.split_view(',')) {
            name = name.trim_whitespace();
            if (name == "read"sv)
                permissions.read = permissions.screenshots = true;
            else if (name == "read-content"sv)
                permissions.read = true;
            else if (name == "read-screenshots"sv)
                permissions.screenshots = true;
            else if (name == "read-cookies"sv)
                permissions.read_cookies = true;
            else if (name == "navigate"sv)
                permissions.navigate = true;
            else if (name == "interact"sv)
                permissions.interact = true;
            else if (name == "evaluate"sv)
                permissions.evaluate = true;
            else if (name == "write-cookies"sv)
                permissions.write_cookies = true;
            else if (name == "import-cookies"sv)
                permissions.import_cookies = true;
            else
                return Error::from_string_literal("Unknown MCP grant; the grants are read (which is read-content and read-screenshots), read-content, read-screenshots, read-cookies, navigate, interact, evaluate, write-cookies, and import-cookies");
        }
        return permissions;
    }
};

}
