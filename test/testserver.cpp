// hlpt - HighLoad Performance Tester
// Copyright (C) 2023-2026 Sergey Svistunov
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.

// Toy HTTP server for the hlpt regression tests. Every knob exists to reproduce
// a way a contestant's server can dodge or break the load generator.

#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace {

struct Options {
    uint16_t port = 18080;
    int backlog = 1024;
    int listenDelayMs = 0;
    long acceptMax = 0;          // 0 = unlimited
    long shedAtAccepted = 0;     // shed once this many connections have been accepted
    long shedAfterRequests = 0;  // shed once this many requests have been served
    long keep = 10;              // connections left alive after shedding
    bool stopAcceptAfterShed = false;
    bool connectionClose = false;
};

const char *kResponse =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Length: 2\r\n"
        "\r\n"
        "ok";

const char *kResponseClose =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Length: 2\r\n"
        "Connection: close\r\n"
        "\r\n"
        "ok";

void raiseFdLimit() {
    rlimit lim{};
    if (getrlimit(RLIMIT_NOFILE, &lim) == 0) {
        lim.rlim_cur = lim.rlim_max;
        setrlimit(RLIMIT_NOFILE, &lim);
    }
}

Options parseArgs(int argc, char *argv[]) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next = [&]() -> const char * {
            if (i + 1 >= argc) {
                fprintf(stderr, "%s needs a value\n", arg.c_str());
                exit(2);
            }
            return argv[++i];
        };

        if (arg == "--port") o.port = static_cast<uint16_t>(atoi(next()));
        else if (arg == "--backlog") o.backlog = atoi(next());
        else if (arg == "--listen-delay-ms") o.listenDelayMs = atoi(next());
        else if (arg == "--accept-max") o.acceptMax = atol(next());
        else if (arg == "--shed-at") o.shedAtAccepted = atol(next());
        else if (arg == "--shed-after-requests") o.shedAfterRequests = atol(next());
        else if (arg == "--keep") o.keep = atol(next());
        else if (arg == "--stop-accept-after-shed") o.stopAcceptAfterShed = true;
        else if (arg == "--connection-close") o.connectionClose = true;
        else {
            fprintf(stderr, "unknown option %s\n", arg.c_str());
            exit(2);
        }
    }
    return o;
}

} // namespace

int main(int argc, char *argv[]) {
    signal(SIGPIPE, SIG_IGN);
    raiseFdLimit();

    const Options opt = parseArgs(argc, argv);

    if (opt.listenDelayMs > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(opt.listenDelayMs));

    int listenFd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (listenFd == -1) {
        perror("socket");
        return 1;
    }

    int one = 1;
    setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(opt.port);
    if (bind(listenFd, (sockaddr *) &addr, sizeof(addr)) == -1) {
        perror("bind");
        return 1;
    }
    if (listen(listenFd, opt.backlog) == -1) {
        perror("listen");
        return 1;
    }

    // The harness waits for this line before starting hlpt.
    printf("listening %u backlog %d\n", opt.port, opt.backlog);
    fflush(stdout);

    int epollFd = epoll_create1(0);
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = listenFd;
    epoll_ctl(epollFd, EPOLL_CTL_ADD, listenFd, &ev);

    std::unordered_map<int, std::string> buffers;
    long accepted = 0;
    long requests = 0;
    bool shed = false;
    bool accepting = true;

    std::vector<epoll_event> events(1024);
    std::string in(65536, '\0');

    // Accept everything the tester asks for, then drop all but a handful - the
    // "hold 10,000 connections" dodge. One-shot, and it can be triggered either
    // during warm-up (by accept count) or mid-run (by request count).
    std::vector<int> shedFds;
    auto doShed = [&](int exceptFd) {
        shed = true;
        long kept = 0;
        shedFds.clear();
        for (const auto &it: buffers) {
            if (it.first == exceptFd || kept < opt.keep) {
                ++kept;
                continue;
            }
            shedFds.push_back(it.first);
        }
        for (const int fd: shedFds) {
            epoll_ctl(epollFd, EPOLL_CTL_DEL, fd, nullptr);
            close(fd);
            buffers.erase(fd);
        }
        fprintf(stderr, "shed %zu connections after %ld accepted / %ld requests, kept %ld\n",
                shedFds.size(), accepted, requests, kept);
        if (opt.stopAcceptAfterShed) {
            accepting = false;
            epoll_ctl(epollFd, EPOLL_CTL_DEL, listenFd, nullptr);
        }
    };

    while (true) {
        int n = epoll_wait(epollFd, events.data(), static_cast<int>(events.size()), 1000);
        if (n == -1) {
            if (errno == EINTR) continue;
            perror("epoll_wait");
            return 1;
        }

        for (int i = 0; i < n; ++i) {
            const int fd = events[i].data.fd;

            if (fd == listenFd) {
                while (accepting) {
                    int c = accept4(listenFd, nullptr, nullptr, SOCK_NONBLOCK);
                    if (c == -1) break;

                    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                    ++accepted;

                    if (opt.acceptMax > 0 && accepted > opt.acceptMax) {
                        close(c);
                        --accepted;
                        accepting = false;
                        epoll_ctl(epollFd, EPOLL_CTL_DEL, listenFd, nullptr);
                        break;
                    }

                    epoll_event cev{};
                    cev.events = EPOLLIN;
                    cev.data.fd = c;
                    epoll_ctl(epollFd, EPOLL_CTL_ADD, c, &cev);
                    buffers[c];
                }

                if (!shed && opt.shedAtAccepted > 0 && accepted >= opt.shedAtAccepted)
                    doShed(-1);
                continue;
            }

            auto bufIt = buffers.find(fd);
            if (bufIt == buffers.end())
                continue;

            bool closeIt = false;
            while (true) {
                ssize_t got = recv(fd, in.data(), in.size(), MSG_DONTWAIT);
                if (got > 0) {
                    bufIt->second.append(in.data(), static_cast<size_t>(got));
                    continue;
                }
                if (got == 0) closeIt = true;
                else if (errno != EAGAIN && errno != EWOULDBLOCK) closeIt = true;
                break;
            }

            // One response per complete request head; the harness never sends bodies.
            size_t pos;
            while ((pos = bufIt->second.find("\r\n\r\n")) != std::string::npos) {
                bufIt->second.erase(0, pos + 4);
                ++requests;
                const char *resp = opt.connectionClose ? kResponseClose : kResponse;
                const size_t len = strlen(resp);
                if (send(fd, resp, len, MSG_NOSIGNAL) != static_cast<ssize_t>(len))
                    closeIt = true;
                if (opt.connectionClose) {
                    closeIt = true;
                    break;
                }
            }

            // Shedding mid-run: keeps this connection so bufIt stays valid.
            if (!shed && opt.shedAfterRequests > 0 && requests >= opt.shedAfterRequests)
                doShed(fd);

            if (closeIt) {
                epoll_ctl(epollFd, EPOLL_CTL_DEL, fd, nullptr);
                close(fd);
                buffers.erase(bufIt);
            }
        }
    }
}
