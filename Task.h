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

#ifndef HLPT_TASK_H
#define HLPT_TASK_H

#include <utility>
#include <vector>
#include <chrono>
#include <iostream>
#include <cstdint>
#include <unordered_map>
#include <nlohmann/json.hpp>
#include "HttpResponse.h"
#include "Connection.h"

class Connection;

using json = nlohmann::json;

enum HttpMethod {
    GET, POST, PUT, DELETE, HEAD, PATCH
};

const static std::unordered_map<std::string, HttpMethod> HttpMethodsFromString = {
        {"GET",    GET},
        {"POST",   POST},
        {"PUT",    PUT},
        {"DELETE", DELETE},
        {"HEAD",   HEAD},
        {"PATCH",  PATCH},
};

const static std::unordered_map<HttpMethod, std::string> HttpMethodsToString = {
        {GET,    "GET"},
        {POST,   "POST"},
        {PUT,    "PUT"},
        {DELETE, "DELETE"},
        {HEAD,   "HEAD"},
        {PATCH,  "PATCH"},
};

inline std::string headersToString(const std::unordered_map<std::string, std::string> &headers) {
    std::string res;

    for (const auto &it: headers) {
        res += it.first + ": " + it.second + "\r\n";
    }

    return res;
}

class Task {
public:
    struct Checks {
        uint16_t statusCode;
        std::unordered_map<std::string, std::string> headers;
        json jsonBody;
        std::string textBody;
    };

    explicit Task(uint32_t id, uint32_t dependsOnCnt, HttpMethod httpMethod, const std::string &location,
                  const std::string &path, const std::string &query, const std::string &host,
                  const std::unordered_map<std::string, std::string> &headers, const std::string &body,
                  const Checks checks)
            : id(id), dependsOnCnt(dependsOnCnt), httpMethod(httpMethod), location(location), path(path), body(body),
              checks(checks),
              request(
                      HttpMethodsToString.at(httpMethod) + " " + path + (query.empty() ? "" : "?" + query) +
                      " HTTP/1.1\r\n" +
                      "Host: " + host + "\r\n" +
                      "User-Agent: HighLoad Performance Tester 1.0\r\n" +
                      (body.empty() ? "" : "Content-Length: " + std::to_string(body.size()) + "\r\n") +
                      headersToString(headers) + "\r\n"
              ) {
        response.reserve(1024 * 2);
    }

    inline void Start() {
//        std::cerr << "Task " << id << " started\n";
        started = std::chrono::high_resolution_clock::now();
    };

    inline void Finish() {
        finished = std::chrono::high_resolution_clock::now();
//        std::cerr << "Task " << id << " finished\n";
    };

    inline bool FinishDependency() { // returns true if no more dependencies
//        return dependsOnCnt.fetch_sub(1) == 1;
        auto cnt = dependsOnCnt.fetch_sub(1);
//        std::cerr << "Task " << id << " locked by " << cnt - 1 << " other tasks\n";
        return cnt == 1;
    }

    inline bool HasDependency() { return dependsOnCnt > 0; }

    bool Check() {
        if (!error.empty())
            return false;

        if (started.time_since_epoch().count() == 0) {
            error = "Task hasn't been started";
            return false;
        }

        if (finished.time_since_epoch().count() == 0) {
            error = "Task hasn't been finished";
            return false;
        }

        HttpResponse httpResponse;
        httpResponse.Parse(response);

        if (httpResponse.statusCode != checks.statusCode) {
            error = "Invalid Status Code, expected " + std::to_string(checks.statusCode) + ", got " +
                    std::to_string(httpResponse.statusCode);
            return false;
        }

        for (const auto &header: checks.headers) {
            auto name = header.first;
            toLower(name);
            const auto respHeaderIt = httpResponse.headers.find(name);
            if (respHeaderIt == httpResponse.headers.cend()) {
                error = "Missed response header " + header.first;
                return false;
            }

            if (respHeaderIt->second != header.second) {
                error = "Invalid response header " + header.first + ": expected '" + header.second + "', got '" +
                        respHeaderIt->second + "'";
                return false;
            }
        }

        if (!checks.jsonBody.empty()) {
            try {
                auto responseJson = json::parse(httpResponse.body);
                auto diff = json::diff(responseJson, checks.jsonBody);
                if (!diff.empty()) {
                    error = "Invalid JSON: expected " + checks.jsonBody.dump() + ", got " +
                            responseJson.dump();
                    return false;
                }
            } catch (json::exception &e) {
                error = std::string("Cannot parse response JSON: ") + e.what();
                return false;
            }
        }

        if (!checks.textBody.empty() && checks.textBody != httpResponse.body) {
            error = "Invalid text: expected '" + checks.textBody + "', got '" +
                    httpResponse.body + "'";
            return false;
        }

        return true;
    }

    inline const std::string &Path() { return path; };

    inline HttpMethod Method() { return httpMethod; };

    inline const std::string &Location() { return location; };

    inline const std::string &Request() { return request; };

    inline const std::string &Body() { return body; };

    inline std::string &Response() { return response; };

    inline const auto &Started() { return started; };

    inline const auto &Finished() { return finished; };

    inline const std::string &Error() { return error; };

    inline void SetError(const std::string &err) { error = err; };

    [[nodiscard]] inline uint32_t Id() const { return id; };

    int64_t Duration() {
        if (finished.time_since_epoch().count() == 0)
            return 0;

        return std::chrono::duration_cast<std::chrono::nanoseconds>(finished - started).count();
    }

    Connection *connection{};

private:
    const uint32_t id;
    std::atomic_uint32_t dependsOnCnt;
    const HttpMethod httpMethod;
    const std::string location;
    const std::string path;
    const std::string body;
    const std::string request;
    const Checks checks;
    std::string response;
    std::string error;
    std::chrono::time_point<std::chrono::high_resolution_clock, std::chrono::nanoseconds> started;
    std::chrono::time_point<std::chrono::high_resolution_clock, std::chrono::nanoseconds> finished;
};


#endif //HLPT_TASK_H
