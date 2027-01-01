/*
 * Copyright (c) 2027-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteString.h>
#include <AK/Error.h>
#include <LibCore/StandardPaths.h>

namespace WebView::MCP {

// The browser listens on this socket and the ladybird-mcp bridge connects to it, unless either is given another path.
// NB: This header is all the bridge shares with the browser, so it must stay free of LibWebView symbols.
inline ErrorOr<ByteString> default_socket_path()
{
    auto directory = TRY(Core::StandardPaths::runtime_directory());
    return ByteString::formatted("{}/ladybird-mcp.sock", directory);
}

}
