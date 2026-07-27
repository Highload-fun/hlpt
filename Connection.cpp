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
#include <iostream>
#include <cstring>
#include <sys/uio.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include "Connection.h"

Connection::Connection(int sockFd, uint32_t slot, TasksManager &tasksManager)
        : fd(sockFd), slot(slot), tasksManager(tasksManager) {}

Connection::~Connection() {
    if (fd != -1)
        close(fd);
}

Connection::ProcessResult Connection::Process(uint32_t flags) {
    std::lock_guard lock(mtx);

    if (status == DEAD)
        return CLOSED;

    if (flags & (EPOLLERR | EPOLLHUP))
        return doClose();

    switch (status) {
        case CONNECTING:
            if (!(flags & (EPOLLOUT | EPOLLIN)))
                return ACTIVE;
            return processConnecting();
        case NEW:
            // Readable with no request in flight: the server closed the
            // connection, or is talking out of turn. Either way it is unusable.
            // This has to be tested before EPOLLOUT, because a closed socket is
            // reported as both readable and writable - preferring EPOLLOUT here
            // silently swallows the close of every connection that happens to
            // have no task to send.
            if (flags & (EPOLLIN | EPOLLRDHUP))
                return doClose();
            if (flags & EPOLLOUT)
                return processNew();
            return ACTIVE;
        case READ_HEADER:
            return processReadHeader();
        case READ_BODY:
            return processReadBody();
        default:
            return ACTIVE;
    }
}

Connection::ProcessResult Connection::processConnecting() {
    int err = 0;
    socklen_t len = sizeof(err);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == -1 || err != 0)
        return doClose();

    wasEstablished = true;
    status = NEW;

    return ESTABLISHED;
}

Connection::ProcessResult Connection::doClose() {
    if (fd != -1) {
        close(fd);
        fd = -1;
    }
    status = DEAD;

    return CLOSED;
}

Connection::ProcessResult Connection::processNew() {
    if (curTask != nullptr && curTask->Finished().time_since_epoch().count() == 0)
        throw std::runtime_error(
                "replace not finished task " + std::to_string(curTask->Id()) + " response:\n" + curTask->Response());

    if (connectionClose)
        return doClose();

    curTask = tasksManager.NextTask();
    if (curTask == nullptr) {
        return IDLE;
    }
    pos = 0;
    contentLength = 0;
    headerSize = 0;
    if (!curTask->Response().empty())
        throw std::runtime_error("Not empty response");

    curTask->Start();

    const iovec iov[2]{
            {(void *) curTask->Request().data(), curTask->Request().size()},
            {(void *) curTask->Body().data(),    curTask->Body().size()}
    };

//    std::cerr << addPrefix("> ", curTask->Request() + curTask->Body()) << "\n\n";

    auto const written = writev(fd, iov, 2);
//    std::cerr << "Task=" << curTask->Id() << " started in fd=" << fd << " written " << written << "\n";
    if (written == -1 || written != curTask->Request().size() + curTask->Body().size()) {
        return processError(std::string("Cannot write to socket: ") + strerror(errno));
    }

    status = READ_HEADER;

//    epoll_event event{};
//    event.events = EPOLLIN | EPOLLET | EPOLLONESHOT;
//    event.data.ptr = this;
//    epoll_ctl(epollFd, EPOLL_CTL_MOD, fd, &event);

    return ACTIVE;
}

Connection::ProcessResult Connection::processReadHeader() {
    ssize_t bytesRead = readToResponse(1024);
    if (bytesRead < 0)
        return processError(std::string("Cannot read from server: ") + strerror(errno));
    else if (bytesRead == 0 && !eof) {
        std::cerr << "Read 0 and !eof, task " << curTask->Id() << "\n";
        return ACTIVE;
    }

    while (true) {
        auto eol = curTask->Response().find('\n', pos);
        if (eol == std::string::npos) {
            if (eof)
                return processError("Truncated HTTP header");
            break;
        }

        auto length = eol - pos;
        if (length > 0 && curTask->Response().at(pos + length - 1) == '\r')
            --length;

        if (pos == 0) {
            if (!curTask->Response().starts_with("HTTP/1.1 "))
                return processError(std::string("Unsupported HTTP version: ") + curTask->Response().substr(0, 8));
        } else {
            if (length == 0) {
                headerSize = pos + (curTask->Response().at(pos) == '\r' ? 2 : 1);
                break;
            } else if (length > 15 && curTask->Response().at(pos + 14) == ':' &&
                       caseInsensitiveCompare(curTask->Response().data() + pos, 14, "content-length")) {
                auto lenPos = pos + 15;
                while (std::isspace(curTask->Response().at(lenPos)))
                    ++lenPos;
                contentLength = std::atol(curTask->Response().c_str() + lenPos);
            } else if (length > 11 && curTask->Response().at(pos + 10) == ':' &&
                       caseInsensitiveCompare(curTask->Response().data() + pos, 10, "connection")) {
                auto startPos = pos + 10;
                while (curTask->Response().at(startPos) == ':' || std::isspace(curTask->Response().at(startPos)))
                    ++startPos;

                if (startPos + 5 < eol &&
                    caseInsensitiveCompare(curTask->Response().data() + startPos, 5, "close"))
                    connectionClose = true;
            }
        }

        pos = eol + 1;
    }

    if (headerSize > 0 && headerSize + contentLength <= curTask->Response().size()) {
        tasksManager.FinishTask(curTask);
        status = NEW;
        return processNew();
    }

    if (eof)
        return processError("Truncated HTTP response");

    if (headerSize > 0)
        status = READ_BODY;

    return ACTIVE;
}

Connection::ProcessResult Connection::processReadBody() {
    ssize_t bytesRead = readToResponse(headerSize + contentLength - curTask->Response().size());
    if (bytesRead < 0) {
        return processError(std::string("Cannot read from server: ") + strerror(errno));
    }

    if (headerSize + contentLength == curTask->Response().size()) {
        tasksManager.FinishTask(curTask);
        status = NEW;
        return processNew();
    }

    if (eof) {
        return processError("Truncated HTTP response");
    }

    return ACTIVE;
}

Connection::ProcessResult Connection::processError(const std::string &error) {
    tasksManager.FinishTask(curTask);
//    std::cerr << "Error in fd=" << fd << ", task=" << curTask->Id() << ": " << error << "\n";
    curTask->SetError(error);
    return doClose();
}

ssize_t Connection::readToResponse(size_t size) {
    if (size == 0)
        return 0;

    ssize_t totalRead = 0;

    while (true) {
        auto prevSize = curTask->Response().size();
        curTask->Response().resize(prevSize + size);

        auto bytesRead = recv(fd, curTask->Response().data() + prevSize, size, MSG_DONTWAIT);
        if (bytesRead == -1) {
            curTask->Response().resize(prevSize);
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return totalRead;
            } else {
                return -1;
            }
        } else if (bytesRead == 0) {
            eof = true;
            return totalRead;
        } else {
            totalRead += bytesRead;
            curTask->Response().resize(prevSize + bytesRead);
            // A short read means the socket buffer is now drained, so there is
            // no more data to pull right now. Returning here avoids the extra
            // recv() that would only come back EAGAIN (~1 wasted syscall per
            // response). This is edge-triggered-safe: we consumed everything
            // currently available, so the next EPOLLIN edge fires when more
            // data arrives. Only keep looping on a full-size read, where the
            // buffer may still hold more.
            if (static_cast<size_t>(bytesRead) < size)
                return totalRead;
        }
    }
}
