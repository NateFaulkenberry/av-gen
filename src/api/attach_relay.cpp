// ADR-2321: `avgen mcp --attach <socket>`, the relay (api/attach_endpoint.hpp). Its own file, depending on nothing but
// the C library, so it can do nothing but relay: no engine, no device, no file access. The tests' helper compiles
// this file alone (tests/tools/attach_helper.cpp).

#include "api/attach_endpoint.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace avgen::api {
namespace {

constexpr std::size_t kMaxTicket = 256;

#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0; // SO_NOSIGPIPE is set on the socket
#endif

bool sendAll(int fd, std::string_view bytes, bool socket) {
    std::size_t done = 0;
    while (done < bytes.size()) {
        const ssize_t n = socket ? ::send(fd, bytes.data() + done, bytes.size() - done, kSendFlags)
                                 : ::write(fd, bytes.data() + done, bytes.size() - done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        done += static_cast<std::size_t>(n);
    }
    return true;
}

} // namespace

// ---- the relay -----------------------------------------------------------------------------------------------------

const char* attachRelayUsage() {
    return "usage: avgen mcp --attach <socket>\n"
           "  Connects to a running Studio's attach socket and relays MCP between stdin/stdout and it. The ticket is\n"
           "  read from the AVGEN_ATTACH_TICKET environment variable and nowhere else; no other argument is accepted.\n"
           "  Studio writes this command into the MCP configuration of the assistant it starts.\n";
}

int runAttachRelay(int argc, char** argv) {
    if (argc != 4 || std::string_view(argv[1]) != "mcp" || std::string_view(argv[2]) != "--attach" ||
        std::string_view(argv[3]).empty() || argv[3][0] == '-') {
        std::fputs(attachRelayUsage(), stderr);
        return 2;
    }
    const char* env = std::getenv(kAttachTicketEnv);
    const std::string ticket = env != nullptr ? env : "";
    if (ticket.empty() || ticket.size() > kMaxTicket ||
        !std::all_of(ticket.begin(), ticket.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; })) {
        std::fprintf(stderr, "avgen mcp --attach: no ticket in %s\n", kAttachTicketEnv);
        return 2;
    }
    (void)::unsetenv(kAttachTicketEnv);
    std::signal(SIGPIPE, SIG_IGN);
    const std::string path = argv[3];
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof addr.sun_path) {
        std::fprintf(stderr, "avgen mcp --attach: the socket path is too long\n");
        return 2;
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    const int sock = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock < 0) {
        std::fprintf(stderr, "avgen mcp --attach: socket: %s\n", std::strerror(errno));
        return 3;
    }
    (void)::fcntl(sock, F_SETFD, FD_CLOEXEC);
#if defined(SO_NOSIGPIPE)
    const int on = 1;
    (void)::setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
    if (::connect(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0) {
        std::fprintf(stderr, "avgen mcp --attach: cannot reach %s: %s\n", path.c_str(), std::strerror(errno));
        ::close(sock);
        return 3;
    }
    if (!sendAll(sock, ticket + "\n", true)) {
        ::close(sock);
        return 3;
    }
    // Bytes both ways until the socket ends. End of stdin half-closes the socket, so the server sees end of input
    // and still answers what it has.
    char buffer[65536];
    bool stdinOpen = true;
    while (true) {
        pollfd fds[2] = {{stdinOpen ? STDIN_FILENO : -1, POLLIN, 0}, {sock, POLLIN, 0}};
        const int r = ::poll(fds, 2, -1);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (stdinOpen && (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            const ssize_t n = ::read(STDIN_FILENO, buffer, sizeof buffer);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                stdinOpen = false;
                ::shutdown(sock, SHUT_WR);
            } else if (!sendAll(sock, std::string_view(buffer, static_cast<std::size_t>(n)), true)) {
                break;
            }
        }
        if ((fds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            const ssize_t n = ::recv(sock, buffer, sizeof buffer, 0);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                break;
            }
            if (!sendAll(STDOUT_FILENO, std::string_view(buffer, static_cast<std::size_t>(n)), false)) {
                break;
            }
        }
    }
    ::close(sock);
    return 0;
}

} // namespace avgen::api
