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

#ifndef HLPT_CONNECTION_H
#define HLPT_CONNECTION_H

#include "TasksManager.h"

class TasksManager;

class Task;

class Connection {
public:
    enum ProcessResult {
        ACTIVE, CLOSED, IDLE, ESTABLISHED
    };

    explicit Connection(int sockFd, uint32_t slot, TasksManager &tasksManager);

    ~Connection();

    ProcessResult Process(uint32_t flags);

    [[nodiscard]] inline int Fd() const { return fd; }

    [[nodiscard]] inline uint32_t Slot() const { return slot; }

    // Whether the TCP handshake ever completed. Separates "the server would not
    // accept this connection" from "the server dropped an established one".
    [[nodiscard]] inline bool WasEstablished() const { return wasEstablished; }

    // Whether the server asked for the close with `Connection: close`. A
    // solicited close is legitimate and is not charged.
    [[nodiscard]] inline bool SolicitedClose() const { return connectionClose; }

    // True exactly once. A dead connection can be handed back from more than one
    // place - a worker that raced on its epoll events, or the idle stack it was
    // still sitting in - and it must only be accounted for once.
    inline bool Retire() { return !retired.exchange(true); }

private:
    enum Status {
        CONNECTING, NEW, READ_HEADER, READ_BODY, DEAD
    };

    ProcessResult processConnecting();

    ProcessResult processNew();

    ProcessResult processReadHeader();

    ProcessResult processReadBody();

    ProcessResult processError(const std::string &error);

    ProcessResult doClose();

    ssize_t readToResponse(size_t size);

    std::mutex mtx;
    std::atomic_bool retired{false};
    int fd;
    const uint32_t slot;
    TasksManager &tasksManager;
    Status status = CONNECTING;
    Task *curTask{};
    bool wasEstablished = false;
    bool eof = false;
    size_t pos = 0;
    size_t contentLength = 0;
    bool connectionClose = false;
    size_t headerSize = 0;
};


#endif //HLPT_CONNECTION_H
