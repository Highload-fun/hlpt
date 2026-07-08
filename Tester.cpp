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

#include <unistd.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <cstring>
#include <netdb.h>
#include "stdexcept"

#include "Tester.h"
#include "Connection.h"
#include "Defer.h"

const int MAX_EVENTS = 64;

Tester::Tester(const std::string &host, uint16_t port, TasksManager &tasksManager, size_t pipelineDepth)
        : tasksManager(tasksManager), pipelineDepth(pipelineDepth) {
    serverAddr.sin_family = AF_INET;
    serverAddr.sin_port = htons(port);
//    inet_pton(AF_INET, host.c_str(), &serverAddr.sin_addr);

    addrinfo hints{}, *res;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;

    {
        auto code = getaddrinfo(host.c_str(), nullptr, &hints, &res);
        if (code != 0) {
            if (code == EAI_AGAIN) // Testing container is not available
                return;

            throw std::runtime_error(std::string("Error in getaddrinfo: ") + gai_strerror(code));
        }
    }

    memcpy(&serverAddr.sin_addr, &((struct sockaddr_in *) res->ai_addr)->sin_addr, sizeof(struct in_addr));

    freeaddrinfo(res);

    epollFd = epoll_create1(0);
    if (epollFd == -1) {
        throw std::runtime_error(std::string("Cannot create epoll: ") + strerror(errno));
    }
}

Tester::~Tester() {
    if (epollFd != -1)
        close(epollFd);
}

int Tester::Connect() {
    if (epollFd == -1)
        return -1;

    totalConnections.fetch_add(1);

    auto started = std::chrono::high_resolution_clock::now();
    Defer defer([this, &started]() {
        connectionsDuration.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::high_resolution_clock::now() - started).count());
    });

    int sockFd = socket(AF_INET, SOCK_STREAM, 0);
    if (sockFd == -1) { ;
        return -1;
    }

    int one = 1;
    setsockopt(sockFd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    if (connect(sockFd, (sockaddr *) &serverAddr, sizeof(serverAddr)) == -1) {
        close(sockFd);
        return -1;
    }

    epoll_event event{};
    event.events = EPOLLIN | EPOLLOUT | EPOLLET;
    auto connection = new Connection(sockFd, tasksManager, pipelineDepth);
    event.data.ptr = connection;

    // Register the socket with epoll
    if (epoll_ctl(epollFd, EPOLL_CTL_ADD, sockFd, &event) == -1) {
        delete connection;
        close(sockFd);
        return -1;
    }

    return 0;
}

void Tester::Run() {
    if (epollFd == -1)
        return;

    struct epoll_event events[MAX_EVENTS];

    while (!tasksManager.AllDone()) {
        int numEvents = epoll_wait(epollFd, events, MAX_EVENTS, 0);
        if (numEvents == -1) {
            if (!tasksManager.AllDone())
                throw std::runtime_error(std::string("Error in epoll_wait: ") + strerror(errno));
        }

        for (int i = 0; i < numEvents; ++i) {
//            std::cerr << "Events: " << events[i].events << "\n";

            if (events[i].events & (EPOLLIN | EPOLLOUT | EPOLLERR | EPOLLHUP)) {
                processConnection((Connection *) events[i].data.ptr, events[i].events);
            }
        }


        while (tasksManager.HasTasksInStack()) {
            idleConnectionsMtx.lock();
            if (idleConnections.empty()) {
                idleConnectionsMtx.unlock();
                break;
            }

            auto connection = idleConnections.top();
            idleConnections.pop();
            idleConnectionsMtx.unlock();
            processConnection(connection, EPOLLOUT);
        }
    }

}

void Tester::processConnection(Connection *connection, uint32_t flags) {
    switch (connection->Process(flags)) {
        case Connection::CLOSED:
            delete connection;
            if (!tasksManager.AllDone())
                Connect();
            break;
        case Connection::IDLE:
            idleConnectionsMtx.lock();
            idleConnections.emplace(connection);
//            std::cerr << "Idle connection, total: " << idleConnections.size() << "\n";
            idleConnectionsMtx.unlock();
            break;
        case Connection::ACTIVE:
            // Do nothing
            break;
    }
}
