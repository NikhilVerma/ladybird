/*
 * Copyright (c) 2027-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/ByteString.h>
#include <AK/Format.h>
#include <LibCore/ArgsParser.h>
#include <LibMain/Main.h>
#include <LibWebView/MCP/SocketPath.h>

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

// The bridge between an MCP client, which speaks over standard input and output, and the MCP server inside a running
// browser, which listens on a Unix socket. It copies bytes both ways and knows nothing of the protocol.

static bool write_all(int fd, u8 const* data, size_t size)
{
    while (size > 0) {
        auto written = ::write(fd, data, size);
        if (written < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        data += written;
        size -= static_cast<size_t>(written);
    }
    return true;
}

// Returns false once the source has nothing more to give, or the destination takes nothing more.
static bool copy_available(int from, int to)
{
    u8 buffer[64 * 1024];
    auto count = ::read(from, buffer, sizeof(buffer));
    if (count < 0)
        return errno == EINTR;
    if (count == 0)
        return false;
    return write_all(to, buffer, static_cast<size_t>(count));
}

ErrorOr<int> ladybird_main(Main::Arguments arguments)
{
    StringView socket_path_argument;

    Core::ArgsParser args_parser;
    args_parser.set_general_help("Connect an MCP client on standard input and output to a running Ladybird. Start the browser with --mcp first.");
    args_parser.add_option(socket_path_argument, "Path of the browser's MCP socket, when the browser was given one with --mcp=path", "socket", 0, "path");
    args_parser.parse(arguments);

    auto socket_path = socket_path_argument.is_empty() ? TRY(WebView::MCP::default_socket_path()) : ByteString { socket_path_argument };

    sockaddr_un address {};
    address.sun_family = AF_UNIX;
    if (socket_path.length() >= sizeof(address.sun_path)) {
        warnln("ladybird-mcp: the socket path {} is too long", socket_path);
        return 1;
    }
    memcpy(address.sun_path, socket_path.characters(), socket_path.length());

    auto socket_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (socket_fd < 0) {
        warnln("ladybird-mcp: cannot create a socket: {}", strerror(errno));
        return 1;
    }
    if (::connect(socket_fd, reinterpret_cast<sockaddr const*>(&address), sizeof(address)) < 0) {
        if (errno == ENOENT || errno == ECONNREFUSED)
            warnln("ladybird-mcp: no browser listens on {}. Start Ladybird with --mcp (and --mcp-allow= to allow more than reading), then try again.", socket_path);
        else
            warnln("ladybird-mcp: cannot connect to {}: {}", socket_path, strerror(errno));
        return 1;
    }

    // NB: The client sends the browser what the user's agent says. So the listener must be the user's own browser,
    //     and not a process of another user that put a socket where the browser's belongs.
    if (auto peer = WebView::MCP::peer_user_id(socket_fd); peer.is_error() || peer.value() != getuid()) {
        warnln("ladybird-mcp: the process that listens on {} does not belong to this user", socket_path);
        return 1;
    }

        // A write to a peer that left must fail, not end the process without a word.
    ::signal(SIGPIPE, SIG_IGN);

    pollfd fds[2] = {
        { .fd = STDIN_FILENO, .events = POLLIN, .revents = 0 },
        { .fd = socket_fd, .events = POLLIN, .revents = 0 },
    };
    auto stdin_ended = false;
    for (;;) {
        if (::poll(fds, 2, -1) < 0) {
            if (errno == EINTR)
                continue;
            warnln("ladybird-mcp: poll failed: {}", strerror(errno));
            return 1;
        }
        if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            if (!copy_available(socket_fd, STDOUT_FILENO)) {
                if (stdin_ended)
                    return 0;
                warnln("ladybird-mcp: the browser closed the connection");
                return 1;
            }
        }
        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            // The client is done sending once its output ends. The browser then sends the answers it still owes, and
            // closes the connection.
            if (!copy_available(STDIN_FILENO, socket_fd)) {
                ::shutdown(socket_fd, SHUT_WR);
                fds[0].fd = -1;
                stdin_ended = true;
            }
        }
    }
}
