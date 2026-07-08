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
#include <string>
#include <atomic>
#include "TasksManager.h"
#include "Connection.h"

class Tester {
public:
    explicit Tester(const std::string &host, uint16_t port, TasksManager &tasksManager, size_t pipelineDepth);

    ~Tester();

    int Connect();

    void Run();

private:
    void processConnection(Connection *connection, uint32_t flags);

    sockaddr_in serverAddr{};
    int epollFd = -1;
    TasksManager &tasksManager;
    const size_t pipelineDepth;
    std::stack<Connection *> idleConnections;
    std::mutex idleConnectionsMtx;
public:
    std::atomic_uint32_t totalConnections{};
    std::atomic_int64_t connectionsDuration{};
};


#endif //HLPT_TESTER_H
