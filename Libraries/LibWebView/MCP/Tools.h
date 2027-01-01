/*
 * Copyright (c) 2027-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Function.h>
#include <AK/JsonObject.h>
#include <AK/Optional.h>
#include <AK/Span.h>
#include <AK/String.h>
#include <AK/Time.h>
#include <AK/Vector.h>
#include <AK/Weakable.h>
#include <LibWebView/Forward.h>
#include <LibWebView/MCP/PageMirror.h>
#include <LibWebView/MCP/Permissions.h>

namespace WebView::MCP {

class Server;

// What a tool answers with. A failure is a result too: its text names the fix, and a protocol error is kept for
// faults of the protocol.
struct ToolResult {
    struct Image {
        String base64_data;
        String mime_type;
    };

    Vector<String> texts;
    Vector<Image> images;
    bool is_error { false };

    static ToolResult text(String);
    static ToolResult error(String);

    JsonObject to_json() const;
};

using ToolCompletion = Function<void(ToolResult)>;

// What the server keeps for one client connection. A tool that answers later holds a weak pointer to it, since the
// client can leave first.
class Session : public Weakable<Session> {
public:
    explicit Session(Server& server)
        : m_server(server)
        , m_id(next_id())
    {
    }

    Server& server() { return m_server; }
    Server const& server() const { return m_server; }
    // Tells the clients apart: what one client opened, another may not close.
    u64 id() const { return m_id; }

    // The tab the client used last, which a call without `tab` means.
    Optional<u64> last_tab;

private:
    static u64 next_id()
    {
        static u64 id = 0;
        return ++id;
    }

    Server& m_server;
    u64 m_id { 0 };
};

struct Tool {
    StringView name;
    Permissions::Tier tier;
    StringView description;
    // The JSON Schema of the arguments, as JSON text.
    StringView input_schema;
    // Calls back exactly once, now or later.
    void (*run)(Session&, JsonObject const& arguments, ToolCompletion);
};

// Every tool, whatever is allowed. The server lists and runs only the tools whose tier it allows.
ReadonlySpan<Tool> all_tools();
Tool const* find_tool(StringView name);

// Each tier's tools are added to the table by one of these. A new tier of tools goes in a file of its own, with
// one more of these, and one more call in all_tools().
void append_read_tools(Vector<Tool>&);
void append_navigate_tools(Vector<Tool>&);
void append_interact_tools(Vector<Tool>&);
void append_privileged_tools(Vector<Tool>&);
void append_cookie_tools(Vector<Tool>&);

// What tools share.

String tab_id(ViewImplementation const&);
// Whether an agent may know of the tab at all: only a tab that shows a website (http or https) in a window that is
// not private is listed, read, or acted on, whoever opened the tab. A page of the browser, an extension's page and a
// file are none of an agent's business.
// NB: The sites that the user blocks for agents, or leaves out of the ones allowed, are no website to an agent either.
bool is_tab_visible_to_agents(Server&, ViewImplementation const&);
// Whether the user lets agents use the site of the URL.
bool may_use_site_of(Server&, URL::URL const&);
// Whether the tab shows a website that the user keeps agents out of.
bool is_tab_blocked_by_user(Server&, ViewImplementation const&);
// The tab that a call means: the one its `tab` argument names, else the one the client used last, else the active one.
// Answers the call with an error and returns nothing when there is no such tab, or the agent may not use it.
Optional<ViewImplementation&> resolve_tab(Session&, JsonObject const& arguments, ToolCompletion&);
// The node that a ref such as "e12" names in the tree the mirror holds. Answers the call with an error and returns
// nothing when the ref is malformed or its node is gone.
Optional<i64> resolve_ref(PageMirror const&, StringView ref, ToolCompletion&);

// Fetches a fresh tree for the tab, then answers with its snapshot.
// A scope given as a ref is resolved against that fresh tree.
// A page often fills itself in right after it loads, or right after something was done to it. The read waits a
// little for the page to go quiet, and says so when the page still changes after that. `just_loaded` is for a caller
// that has just seen a load finish: the wait then starts from the first tree the page sends.
void read_page(Session&, ViewImplementation&, SnapshotOptions, ToolCompletion, Optional<String> note = {}, Optional<String> scope_ref = {}, bool just_loaded = false);

// Waits for a load that the caller is about to start in the view. Create it first, so that it sees the load start.
enum class LoadOutcome : u8 {
    Finished,
    // Nothing started to load: the navigation stayed in the document, or there was nowhere to go.
    NothingLoaded,
    TimedOut,
    TabClosed,
};
void wait_for_load(ViewImplementation&, AK::Duration timeout, Function<void(LoadOutcome)>);

}
