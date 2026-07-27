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

#ifndef HLPT_TESTER_H
#define HLPT_TESTER_H

#include <arpa/inet.h>
#include <chrono>
#include <string>
#include <atomic>
#include <vector>
#include "TasksManager.h"
#include "Connection.h"

// The connection pool is a fixed set of slots. Each slot holds one keep-alive
// connection for the whole run; when its connection goes away the slot is
// refilled. Losing a slot is what the server is charged for, so the pool - not
// the raw socket count - is the unit everything here is organised around.
class Tester {
public:
    explicit Tester(std::string &host, uint16_t port, TasksManager &tasksManager, uint32_t poolSize);

    ~Tester();

    // Fills every slot, retrying whatever fails. Nothing is charged here: the
    // server is allowed to still be starting up, and a small accept backlog only
    // limits how many handshakes may be in flight, not how many the server ends
    // up holding. Returns when the pool is full or the window runs out.
    void Warmup(std::chrono::nanoseconds window);

    // Ends warm-up. Every slot still empty is a connection the server would not
    // accept, and is charged as one connection error.
    void StartTimedPhase();

    void Run();

    void Shutdown();

    [[nodiscard]] uint32_t PoolSize() const { return static_cast<uint32_t>(slots.size()); }

    // Cumulative successful handshakes, including refills.
    [[nodiscard]] uint32_t Connections() const { return totalConnections.load(); }

    [[nodiscard]] uint32_t LiveConnections() const { return liveConnections.load(); }

    [[nodiscard]] uint32_t ConnectionErrors() const { return connectionErrors.load(); }

    [[nodiscard]] int64_t ConnectionsDuration() const { return connectionsDuration.load(); }

private:
    struct Slot {
        Connection *conn = nullptr;
        std::chrono::steady_clock::time_point startedAt{};
        std::chrono::steady_clock::time_point retryAt{};
        unsigned backoffMs = 0;
        // Set when this slot has already been charged for its current outage, so
        // a server that stops accepting is charged once per lost connection
        // instead of once per retry.
        bool charged = false;
    };

    void processConnection(Connection *connection, uint32_t flags);

    void onEstablished(Connection *connection);

    void onClosed(Connection *connection);

    // All *Locked helpers require poolMtx. They only ever create connections -
    // destruction happens on the epoll event path, so a connection can never be
    // freed underneath a thread that is processing an event for it.
    void startConnectLocked(uint32_t idx);

    void scheduleRetryLocked(Slot &slot);

    void refillLocked(std::chrono::steady_clock::time_point now);

    void drainEvents(int timeoutMs);

    sockaddr_in serverAddr{};
    int epollFd = -1;
    TasksManager &tasksManager;
    std::stack<Connection *> idleConnections;
    std::mutex idleConnectionsMtx;

    std::vector<Slot> slots;
    // Dead connections are kept until Shutdown instead of being freed inline: a
    // pointer to one can still be sitting in the idle stack or in another
    // worker's hands when it dies, and freeing it there is a use-after-free.
    std::vector<Connection *> graveyard;
    std::mutex poolMtx;
    std::atomic_uint32_t occupiedSlots{};
    std::atomic_bool timed{false};

    std::atomic_uint32_t totalConnections{};
    std::atomic_uint32_t liveConnections{};
    std::atomic_uint32_t connectionErrors{};
    std::atomic_int64_t connectionsDuration{};
};


#endif //HLPT_TESTER_H
