/*
 * Copyright (c) 2027-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Error.h>
#include <AK/StringView.h>

namespace WebView::MCP {

// What an MCP client may do with the browser. The browser enforces this: a tool outside the allowed tiers is neither
// listed nor run.
struct Permissions {
    enum class Tier : u8 {
        Read,
        Navigate,
        Interact,
        Evaluate,
    };

    bool read { true };
    bool navigate { false };
    bool interact { false };
    bool evaluate { false };

    bool allows(Tier tier) const
    {
        switch (tier) {
        case Tier::Read:
            return read;
        case Tier::Navigate:
            return navigate;
        case Tier::Interact:
            return interact;
        case Tier::Evaluate:
            return evaluate;
        }
        VERIFY_NOT_REACHED();
    }

    static StringView tier_name(Tier tier)
    {
        switch (tier) {
        case Tier::Read:
            return "read"sv;
        case Tier::Navigate:
            return "navigate"sv;
        case Tier::Interact:
            return "interact"sv;
        case Tier::Evaluate:
            return "evaluate"sv;
        }
        VERIFY_NOT_REACHED();
    }

    // Parses the value of --mcp-allow: a comma-separated list that names every allowed tier.
    static ErrorOr<Permissions> from_list(StringView list)
    {
        Permissions permissions { .read = false };
        for (auto name : list.split_view(',')) {
            name = name.trim_whitespace();
            if (name == "read"sv)
                permissions.read = true;
            else if (name == "navigate"sv)
                permissions.navigate = true;
            else if (name == "interact"sv)
                permissions.interact = true;
            else if (name == "evaluate"sv)
                permissions.evaluate = true;
            else
                return Error::from_string_literal("Unknown MCP permission tier; the tiers are read, navigate, interact, and evaluate");
        }
        return permissions;
    }
};

}
