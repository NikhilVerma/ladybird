/*
 * Copyright (c) 2027-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

// The bridge between an MCP client, which speaks over standard input and output, and the MCP server inside a running
// browser, which listens on a Unix socket. It copies bytes both ways and knows nothing of the protocol.
//
// The bridge links only the C library, keeps no heap, and reads into one small stack buffer, so each running copy
// holds about as little memory as a process can. A client starts one bridge and keeps it for the session, so ten
// agents run ten bridges; this keeps that cost near nothing. It favors low memory over speed, which suits a bridge
// that carries a few short messages at a time.

#include <errno.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

extern char** environ;

// The browser and the bridge agree on this path when neither is told another one. It matches the browser's
// Core::StandardPaths::runtime_directory, so the two always meet at the same socket.
static int default_socket_path(char* out, size_t out_size)
{
    char const* runtime = getenv("XDG_RUNTIME_DIR");
    if (runtime != NULL && runtime[0] != '\0')
        return snprintf(out, out_size, "%s/ladybird-mcp/ladybird-mcp.sock", runtime);

#if defined(__APPLE__)
    char const* home = getenv("HOME");
    if (home == NULL || home[0] == '\0') {
        struct passwd* entry = getpwuid(getuid());
        home = (entry != NULL) ? entry->pw_dir : NULL;
    }
    if (home == NULL || home[0] == '\0') {
        fprintf(stderr, "ladybird-mcp: cannot find the home directory; pass --socket=PATH\n");
        return -1;
    }
    return snprintf(out, out_size, "%s/Library/Application Support/ladybird-mcp/ladybird-mcp.sock", home);
#else
    return snprintf(out, out_size, "/run/user/%u/ladybird-mcp/ladybird-mcp.sock", (unsigned)getuid());
#endif
}

// The user that the process at the other end of the socket runs as. The client sends the browser what the user's
// agent says, so the listener must be the user's own browser, not another user's process at the same path.
static int peer_is_this_user(int socket_fd)
{
#if defined(__linux__)
    struct ucred credentials;
    socklen_t size = sizeof(credentials);
    if (getsockopt(socket_fd, SOL_SOCKET, SO_PEERCRED, &credentials, &size) < 0)
        return 0;
    return credentials.uid == getuid();
#else
    uid_t peer_uid = 0;
    gid_t peer_gid = 0;
    if (getpeereid(socket_fd, &peer_uid, &peer_gid) < 0)
        return 0;
    return peer_uid == getuid();
#endif
}

// This function connects to the browser's socket. It gives back the connected file descriptor, or -1 when no browser
// listens yet. It sets *fatal for a failure that starting a browser cannot cure, such as a bad path or a listener that
// another user owns.
static int try_connect(char const* socket_path, int* fatal)
{
    *fatal = 0;
    struct sockaddr_un address;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    if (strlen(socket_path) >= sizeof(address.sun_path)) {
        fprintf(stderr, "ladybird-mcp: the socket path %s is too long\n", socket_path);
        *fatal = 1;
        return -1;
    }
    strcpy(address.sun_path, socket_path);

    int socket_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (socket_fd < 0) {
        fprintf(stderr, "ladybird-mcp: cannot create a socket: %s\n", strerror(errno));
        *fatal = 1;
        return -1;
    }
    if (connect(socket_fd, (struct sockaddr const*)&address, sizeof(address)) < 0) {
        int reason = errno;
        close(socket_fd);
        if (reason == ENOENT || reason == ECONNREFUSED)
            return -1;
        fprintf(stderr, "ladybird-mcp: cannot connect to %s: %s\n", socket_path, strerror(reason));
        *fatal = 1;
        return -1;
    }
    // The client sends the browser what the user's agent says, so the listener must be the user's own browser, not
    // another user's process at the same path.
    if (!peer_is_this_user(socket_fd)) {
        fprintf(stderr, "ladybird-mcp: the process that listens on %s does not belong to this user\n", socket_path);
        close(socket_fd);
        *fatal = 1;
        return -1;
    }
    return socket_fd;
}

// This function starts the browser so it listens on the socket, then waits for the socket to appear. The browser keeps
// running after the bridge exits, so later bridges find it already up. One socket serves one profile, so --mcp pins the
// socket and --profile picks which profile answers on it. It gives back 0 once the socket is there.
static int launch_browser(char const* browser, char const* profile, char const* socket_path)
{
    // posix_spawn takes a mutable argument vector, so the strings live in local buffers rather than as constants.
    char browser_buffer[512];
    char mcp_option[300];
    char profile_flag[] = "--profile";
    char profile_buffer[256];
    snprintf(browser_buffer, sizeof(browser_buffer), "%s", browser);
    snprintf(mcp_option, sizeof(mcp_option), "--mcp=%s", socket_path);

    char* argv[6];
    int count = 0;
    argv[count++] = browser_buffer;
    argv[count++] = mcp_option;
    if (profile != NULL) {
        snprintf(profile_buffer, sizeof(profile_buffer), "%s", profile);
        argv[count++] = profile_flag;
        argv[count++] = profile_buffer;
    }
    argv[count] = NULL;

    pid_t pid;
    // posix_spawnp looks the browser up on PATH, so a launcher named ladybird on PATH is enough.
    int error = posix_spawnp(&pid, browser, NULL, NULL, argv, environ);
    if (error != 0) {
        fprintf(stderr, "ladybird-mcp: cannot start the browser %s: %s\n", browser, strerror(error));
        return -1;
    }

    for (int waited_ms = 0; waited_ms < 30000; waited_ms += 200) {
        struct stat status;
        if (stat(socket_path, &status) == 0)
            return 0;
        struct timespec pause = { .tv_sec = 0, .tv_nsec = 200 * 1000 * 1000 };
        nanosleep(&pause, NULL);
    }
    fprintf(stderr, "ladybird-mcp: the browser did not begin listening on %s in time\n", socket_path);
    return -1;
}

static int write_all(int fd, char const* data, size_t size)
{
    while (size > 0) {
        ssize_t written = write(fd, data, size);
        if (written < 0) {
            if (errno == EINTR)
                continue;
            return 0;
        }
        data += written;
        size -= (size_t)written;
    }
    return 1;
}

// Returns 0 once the source has nothing more to give, or the destination takes nothing more.
static int copy_available(int from, int to)
{
    char buffer[8 * 1024];
    ssize_t count = read(from, buffer, sizeof(buffer));
    if (count < 0)
        return errno == EINTR;
    if (count == 0)
        return 0;
    return write_all(to, buffer, (size_t)count);
}

int main(int argc, char** argv)
{
    char const* socket_path_argument = NULL;
    char const* profile = NULL;
    char const* browser = "ladybird";
    int launch_when_absent = 0;

    for (int index = 1; index < argc; ++index) {
        char const* argument = argv[index];
        if (strncmp(argument, "--socket=", 9) == 0) {
            socket_path_argument = argument + 9;
        } else if (strcmp(argument, "--socket") == 0 && index + 1 < argc) {
            socket_path_argument = argv[++index];
        } else if (strncmp(argument, "--profile=", 10) == 0) {
            profile = argument + 10;
        } else if (strcmp(argument, "--profile") == 0 && index + 1 < argc) {
            profile = argv[++index];
        } else if (strncmp(argument, "--browser=", 10) == 0) {
            browser = argument + 10;
        } else if (strcmp(argument, "--browser") == 0 && index + 1 < argc) {
            browser = argv[++index];
        } else if (strcmp(argument, "--launch") == 0) {
            launch_when_absent = 1;
        } else if (strcmp(argument, "-h") == 0 || strcmp(argument, "--help") == 0) {
            printf("Usage: ladybird-mcp [--socket=PATH] [--launch] [--profile=NAME] [--browser=PATH]\n\n"
                   "Connect an MCP client on standard input and output to a running Ladybird, and copy\n"
                   "bytes both ways. The browser must be running with MCP turned on (its settings do this,\n"
                   "or start it with --mcp). Without --socket, the default socket path is used.\n\n"
                   "Profiles: Ladybird picks a profile only on the command line, with --profile NAME; it has\n"
                   "no profile menu. One socket serves one profile, so the browser that owns this socket is\n"
                   "the profile agents drive. To run another profile for agents, start it on its own socket\n"
                   "with --mcp=OTHER.sock and point a second bridge at --socket=OTHER.sock.\n\n"
                   "--launch starts the browser when none is listening (with --profile if given), waits for\n"
                   "the socket, then connects. --browser names the browser command, ladybird by default.\n");
            return 0;
        } else {
            fprintf(stderr, "ladybird-mcp: unknown argument %s; try --help\n", argument);
            return 1;
        }
    }

    char socket_path[256];
    if (socket_path_argument != NULL) {
        if (strlen(socket_path_argument) >= sizeof(socket_path)) {
            fprintf(stderr, "ladybird-mcp: the socket path is too long\n");
            return 1;
        }
        strcpy(socket_path, socket_path_argument);
    } else {
        int length = default_socket_path(socket_path, sizeof(socket_path));
        if (length < 0)
            return 1;
        if (length >= (int)sizeof(socket_path)) {
            fprintf(stderr, "ladybird-mcp: the default socket path is too long; pass --socket=PATH\n");
            return 1;
        }
    }

    int fatal = 0;
    int socket_fd = try_connect(socket_path, &fatal);
    if (socket_fd < 0 && !fatal && launch_when_absent) {
        if (launch_browser(browser, profile, socket_path) == 0)
            socket_fd = try_connect(socket_path, &fatal);
    }
    if (socket_fd < 0) {
        if (!fatal)
            fprintf(stderr,
                "ladybird-mcp: no browser is listening on %s.\n"
                "Start Ladybird first; its settings turn MCP on:\n"
                "    ladybird\n"
                "For a particular profile on this socket:\n"
                "    ladybird --profile NAME --mcp=%s\n"
                "One socket serves one profile. Run this bridge with --launch to start the browser itself.\n",
                socket_path, socket_path);
        return 1;
    }

    // A write to a peer that left must fail here, not end the process without a word.
    signal(SIGPIPE, SIG_IGN);

    struct pollfd fds[2];
    fds[0].fd = STDIN_FILENO;
    fds[0].events = POLLIN;
    fds[0].revents = 0;
    fds[1].fd = socket_fd;
    fds[1].events = POLLIN;
    fds[1].revents = 0;

    int stdin_ended = 0;
    for (;;) {
        if (poll(fds, 2, -1) < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "ladybird-mcp: poll failed: %s\n", strerror(errno));
            return 1;
        }
        if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            if (!copy_available(socket_fd, STDOUT_FILENO)) {
                if (stdin_ended)
                    return 0;
                fprintf(stderr, "ladybird-mcp: the browser closed the connection\n");
                return 1;
            }
        }
        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            // The client is done sending once its output ends. The browser then sends the answers it still owes and
            // closes the connection.
            if (!copy_available(STDIN_FILENO, socket_fd)) {
                shutdown(socket_fd, SHUT_WR);
                fds[0].fd = -1;
                stdin_ended = 1;
            }
        }
    }
}
