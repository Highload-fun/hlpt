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

#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>

class TasksManager;

class Task;

class Connection {
public:
    enum ProcessResult {
        ACTIVE, CLOSED, IDLE
    };

    explicit Connection(int sockFd, TasksManager &tasksManager, size_t pipelineDepth);

    ProcessResult Process(uint32_t flags);

private:
    ProcessResult fillPipeline();

    ProcessResult flushWriteQueue();

    ProcessResult readAvailable();

    ProcessResult processResponses();

    ProcessResult closeClean();

    ProcessResult closeWithError(const std::string &error);

    std::mutex mtx;
    int fd;
    TasksManager &tasksManager;
    const size_t pipelineDepth;
    std::deque<Task *> inFlight;
    std::string input;
    std::deque<Task *> writeQueue;
    size_t writeOffset = 0;
    bool eof = false;
    bool noMoreRequests = false;
};


#endif //HLPT_CONNECTION_H
