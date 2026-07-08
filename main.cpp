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

#include <iostream>
#include <thread>
#include <execinfo.h>
#include <cstdlib>
#include <vector>
#include <sys/resource.h>
#include "Tester.h"
#include "TasksManager.h"
#include "Defer.h"
#include "cpuutil.h"
#include "zstr.hpp"

std::string format_duration(std::chrono::nanoseconds d) {
    auto parts = std::chrono::hh_mm_ss(d);
    std::ostringstream oss;
    oss << std::setfill('0') << std::setw(2) << parts.hours().count() << ":"
        << std::setfill('0') << std::setw(2) << parts.minutes().count() << ":"
        << std::setfill('0') << std::setw(2) << parts.seconds().count() << "."
        << std::setfill('0') << std::setw(9) << parts.subseconds().count();

    return oss.str();
}

void printStackTrace() {
    const int max_frames = 64;
    void *frame_ptrs[max_frames];
    int num_frames = backtrace(frame_ptrs, max_frames);
    char **symbols = backtrace_symbols(frame_ptrs, num_frames);

    if (symbols == nullptr) {
        std::cerr << "Failed to obtain backtrace symbols." << std::endl;
        return;
    }

    for (int i = 0; i < num_frames; ++i) {
        std::cerr << symbols[i] << std::endl;
    }

    // Free the memory allocated by backtrace_symbols
    free(symbols);
}

const int TIME_BEFORE_START = 5'000'000; //microseconds
const int MAX_TEST_DURATION = 60'000'000; //microseconds

void raise_nofile() {
    rlimit limit{};
    if (getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_cur < limit.rlim_max) {
        limit.rlim_cur = limit.rlim_max;
        setrlimit(RLIMIT_NOFILE, &limit);
    }
}

int main(int argc, char *argv[]) {
    if (argc < 5) {
        std::cerr << "Usage: " << argv[0] << " <host> <port> <tasks.json> <result.json>" << std::endl;
        return EXIT_FAILURE;
    }

    try {
        raise_nofile();

        TasksManager tasksManager;
        auto started = std::chrono::high_resolution_clock::now();
        std::cout << "Loading tasks..." << std::endl;
        tasksManager.LoadFromJson(argv[3]);
        std::cout << "Done in " << format_duration(std::chrono::high_resolution_clock::now() - started) << std::endl;

        const auto workerCount = assignedCpuCount();
        auto pipelineDepth = size_t(64);
        if (const auto envPipeline = std::getenv("HLPT_PIPELINE")) {
            pipelineDepth = std::strtoull(envPipeline, nullptr, 10);
            if (pipelineDepth == 0)
                pipelineDepth = 1;
        }

        std::string addr = argv[1];
        Tester tester(addr, std::atoi(argv[2]), tasksManager, pipelineDepth);

        const auto spentForInit = (std::chrono::high_resolution_clock::now() - started).count() / 1000; //microseconds
        if (spentForInit < TIME_BEFORE_START) {
            std::cout << "Spent for init: " << double(spentForInit) / 1'000'000 << "s, sleep for "
                      << double(TIME_BEFORE_START - spentForInit) / 1'000'000 << "s" << std::endl;
            usleep(TIME_BEFORE_START - spentForInit);
        }

        started = std::chrono::high_resolution_clock::now();

        std::thread([&tasksManager]() {
            usleep(MAX_TEST_DURATION);
            tasksManager.CancelByTimeOut();
        }).detach();

        std::thread connector([&tester, &tasksManager] {
//        std::cout << "Making connections..." << std::endl;
            for (int i = 0; i < 10'000; ++i) {
                if (tasksManager.AllDone())
                    break;
                tester.Connect();
            }
//        std::cout << "Done in " << format_duration(std::chrono::high_resolution_clock::now() - started) << std::endl;
        });

        started = std::chrono::high_resolution_clock::now();
        std::cout << "Testing..." << std::endl;
        std::cout << "Workers: " << workerCount << std::endl;
        std::cout << "Pipeline depth: " << pipelineDepth << std::endl;
        std::vector<std::thread> threads;
        threads.reserve(workerCount);
        for (unsigned i = 0; i < workerCount; ++i) {
            threads.emplace_back([&tester]() {
                tester.Run();
            });
        }

        for (auto &thread: threads) {
            thread.join();
        }
        connector.join();

        auto finished = std::chrono::high_resolution_clock::now();
        auto testDuration = std::chrono::duration_cast<std::chrono::nanoseconds>(finished - started).count();

        std::cout << "Done in " << format_duration(std::chrono::high_resolution_clock::now() - started) << std::endl;

        std::cout << "Checking..." << std::endl;
        int64_t total = 0;
        int64_t invalid = 0;

        zstr::ofstream resFile(argv[4]);
        if (!resFile.is_open())
            throw std::runtime_error(std::string("Cannot open file: ") + strerror(errno));

        json summary;
        summary["_summary_"] = true;
        summary["connections"] = tester.totalConnections.load();
        summary["connections_duration"] = tester.connectionsDuration.load();
        summary["test_duration"] = testDuration;
        resFile << summary << "\n";

        auto checked = 0;
        for (const auto task: tasksManager.Tasks()) {
            auto isValid = task->Check();
            if (!isValid)
                ++invalid;

            json taskRes;
            taskRes["id"] = task->Id();
            taskRes["method"] = HttpMethodsToString.at(task->Method());
            taskRes["location"] = task->Location();
            taskRes["started"] = task->Started().time_since_epoch().count();
            taskRes["duration"] = task->Duration();
            taskRes["ok"] = isValid;
            if (!task->Error().empty())
                taskRes["error"] = task->Error();

            resFile << taskRes << "\n";

//        std::cout << task->Id() << ":\t" << task->Duration() << (task->Check() ? "\tOk" : "\tError: " + task->Error())
//                  << std::endl;

            if (++checked % 100'000 == 0)
                std::cout << "\t\t..." << checked << std::endl;
            total += task->Duration();
        }
        std::cout << "Done in " << format_duration(std::chrono::high_resolution_clock::now() - started) << std::endl;

        std::cout << "Tasks:\t" << tasksManager.Tasks().size() << " (invalid: " << invalid << ")" << std::endl;
        std::cout << "Test duration: " << testDuration << std::endl;
        std::cout << "Connections: " << tester.totalConnections << " (duration: " << tester.connectionsDuration << ")"
                  << std::endl;

//        std::cout << "TPR:\t" << total / tasksManager.Tasks().size() << "\n";
//        std::cout << "Test duration: " << testDuration
//                  << "\nMeasured: " << total
//                  << "\nConnections: " << tester.connectionsDuration << " (" << tester.totalConnections << ")"
//                  << "\nLost: " << testDuration - total - tester.connectionsDuration << " ("
//                  << double(testDuration - total - tester.connectionsDuration) / double(testDuration) * 100
//                  << "%)"
//                  << "\n";
    } catch (const std::exception &e) {
        std::cerr << "Caught exception: " << e.what() << std::endl;
        std::cerr << "Stack trace:" << std::endl;
        printStackTrace();
        return 139;
    }

    return 0;
}
