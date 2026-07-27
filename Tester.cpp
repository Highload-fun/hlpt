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
#include <mutex>
#include <netdb.h>
#include "stdexcept"

#include "Tester.h"
#include "Connection.h"

const int MAX_EVENTS = 64;

// How long the kernel may keep retransmitting a SYN before it gives up. Without
// this a dropped SYN parks a slot for ~2 minutes, which is how a server with a
// tiny accept backlog used to sit out an entire run unnoticed. Warm-up is more
// patient than the timed phase, where a slot that cannot be refilled quickly is
// charged and retried.
const int WARMUP_SYN_RETRIES = 2;   // ~7s
const int TIMED_SYN_RETRIES = 1;    // ~3s

const unsigned MIN_RETRY_MS = 10;
const unsigned MAX_RETRY_MS = 500;

Tester::Tester(std::string &host, uint16_t port, TasksManager &tasksManager, uint32_t poolSize)
        : tasksManager(tasksManager), slots(poolSize) {
    serverAddr.sin_family = AF_INET;
    serverAddr.sin_port = htons(port);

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
    Shutdown();
}

void Tester::startConnectLocked(uint32_t idx) {
    Slot &slot = slots[idx];

    int sockFd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (sockFd == -1) {
        scheduleRetryLocked(slot);
        return;
    }

    int one = 1;
    setsockopt(sockFd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    int synRetries = timed.load() ? TIMED_SYN_RETRIES : WARMUP_SYN_RETRIES;
    setsockopt(sockFd, IPPROTO_TCP, TCP_SYNCNT, &synRetries, sizeof(synRetries));

    if (connect(sockFd, (sockaddr *) &serverAddr, sizeof(serverAddr)) == -1 && errno != EINPROGRESS) {
        close(sockFd);
        scheduleRetryLocked(slot);
        return;
    }

    auto *connection = new Connection(sockFd, idx, tasksManager);

    epoll_event event{};
    event.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET;
    event.data.ptr = connection;
    if (epoll_ctl(epollFd, EPOLL_CTL_ADD, sockFd, &event) == -1) {
        delete connection;
        scheduleRetryLocked(slot);
        return;
    }

    slot.conn = connection;
    slot.startedAt = std::chrono::steady_clock::now();
    slot.retryAt = {};
    occupiedSlots.fetch_add(1);
}

void Tester::scheduleRetryLocked(Slot &slot) {
    slot.backoffMs = slot.backoffMs == 0 ? MIN_RETRY_MS : std::min(slot.backoffMs * 2, MAX_RETRY_MS);
    slot.retryAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(slot.backoffMs);
}

void Tester::refillLocked(std::chrono::steady_clock::time_point now) {
    for (uint32_t i = 0; i < slots.size(); ++i) {
        Slot &slot = slots[i];
        if (slot.conn == nullptr && now >= slot.retryAt)
            startConnectLocked(i);
    }
}

void Tester::onEstablished(Connection *connection) {
    std::lock_guard lock(poolMtx);

    Slot &slot = slots[connection->Slot()];
    slot.charged = false;
    slot.backoffMs = 0;

    totalConnections.fetch_add(1);
    liveConnections.fetch_add(1);
}

void Tester::onClosed(Connection *connection) {
    if (!connection->Retire())
        return;

    const uint32_t idx = connection->Slot();
    const bool wasEstablished = connection->WasEstablished();
    const bool solicited = connection->SolicitedClose();

    std::lock_guard lock(poolMtx);

    Slot &slot = slots[idx];
    const bool ownsSlot = slot.conn == connection;
    if (ownsSlot) {
        slot.conn = nullptr;
        occupiedSlots.fetch_sub(1);
    }

    if (wasEstablished)
        liveConnections.fetch_sub(1);

    if (timed.load()) {
        if (wasEstablished) {
            // A server that drops a live connection is shedding load. An
            // explicit `Connection: close` is the honest way to do it, and it
            // costs the server a fresh handshake instead.
            if (!solicited) {
                connectionErrors.fetch_add(1);
                slot.charged = true;
            }
        } else if (!slot.charged) {
            // Could not refill the slot. Charged once per lost connection, not
            // once per retry.
            connectionErrors.fetch_add(1);
            slot.charged = true;
        }
    }

    if (ownsSlot) {
        if (wasEstablished && solicited) {
            slot.backoffMs = 0;
            slot.retryAt = std::chrono::steady_clock::now();
        } else {
            scheduleRetryLocked(slot);
        }
    }

    graveyard.push_back(connection);
}

void Tester::Warmup(std::chrono::nanoseconds window) {
    if (epollFd == -1)
        return;

    const auto warmupStarted = std::chrono::steady_clock::now();
    const auto deadline = warmupStarted + window;

    {
        std::lock_guard lock(poolMtx);
        for (uint32_t i = 0; i < slots.size(); ++i)
            startConnectLocked(i);
    }

    while (liveConnections.load() < slots.size()) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
            break;

        drainEvents(1);

        std::lock_guard lock(poolMtx);
        refillLocked(std::chrono::steady_clock::now());
    }

    // Settle before the clock starts: no half-open handshake may leak into the
    // measured phase.
    std::lock_guard lock(poolMtx);
    for (Slot &slot: slots) {
        if (slot.conn == nullptr || slot.conn->WasEstablished())
            continue;

        epoll_ctl(epollFd, EPOLL_CTL_DEL, slot.conn->Fd(), nullptr);
        slot.conn->Retire();
        graveyard.push_back(slot.conn);
        slot.conn = nullptr;
        occupiedSlots.fetch_sub(1);
        slot.retryAt = {};
        slot.backoffMs = 0;
    }

    connectionsDuration.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - warmupStarted).count());
}

void Tester::StartTimedPhase() {
    std::lock_guard lock(poolMtx);

    timed.store(true);

    for (Slot &slot: slots) {
        if (slot.conn != nullptr)
            continue;

        // The server would not take this connection during the whole warm-up
        // window. That is one connection of the advertised load it is not
        // carrying, so charge it - and keep trying to fill the slot.
        connectionErrors.fetch_add(1);
        slot.charged = true;
    }
}

void Tester::drainEvents(int timeoutMs) {
    epoll_event events[MAX_EVENTS];

    int numEvents = epoll_wait(epollFd, events, MAX_EVENTS, timeoutMs);
    if (numEvents == -1) {
        if (errno == EINTR)
            return;
        if (!tasksManager.AllDone())
            throw std::runtime_error(std::string("Error in epoll_wait: ") + strerror(errno));
        return;
    }

    for (int i = 0; i < numEvents; ++i)
        processConnection((Connection *) events[i].data.ptr, events[i].events);
}

void Tester::Run() {
    if (epollFd == -1)
        return;

    auto nextRefill = std::chrono::steady_clock::now();

    while (!tasksManager.AllDone()) {
        drainEvents(0);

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

        if (occupiedSlots.load() < slots.size()) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= nextRefill) {
                nextRefill = now + std::chrono::milliseconds(20);
                // Whichever worker gets there first refills; the rest carry on
                // driving requests instead of queueing behind it.
                std::unique_lock lock(poolMtx, std::try_to_lock);
                if (lock.owns_lock())
                    refillLocked(now);
            }
        }
    }
}

void Tester::Shutdown() {
    if (epollFd == -1)
        return;

    {
        std::lock_guard lock(poolMtx);
        for (Slot &slot: slots) {
            if (slot.conn == nullptr)
                continue;

            epoll_ctl(epollFd, EPOLL_CTL_DEL, slot.conn->Fd(), nullptr);
            delete slot.conn;
            slot.conn = nullptr;
        }
        for (Connection *connection: graveyard)
            delete connection;
        graveyard.clear();
    }
    occupiedSlots.store(0);
    liveConnections.store(0);

    close(epollFd);
    epollFd = -1;
}

void Tester::processConnection(Connection *connection, uint32_t flags) {
    switch (connection->Process(flags)) {
        case Connection::ESTABLISHED:
            onEstablished(connection);
            if (flags & (EPOLLIN | EPOLLRDHUP)) {
                // Accepted and dropped in the same breath. Re-process without
                // EPOLLOUT so it is recognised as closed instead of being parked
                // in the idle stack as a live connection that is not.
                processConnection(connection, flags & ~EPOLLOUT);
            } else if (timed.load()) {
                // Mid-run refill: put it straight to work.
                processConnection(connection, EPOLLOUT);
            } else {
                idleConnectionsMtx.lock();
                idleConnections.emplace(connection);
                idleConnectionsMtx.unlock();
            }
            break;
        case Connection::CLOSED:
            onClosed(connection);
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
