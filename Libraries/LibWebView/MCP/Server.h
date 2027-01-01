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
#include <AK/JsonObject.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/RefCounted.h>
#include <AK/RefPtr.h>
#include <AK/String.h>
#include <AK/StringView.h>
#include <LibCore/Forward.h>
#include <LibWebView/Export.h>
#include <LibWebView/Forward.h>
#include <LibWebView/MCP/PageMirror.h>
#include <LibWebView/MCP/Permissions.h>

namespace WebView::MCP {

class Session;

// The Model Context Protocol server of the browser: AI agents connect to its Unix socket, through the ladybird-mcp
// bridge, and drive the tabs that the user has open. Each line on the socket is one JSON-RPC message.
class WEBVIEW_API Server {
public:
    AK_ALLOC_WITH_KMALLOC;

    // Runs the one server of the process whenever the user's settings say so, and stops it when they no longer do. Its
    // clients may read, and do what else the settings allow. Each flag, when given, decides in place of the settings:
    // --mcp[=socket-path] runs the server whatever they say (an empty path means the default one), and --mcp-allow= names
    // every allowed tier.
    static ErrorOr<void> follow_settings(Optional<ByteString> socket_path_from_flag, Optional<ByteString> allowed_tiers_from_flag);
    // The command that connects an MCP client to this browser, for the user to give to the client.
    static String bridge_command();
    // Whether the server runs now.
    static bool is_listening();
    // What the settings page shows of the server: whether it listens, what the command line forces, the command and
    // the socket to connect with, and the names that the connected clients gave themselves.
    static JsonObject status_for_settings_page();
    Vector<String> client_names() const;

    static ErrorOr<NonnullOwnPtr<Server>> create(ByteString socket_path, Permissions);
    ~Server();

    // Removes the socket's file, for a process that exits without destroying the server.
    void will_exit() { remove_socket_file(); }

    ByteString const& socket_path() const { return m_socket_path; }
    Permissions const& permissions() const { return m_permissions; }
    void set_permissions(Permissions permissions) { m_permissions = move(permissions); }

    // The mirror of the tab's page, which is made the first time an agent touches the tab.
    PageMirror& mirror_for(ViewImplementation&);

    // A client may close the tabs that it opened itself, and no others. It may also send such a tab somewhere while
    // the tab still shows the blank page it opened with, which is the one page other than a website that a client
    // may act on.
    void did_open_tab(Session const&, ViewImplementation const&);
    void did_close_tab(u64 view_id);
    bool was_opened_by_agent(u64 view_id) const { return m_tab_owners.contains(view_id); }
    bool is_owned_by(Session const&, u64 view_id) const;
    bool is_blank_tab_of(Session const&, ViewImplementation const&) const;
    void forget_session(u64 session_id);

    // A navigation that an agent started can end on a site that the user blocks for agents: a redirect decides that.
    // The agent may then send that tab somewhere else, and do nothing more with it, so that the tab is not left there.
    void did_strand_tab(u64 view_id) { m_tabs_stranded_by_agents.set(view_id); }
    bool was_stranded_by_agent(u64 view_id) const { return m_tabs_stranded_by_agents.contains(view_id); }

    // What all clients together may have under way.
    // NB: A screenshot can end after the client that asked for it has left, and after the server has stopped. So
    //     whoever takes a slot holds the count itself, and gives the slot back whatever happens.
    struct ScreenshotSlots : public RefCounted<ScreenshotSlots> {
        size_t under_way { 0 };
    };
    bool may_start_screenshot() const { return m_screenshot_slots->under_way < 2; }
    NonnullRefPtr<ScreenshotSlots> screenshot_slots() const { return m_screenshot_slots; }

private:
    class Connection;

    Server(ByteString socket_path, Permissions, NonnullRefPtr<Core::LocalServer>, int lock_fd);

    void did_accept(NonnullOwnPtr<Core::LocalSocket>);
    void close_connection(u64 connection_id);
    void forget_closed_tabs();
    void remove_socket_file();

    struct TabOwner {
        u64 session_id { 0 };
        // The URL of the blank page the tab opened with.
        String blank_url;
    };

    ByteString m_socket_path;
    Permissions m_permissions;
    NonnullRefPtr<Core::LocalServer> m_server;
    // Held for as long as the server listens, so that no other browser takes the socket's path for a stale one.
    int m_lock_fd { -1 };
    // Which file the server bound, so that it only ever removes its own.
    u64 m_socket_device { 0 };
    u64 m_socket_inode { 0 };
    HashMap<u64, NonnullOwnPtr<Connection>> m_connections;
    u64 m_next_connection_id { 1 };
    NonnullRefPtr<ScreenshotSlots> m_screenshot_slots { adopt_ref(*new ScreenshotSlots) };
    HashMap<u64, NonnullOwnPtr<PageMirror>> m_mirrors;
    HashMap<u64, TabOwner> m_tab_owners;
    HashTable<u64> m_tabs_stranded_by_agents;
};

}
