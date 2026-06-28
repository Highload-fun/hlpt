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
    enum Status {
        NEW, READ_HEADER, READ_BODY
    };

    enum ProcessResult {
        ACTIVE, CLOSED, IDLE
    };

    explicit Connection(int sockFd, TasksManager &tasksManager);

    ProcessResult Process(uint32_t flags);

private:
    ProcessResult processNew();

    ProcessResult processReadHeader();

    ProcessResult processReadBody();

    ProcessResult processError(const std::string &error);

    ssize_t readToResponse(size_t size);

    std::mutex mtx;
    int fd;
    TasksManager &tasksManager;
    Status status = NEW;
    Task *curTask{};
    bool eof = false;
    size_t pos = 0;
    size_t contentLength = 0;
    bool connectionClose = 0;
    size_t headerSize = 0;
};


#endif //HLPT_CONNECTION_H
