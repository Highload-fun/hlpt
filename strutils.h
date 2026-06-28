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

#ifndef HLPT_STRUTILS_H
#define HLPT_STRUTILS_H

#include <string>

inline std::string addPrefix(const std::string &prefix, const std::string &s) {
    auto str = s;
    if (str.ends_with("\n"))
        str.resize(str.size() - 1);

    auto pos = str.find('\r');
    while (pos != std::string::npos) {
        str.replace(pos, 1, "");
        pos = str.find('\r', pos + 1);
    }

    pos = str.find('\n');
    while (pos != std::string::npos) {
        str.replace(pos, 1, "\n" + prefix);
        pos = str.find('\n', pos + 1);
    }

    return prefix + str;
}

inline bool caseInsensitiveCompare(const std::string &str1, const std::string &lcStr2) {
    if (str1.size() != lcStr2.size()) {
        return false;
    }

    for (size_t i = 0; i < str1.size(); ++i) {
        if (std::tolower(str1.at(i)) != lcStr2.at(i)) {
            return false;
        }
    }

    return true;
}

// Allocation-free overload: compares a substring [data, data+len) against a
// lowercase literal without materializing a temporary std::string. Used on the
// per-response header-parse hot path.
inline bool caseInsensitiveCompare(const char *data, size_t len, const std::string &lcStr2) {
    if (len != lcStr2.size()) {
        return false;
    }

    for (size_t i = 0; i < len; ++i) {
        if (std::tolower(static_cast<unsigned char>(data[i])) != lcStr2[i]) {
            return false;
        }
    }

    return true;
}

inline void toLower(std::string &s) {
    for (char &c: s) {
        c = std::tolower(c);
    }
}

#endif //HLPT_STRUTILS_H
