/*
 * Copyright (c) 2027-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteString.h>
#include <AK/Error.h>
#include <AK/HashMap.h>
#include <AK/HashTable.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/RefPtr.h>
#include <AK/StringView.h>
#include <LibCore/Forward.h>
#include <LibWebView/Export.h>
#include <LibWebView/Forward.h>
#include <LibWebView/MCP/PageMirror.h>
#include <LibWebView/MCP/Permissions.h>

namespace WebView::MCP {

// The Model Context Protocol server of the browser: AI agents connect to its Unix socket, through the ladybird-mcp
// bridge, and drive the tabs that the user has open. Each line on the socket is one JSON-RPC message.
class WEBVIEW_API Server {
public:
    AK_ALLOC_WITH_KMALLOC;

    // Starts the one server of the process, for the --mcp flag. An empty path means the default one, and the list names
    // the allowed tiers as --mcp-allow does.
    static ErrorOr<void> launch(ByteString socket_path, StringView allowed_tiers);

    static ErrorOr<NonnullOwnPtr<Server>> create(ByteString socket_path, Permissions);
    ~Server();

    ByteString const& socket_path() const { return m_socket_path; }
    Permissions const& permissions() const { return m_permissions; }

    // The mirror of the tab's page, which is made the first time an agent touches the tab.
    PageMirror& mirror_for(ViewImplementation&);

    // An agent may close the tabs that agents opened, and no others.
    void did_open_tab(u64 view_id) { m_tabs_opened_by_agents.set(view_id); }
    void did_close_tab(u64 view_id);
    bool was_opened_by_agent(u64 view_id) const { return m_tabs_opened_by_agents.contains(view_id); }

private:
    class Connection;

    Server(ByteString socket_path, Permissions, NonnullRefPtr<Core::LocalServer>);

    void did_accept(NonnullOwnPtr<Core::LocalSocket>);
    void close_connection(u64 connection_id);
    void forget_closed_tabs();

    ByteString m_socket_path;
    Permissions m_permissions;
    NonnullRefPtr<Core::LocalServer> m_server;
    HashMap<u64, NonnullOwnPtr<Connection>> m_connections;
    u64 m_next_connection_id { 1 };
    HashMap<u64, NonnullOwnPtr<PageMirror>> m_mirrors;
    HashTable<u64> m_tabs_opened_by_agents;
};

}
