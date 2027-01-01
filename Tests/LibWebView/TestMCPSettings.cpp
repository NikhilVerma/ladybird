/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "HeadlessTest.h"
#include <AK/ByteBuffer.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <LibCore/Environment.h>
#include <LibCore/Socket.h>
#include <LibCore/System.h>
#include <LibFileSystem/FileSystem.h>
#include <LibTest/TestCase.h>
#include <LibWebView/MCP/Server.h>
#include <LibWebView/MCP/SocketPath.h>
#include <LibWebView/Settings.h>
#include <sys/file.h>

namespace {

// An MCP client on the browser's socket. The server runs on this thread's event loop, so the client waits for
// an answer by running the loop.
class Client {
public:
    static ErrorOr<Client> connect(ByteString const& path)
    {
        auto socket = TRY(Core::LocalSocket::connect(path));
        TRY(socket->set_blocking(false));
        return Client { move(socket) };
    }

    // The answer to a request, or nothing when the server closed the connection or took too long.
    Optional<JsonObject> request(StringView method, JsonObject params = {})
    {
        JsonObject message;
        message.set("jsonrpc"sv, "2.0"sv);
        message.set("id"sv, ++m_last_id);
        message.set("method"sv, method);
        message.set("params"sv, move(params));
        auto line = ByteString::formatted("{}\n", message.serialized());
        if (m_socket->write_until_depleted(line.bytes()).is_error())
            return {};
        auto answer = read_line();
        if (!answer.has_value())
            return {};
        auto json = JsonValue::from_string(*answer);
        if (json.is_error() || !json.value().is_object())
            return {};
        return json.value().as_object();
    }

    bool initialize()
    {
        JsonObject client;
        client.set("name"sv, "TestMCPSettings"sv);
        client.set("version"sv, "1"sv);
        JsonObject params;
        params.set("protocolVersion"sv, "2025-06-18"sv);
        params.set("capabilities"sv, JsonObject {});
        params.set("clientInfo"sv, move(client));
        return request("initialize"sv, move(params)).has_value();
    }

    // The names of the tools that the server lists, in the order it lists them, joined with commas.
    ByteString tools()
    {
        auto answer = request("tools/list"sv);
        if (!answer.has_value())
            return "(no answer)";
        auto result = answer->get_object("result"sv);
        if (!result.has_value())
            return "(no result)";
        StringBuilder names;
        result->get_array("tools"sv)->for_each([&](JsonValue const& tool) {
            names.appendff("{}{}", names.is_empty() ? ""sv : ","sv, tool.as_object().get_string("name"sv).value());
        });
        return names.to_byte_string();
    }

    // The text that a tool answers a call with.
    ByteString call(StringView tool, StringView arguments)
    {
        JsonObject params;
        params.set("name"sv, tool);
        params.set("arguments"sv, MUST(JsonValue::from_string(arguments)));
        auto answer = request("tools/call"sv, move(params));
        if (!answer.has_value())
            return "(no answer)";
        auto result = answer->get_object("result"sv);
        if (!result.has_value())
            return "(no result)";
        auto content = result->get_array("content"sv);
        if (!content.has_value() || content->is_empty())
            return "(no content)";
        return content->at(0).as_object().get_string("text"sv).value_or({}).to_byte_string();
    }

    // Whether the server closed the connection.
    bool was_closed()
    {
        return Test::spin_until([&] {
            return !read_more();
        },
            AK::Duration::from_seconds(5));
    }

private:
    explicit Client(NonnullOwnPtr<Core::LocalSocket> socket)
        : m_socket(move(socket))
    {
    }

    // Returns false once the connection is closed.
    bool read_more()
    {
        for (;;) {
            auto can_read = m_socket->can_read_without_blocking(0);
            if (can_read.is_error())
                return false;
            if (!can_read.value())
                return true;
            u8 storage[4096];
            auto bytes = m_socket->read_some({ storage, sizeof(storage) });
            if (bytes.is_error())
                return bytes.error().is_errno() && (bytes.error().code() == EAGAIN || bytes.error().code() == EINTR);
            if (bytes.value().is_empty())
                return false;
            m_buffer.append(bytes.value());
        }
    }

    Optional<ByteString> read_line()
    {
        Optional<ByteString> line;
        Test::spin_until([&] {
            auto open = read_more();
            if (auto end = StringView { m_buffer }.find('\n'); end.has_value()) {
                line = ByteString { StringView { m_buffer }.substring_view(0, *end) };
                m_buffer = MUST(m_buffer.slice(*end + 1, m_buffer.size() - *end - 1));
                return true;
            }
            return !open;
        },
            AK::Duration::from_seconds(10));
        return line;
    }

    NonnullOwnPtr<Core::LocalSocket> m_socket;
    ByteBuffer m_buffer;
    int m_last_id { 0 };
};

void let_the_browser_run(AK::Duration duration)
{
    Test::spin_until([] { return false; }, duration);
}

}

// The user turns the server on and off, and grants and takes back what agents may do, in the settings. Each change
// holds at once, for the clients that are connected too, with no restart of the browser.
TEST_CASE(mcp_server_follows_the_settings_while_the_browser_runs)
{
    Test::HeadlessTestEnvironment environment { "TestMCPSettings"sv };
    // The socket goes under the runtime directory, which this keeps out of the user's own.
    TRY_OR_FAIL(Core::Environment::set("XDG_RUNTIME_DIR"sv, environment.directory(), Core::Environment::Overwrite::Yes));
    auto app = TRY_OR_FAIL(environment.create_application());
    auto& settings = WebView::Application::settings();
    auto socket_path = TRY_OR_FAIL(WebView::MCP::default_socket_path());
    EXPECT(socket_path.starts_with(environment.directory()));

    // Off by default: no socket.
    let_the_browser_run(AK::Duration::from_milliseconds(500));
    EXPECT(!settings.mcp_enabled());
    EXPECT(!FileSystem::exists(socket_path));

    // Another browser holds the socket: the server cannot start, and the status for the settings page says why.
    auto socket_directory = TRY_OR_FAIL(WebView::MCP::default_socket_directory());
    if (!FileSystem::exists(socket_directory))
        TRY_OR_FAIL(Core::System::mkdir(socket_directory, 0700));
    auto lock_fd = TRY_OR_FAIL(Core::System::open(ByteString::formatted("{}.lock", socket_path), O_RDWR | O_CREAT | O_CLOEXEC, 0600));
    EXPECT_EQ(::flock(lock_fd, LOCK_EX | LOCK_NB), 0);
    settings.set_mcp_enabled(true);
    let_the_browser_run(AK::Duration::from_milliseconds(300));
    EXPECT(!FileSystem::exists(socket_path));
    auto status = WebView::MCP::Server::status_for_settings_page();
    EXPECT(!status.get_bool("listening"sv).value_or(true));
    EXPECT_EQ(status.get_string("problem"sv).value_or({}), "Another Ladybird already listens on this socket"sv);
    // The other browser quits. The next look at the status starts the server.
    EXPECT_EQ(::close(lock_fd), 0);
    status = WebView::MCP::Server::status_for_settings_page();
    EXPECT(status.get_bool("listening"sv).value_or(false));
    EXPECT(status.get_string("problem"sv).value_or("?"_string).is_empty());
    EXPECT(FileSystem::exists(socket_path));
    settings.set_mcp_enabled(false);
    EXPECT(Test::spin_until([&] { return !FileSystem::exists(socket_path); }));
    EXPECT(WebView::MCP::Server::status_for_settings_page().get_string("problem"sv).value_or("?"_string).is_empty());

    // On: the socket appears, and a client may read and nothing else.
    settings.set_mcp_enabled(true);
    EXPECT(Test::spin_until([&] { return FileSystem::exists(socket_path); }));
    auto client = TRY_OR_FAIL(Client::connect(socket_path));
    EXPECT(client.initialize());
    EXPECT_EQ(client.tools(), "tabs_list,page_read,page_find,screenshot"sv);
    EXPECT(client.call("navigate"sv, R"({"url":"https://example.com/"})"sv).starts_with("permission denied"sv));
    EXPECT(client.call("act"sv, R"({"steps":[{"type":"press","key":"a"}]})"sv).starts_with("permission denied"sv));
    EXPECT(client.call("evaluate"sv, R"({"code":"1"})"sv).starts_with("permission denied"sv));

    // While the access level is "read only", which it is at first, a grant to act counts for nothing.
    EXPECT(!settings.mcp_control());
    settings.set_mcp_allow_navigate(true);
    settings.set_mcp_allow_evaluate(true);
    settings.set_mcp_rule("mcpWriteCookies"sv, true);
    settings.set_mcp_rule("mcpImportCookies"sv, true);
    EXPECT(settings.mcp_import_cookies());
    EXPECT_EQ(client.tools(), "tabs_list,page_read,page_find,screenshot"sv);
    EXPECT(client.call("cookies"sv, R"({"action":"import","cookies":[{"domain":"example.com","name":"a","value":"b"}]})"sv).starts_with("permission denied"sv));
    EXPECT(client.call("navigate"sv, R"({"url":"https://example.com/"})"sv).starts_with("permission denied"sv));
    EXPECT(client.call("evaluate"sv, R"({"code":"1"})"sv).starts_with("permission denied"sv));
    EXPECT(client.call("cookies"sv, R"({"action":"set","name":"a","value":"b"})"sv).starts_with("permission denied"sv));
    settings.set_mcp_allow_evaluate(false);
    settings.set_mcp_rule("mcpWriteCookies"sv, false);
    settings.set_mcp_rule("mcpImportCookies"sv, false);
    EXPECT(!settings.mcp_import_cookies());

    // Each grant to read adds or takes away its tools.
    settings.set_mcp_rule("mcpReadScreenshots"sv, false);
    EXPECT_EQ(client.tools(), "tabs_list,page_read,page_find"sv);
    EXPECT(client.call("screenshot"sv, "{}"sv).starts_with("permission denied"sv));
    settings.set_mcp_rule("mcpReadContent"sv, false);
    EXPECT_EQ(client.tools(), ""sv);
    EXPECT(client.call("page_read"sv, "{}"sv).starts_with("permission denied"sv));
    settings.set_mcp_rule("mcpReadCookies"sv, true);
    EXPECT_EQ(client.tools(), "cookies"sv);
    settings.set_mcp_rule("mcpReadCookies"sv, false);
    settings.set_mcp_rule("mcpReadContent"sv, true);
    settings.set_mcp_rule("mcpReadScreenshots"sv, true);
    EXPECT_EQ(client.tools(), "tabs_list,page_read,page_find,screenshot"sv);

    // With the access level "control", each grant adds its tools for the client that is connected already.
    settings.set_mcp_rule("mcpAccessLevel"sv, "control"sv);
    EXPECT(settings.mcp_control());
    EXPECT_EQ(client.tools(), "tabs_list,page_read,page_find,screenshot,navigate,tabs"sv);
    EXPECT(client.call("act"sv, R"({"steps":[{"type":"press","key":"a"}]})"sv).starts_with("permission denied"sv));

    settings.set_mcp_allow_interact(true);
    EXPECT_EQ(client.tools(), "tabs_list,page_read,page_find,screenshot,navigate,tabs,act,wait_for,dialog"sv);
    // NB: There is no tab to act on, so the call fails, but no longer for want of permission.
    EXPECT(!client.call("act"sv, R"({"steps":[{"type":"press","key":"a"}]})"sv).starts_with("permission denied"sv));
    EXPECT(client.call("evaluate"sv, R"({"code":"1"})"sv).starts_with("permission denied"sv));

    settings.set_mcp_allow_evaluate(true);
    EXPECT_EQ(client.tools(), "tabs_list,page_read,page_find,screenshot,navigate,tabs,act,wait_for,dialog,evaluate"sv);
    EXPECT(!client.call("evaluate"sv, R"({"code":"1"})"sv).starts_with("permission denied"sv));

    // The grant to change cookies brings the cookie tool, which still refuses to read them.
    settings.set_mcp_rule("mcpWriteCookies"sv, true);
    EXPECT_EQ(client.tools(), "tabs_list,page_read,page_find,screenshot,navigate,tabs,act,wait_for,dialog,evaluate,cookies"sv);
    EXPECT(client.call("cookies"sv, R"({"action":"list"})"sv).contains("does not allow agents to read cookies"sv));

    // The grant to change cookies does not cover an import, which has a grant of its own.
    EXPECT(client.call("cookies"sv, R"({"action":"import","cookies":[]})"sv).contains("does not allow agents to import cookies"sv));
    settings.set_mcp_rule("mcpWriteCookies"sv, false);
    settings.set_mcp_rule("mcpImportCookies"sv, true);
    EXPECT_EQ(client.tools(), "tabs_list,page_read,page_find,screenshot,navigate,tabs,act,wait_for,dialog,evaluate,cookies"sv);
    // NB: The list is empty, so the call fails, but no longer for want of the grant.
    EXPECT(client.call("cookies"sv, R"({"action":"import","cookies":[]})"sv).contains("cookies is required"sv));
    EXPECT(client.call("cookies"sv, R"({"action":"set","name":"a","value":"b"})"sv).contains("does not allow agents to change cookies"sv));

    // The access level "read only" takes the grant to import away, and "control" gives it back.
    settings.set_mcp_rule("mcpAccessLevel"sv, "readOnly"sv);
    EXPECT(client.call("cookies"sv, R"({"action":"import","cookies":[]})"sv).starts_with("permission denied"sv));
    settings.set_mcp_rule("mcpAccessLevel"sv, "control"sv);
    EXPECT(client.call("cookies"sv, R"({"action":"import","cookies":[]})"sv).contains("cookies is required"sv));
    settings.set_mcp_rule("mcpImportCookies"sv, false);
    EXPECT_EQ(client.tools(), "tabs_list,page_read,page_find,screenshot,navigate,tabs,act,wait_for,dialog,evaluate"sv);

    // Switching back to "read only" immediately removes all action tools. Switching to "control" restores them.
    settings.set_mcp_rule("mcpAccessLevel"sv, "readOnly"sv);
    EXPECT_EQ(client.tools(), "tabs_list,page_read,page_find,screenshot"sv);
    EXPECT(client.call("act"sv, R"({"steps":[{"type":"press","key":"a"}]})"sv).starts_with("permission denied"sv));
    settings.set_mcp_rule("mcpAccessLevel"sv, "control"sv);
    EXPECT_EQ(client.tools(), "tabs_list,page_read,page_find,screenshot,navigate,tabs,act,wait_for,dialog,evaluate"sv);

    // A site that the user blocks is none that an agent can go to, and neither is one outside the allowed ones.
    settings.set_mcp_rule("mcpBlockedSites"sv, MUST(JsonValue::from_string(R"(["Bank.Example"])"sv)));
    EXPECT(client.call("navigate"sv, R"({"url":"https://login.bank.example/"})"sv).contains("the user has blocked this site"sv));
    EXPECT(client.call("tabs"sv, R"({"action":"open","url":"https://bank.example/"})"sv).contains("the user has blocked this site"sv));
    settings.set_mcp_rule("mcpAllowedSites"sv, MUST(JsonValue::from_string(R"(["work.example"])"sv)));
    EXPECT(client.call("navigate"sv, R"({"url":"https://elsewhere.example/"})"sv).contains("the user has blocked this site"sv));
    settings.set_mcp_rule("mcpBlockedSites"sv, JsonArray {});
    settings.set_mcp_rule("mcpAllowedSites"sv, JsonArray {});
    EXPECT(settings.mcp_blocked_sites().is_empty());

    // A grant that is taken back is gone at once.
    settings.set_mcp_allow_interact(false);
    EXPECT_EQ(client.tools(), "tabs_list,page_read,page_find,screenshot,navigate,tabs,evaluate"sv);
    EXPECT(client.call("act"sv, R"({"steps":[{"type":"press","key":"a"}]})"sv).starts_with("permission denied"sv));
    settings.set_mcp_allow_navigate(false);
    settings.set_mcp_allow_evaluate(false);
    EXPECT_EQ(client.tools(), "tabs_list,page_read,page_find,screenshot"sv);

    // Off: the socket is gone, and so is the connection.
    settings.set_mcp_enabled(false);
    EXPECT(Test::spin_until([&] { return !FileSystem::exists(socket_path); }));
    EXPECT(client.was_closed());
    EXPECT(Core::LocalSocket::connect(socket_path).is_error());

    // On again: a new socket, with the grants as they were left.
    settings.set_mcp_allow_navigate(true);
    settings.set_mcp_enabled(true);
    EXPECT(Test::spin_until([&] { return FileSystem::exists(socket_path); }));
    auto second_client = TRY_OR_FAIL(Client::connect(socket_path));
    EXPECT(second_client.initialize());
    EXPECT_EQ(second_client.tools(), "tabs_list,page_read,page_find,screenshot,navigate,tabs"sv);

    settings.set_mcp_enabled(false);
    EXPECT(Test::spin_until([&] { return !FileSystem::exists(socket_path); }));
}
