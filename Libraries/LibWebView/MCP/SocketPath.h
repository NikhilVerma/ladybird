/*
 * Copyright (c) 2027-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteString.h>
#include <AK/Error.h>
#include <AK/LexicalPath.h>
#include <LibCore/StandardPaths.h>
#include <LibCore/System.h>

#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

// NB: This header is all the ladybird-mcp bridge shares with the browser, so it must stay free of LibWebView symbols.

namespace WebView::MCP {

// The directory that holds the default socket. Only the user may enter it: whoever reaches the socket drives the
// browser as the user.
inline ErrorOr<ByteString> default_socket_directory()
{
    auto directory = TRY(Core::StandardPaths::runtime_directory());
    return ByteString::formatted("{}/ladybird-mcp", directory);
}

// The browser listens on this socket and the bridge connects to it, unless either is given another path.
inline ErrorOr<ByteString> default_socket_path()
{
    return ByteString::formatted("{}/ladybird-mcp.sock", TRY(default_socket_directory()));
}

// Whether the directory of a socket is one that only the user can put files in: a real directory (no link) that the
// user owns and that neither the group nor others can write to.
inline ErrorOr<void> verify_socket_directory(StringView directory)
{
    auto status = TRY(Core::System::lstat(directory));
    if (!S_ISDIR(status.st_mode))
        return Error::from_string_literal("The directory of the MCP socket is not a directory");
    if (status.st_uid != getuid())
        return Error::from_string_literal("The directory of the MCP socket belongs to another user");
    if (status.st_mode & (S_IWGRP | S_IWOTH))
        return Error::from_string_literal("The directory of the MCP socket can be written to by other users");
    return {};
}

// The user that the process at the other end of a connected Unix socket runs as.
inline ErrorOr<uid_t> peer_user_id(int socket_fd)
{
#if defined(AK_OS_LINUX) || defined(AK_OS_ANDROID)
    struct ucred credentials = {};
    socklen_t size = sizeof(credentials);
    if (getsockopt(socket_fd, SOL_SOCKET, SO_PEERCRED, &credentials, &size) < 0)
        return Error::from_syscall("getsockopt"sv, errno);
    return credentials.uid;
#elif defined(AK_OS_MACOS) || defined(AK_OS_IOS) || defined(AK_OS_BSD_GENERIC)
    uid_t user = 0;
    gid_t group = 0;
    if (getpeereid(socket_fd, &user, &group) < 0)
        return Error::from_syscall("getpeereid"sv, errno);
    return user;
#else
    (void)socket_fd;
    return Error::from_string_literal("Cannot tell which user is at the other end of the MCP socket on this system");
#endif
}

}
