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

#ifndef HLPT_HTTPRESPONSE_H
#define HLPT_HTTPRESPONSE_H

#include <string>
#include <sstream>
#include <unordered_map>
#include "strutils.h"

class HttpResponse {
public:
    void Parse(const std::string &response) {
        std::istringstream stream(response);
        std::string line;
        std::getline(stream, line);
        size_t headerLength = line.size() + 1;

        std::istringstream lineStream(line);
        lineStream >> line >> statusCode;

        while (std::getline(stream, line)) {
            headerLength += line.size() + 1;
            if (line.ends_with('\r'))
                line.resize(line.size() - 1);

            if (line.empty()) {
                body = response.substr(headerLength, -1);
                break;
            }

            auto colonPos = line.find(':');
            if (colonPos != std::string::npos) {
                std::string key = line.substr(0, colonPos);
                while (std::isspace(line.at(++colonPos))) {}
                std::string value = line.substr(colonPos);

                toLower(key);
                headers.emplace(key, value);
            }
        }
    }

    uint16_t statusCode{};
    std::unordered_map<std::string, std::string> headers;
    std::string body;
};


#endif //HLPT_HTTPRESPONSE_H
