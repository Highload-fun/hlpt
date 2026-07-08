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

#include "unistd.h"
#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cstring>
#include <sys/uio.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include "Connection.h"
#include "TasksManager.h"
#include "Task.h"

namespace {
const size_t READ_CHUNK = 64 * 1024;
const size_t MAX_WRITE_IOV = 128;

bool findHeaderBoundary(const std::string &input, size_t start, size_t &headerEnd, size_t &bodyStart) {
    auto crlf = input.find("\r\n\r\n", start);
    if (crlf != std::string::npos) {
        headerEnd = crlf;
        bodyStart = crlf + 4;
        return true;
    }

    auto lf = input.find("\n\n", start);
    if (lf != std::string::npos) {
        headerEnd = lf;
        bodyStart = lf + 2;
        return true;
    }

    return false;
}

void parseResponseHeaders(const std::string &input, size_t start, size_t headerEnd, size_t &contentLength,
                          bool &connectionClose) {
    contentLength = 0;
    connectionClose = false;

    auto pos = input.find('\n', start);
    if (pos == std::string::npos || pos >= headerEnd)
        return;
    ++pos;

    while (pos < headerEnd) {
        auto eol = input.find('\n', pos);
        if (eol == std::string::npos || eol > headerEnd)
            eol = headerEnd;

        auto length = eol - pos;
        if (length > 0 && input[pos + length - 1] == '\r')
            --length;
        if (length == 0)
            break;

        auto colon = input.find(':', pos);
        if (colon != std::string::npos && colon < pos + length) {
            auto valueStart = colon + 1;
            auto valueEnd = pos + length;
            while (valueStart < valueEnd && std::isspace(static_cast<unsigned char>(input[valueStart])))
                ++valueStart;
            while (valueEnd > valueStart && std::isspace(static_cast<unsigned char>(input[valueEnd - 1])))
                --valueEnd;

            if (caseInsensitiveCompare(input.data() + pos, colon - pos, "content-length")) {
                size_t parsed = 0;
                for (auto p = valueStart; p < valueEnd && input[p] >= '0' && input[p] <= '9'; ++p)
                    parsed = parsed * 10 + (input[p] - '0');
                contentLength = parsed;
            } else if (caseInsensitiveCompare(input.data() + pos, colon - pos, "connection")) {
                if (caseInsensitiveCompare(input.data() + valueStart, valueEnd - valueStart, "close"))
                    connectionClose = true;
            }
        }

        pos = eol + 1;
    }
}
}

Connection::Connection(int sockFd, TasksManager &tasksManager, size_t pipelineDepth)
        : fd(sockFd), tasksManager(tasksManager), pipelineDepth(std::max<size_t>(1, pipelineDepth)) {}

Connection::ProcessResult Connection::Process(uint32_t flags) {
    std::lock_guard lock(mtx);

    if (flags & EPOLLIN) {
        auto res = readAvailable();
        if (res == CLOSED)
            return CLOSED;

        res = processResponses();
        if (res == CLOSED)
            return CLOSED;
    }

    if ((flags & (EPOLLHUP | EPOLLERR)) && !eof) {
        if (inFlight.empty() && input.empty())
            return closeClean();
        return closeWithError("Connection closed by server");
    }

    if (eof) {
        auto res = processResponses();
        if (res == CLOSED)
            return CLOSED;

        if (inFlight.empty())
            return closeClean();

        return closeWithError("Truncated HTTP response");
    }

    if (!input.empty() && inFlight.empty())
        return closeWithError("Unexpected HTTP response");

    if (flags & EPOLLOUT || inFlight.size() < pipelineDepth) {
        auto res = fillPipeline();
        if (res == CLOSED || res == IDLE)
            return res;
    }

    if (noMoreRequests && inFlight.empty())
        return closeClean();

    if (inFlight.empty() && writeQueue.empty())
        return IDLE;

    return ACTIVE;
}

Connection::ProcessResult Connection::fillPipeline() {
    if (!writeQueue.empty()) {
        auto res = flushWriteQueue();
        if (res == CLOSED || !writeQueue.empty())
            return res;
    }

    while (!noMoreRequests && inFlight.size() < pipelineDepth) {
        auto task = tasksManager.NextTask();
        if (task == nullptr)
            break;

        if (!task->Response().empty())
            throw std::runtime_error("Not empty response");

        task->connection = this;
        task->Start();
        inFlight.emplace_back(task);
        writeQueue.emplace_back(task);
    }

    if (!writeQueue.empty())
        return flushWriteQueue();

    return inFlight.empty() ? IDLE : ACTIVE;
}

Connection::ProcessResult Connection::flushWriteQueue() {
    while (!writeQueue.empty()) {
        iovec iov[MAX_WRITE_IOV]{};
        size_t iovCnt = 0;
        auto offset = writeOffset;

        for (auto *task: writeQueue) {
            const auto &request = task->Request();
            const auto &body = task->Body();
            const auto total = request.size() + body.size();
            if (offset >= total) {
                offset -= total;
                continue;
            }

            if (offset < request.size()) {
                iov[iovCnt++] = {
                        const_cast<char *>(request.data() + offset),
                        request.size() - offset
                };
                if (!body.empty()) {
                    if (iovCnt == MAX_WRITE_IOV)
                        break;
                    iov[iovCnt++] = {const_cast<char *>(body.data()), body.size()};
                }
            } else {
                const auto bodyOffset = offset - request.size();
                iov[iovCnt++] = {const_cast<char *>(body.data() + bodyOffset), body.size() - bodyOffset};
            }

            if (iovCnt == MAX_WRITE_IOV)
                break;
            offset = 0;
        }

        if (iovCnt == 0) {
            writeQueue.clear();
            writeOffset = 0;
            return ACTIVE;
        }

        msghdr msg{};
        msg.msg_iov = iov;
        msg.msg_iovlen = iovCnt;

        auto const written = sendmsg(fd, &msg, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (written == -1) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return ACTIVE;
            return closeWithError(std::string("Cannot write to socket: ") + strerror(errno));
        }

        if (written == 0)
            return ACTIVE;

        auto remaining = static_cast<size_t>(written);
        while (remaining > 0 && !writeQueue.empty()) {
            auto *task = writeQueue.front();
            const auto total = task->Request().size() + task->Body().size();
            const auto available = total - writeOffset;

            if (remaining < available) {
                writeOffset += remaining;
                remaining = 0;
            } else {
                remaining -= available;
                writeQueue.pop_front();
                writeOffset = 0;
            }
        }
    }

    return ACTIVE;
}

Connection::ProcessResult Connection::readAvailable() {
    char buffer[READ_CHUNK];

    while (true) {
        auto bytesRead = recv(fd, buffer, sizeof(buffer), MSG_DONTWAIT);
        if (bytesRead == -1) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return ACTIVE;
            } else {
                return closeWithError(std::string("Cannot read from server: ") + strerror(errno));
            }
        } else if (bytesRead == 0) {
            eof = true;
            return ACTIVE;
        } else {
            input.append(buffer, bytesRead);
            if (static_cast<size_t>(bytesRead) < sizeof(buffer))
                return ACTIVE;
        }
    }
}

Connection::ProcessResult Connection::processResponses() {
    size_t consumed = 0;

    while (!inFlight.empty()) {
        size_t headerEnd = 0;
        size_t bodyStart = 0;
        if (!findHeaderBoundary(input, consumed, headerEnd, bodyStart))
            break;

        if (input.compare(consumed, 9, "HTTP/1.1 ") != 0)
            return closeWithError(std::string("Unsupported HTTP version: ") + input.substr(consumed, 8));

        size_t contentLength = 0;
        bool connectionClose = false;
        parseResponseHeaders(input, consumed, headerEnd, contentLength, connectionClose);

        const auto responseEnd = bodyStart + contentLength;
        if (input.size() < responseEnd)
            break;

        auto task = inFlight.front();
        task->Response().assign(input.data() + consumed, responseEnd - consumed);
        tasksManager.FinishTask(task);
        inFlight.pop_front();
        consumed = responseEnd;

        if (connectionClose)
            noMoreRequests = true;
    }

    if (consumed > 0) {
        if (consumed == input.size())
            input.clear();
        else
            input.erase(0, consumed);
    }

    return ACTIVE;
}

Connection::ProcessResult Connection::closeClean() {
    if (fd != -1) {
        close(fd);
        fd = -1;
    }
    return CLOSED;
}

Connection::ProcessResult Connection::closeWithError(const std::string &error) {
    while (!inFlight.empty()) {
        auto task = inFlight.front();
        task->SetError(error);
        tasksManager.FinishTask(task);
        inFlight.pop_front();
    }

    writeQueue.clear();
    writeOffset = 0;
    input.clear();
    return closeClean();
}
