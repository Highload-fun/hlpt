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

#include <fstream>
#include <cstring>
#include "TasksManager.h"
#include "cpuutil.h"
#include <nlohmann/json.hpp>
#include <thread>

using json = nlohmann::json;

TasksManager::~TasksManager() {
    for (auto task: tasks)
        delete task;
}

Task *TasksManager::NextTask() {
    std::lock_guard lock(tasksStackMtx);

    if (tasksStack.empty())
        return nullptr;

    auto task = tasksStack.top();
    tasksStack.pop();
    readyTasks.fetch_sub(1, std::memory_order_relaxed);

    return task;
}

void TasksManager::LoadFromJson(const std::string &filename) {
    std::ifstream inputFile(filename);
    if (!inputFile.is_open())
        throw std::runtime_error(std::string("Cannot open file: ") + strerror(errno));

    std::mutex fileMtx, tasksMtx, taskAffectsMtx;
    std::vector<std::thread> threads(assignedCpuCount());
    for (auto &thread: threads) {
        thread = std::thread([&]() {
            while (true) {
                std::string line;

                fileMtx.lock();
                if (!inputFile.good()) {
                    fileMtx.unlock();
                    break;
                }

                std::getline(inputFile, line);
                fileMtx.unlock();

                if (line.empty())
                    break;

                json data = json::parse(line);
                if (!data.is_object())
                    throw std::runtime_error("Invalid task description: " + to_string(data));

                auto httpMethodIt = HttpMethodsFromString.find(data["method"].get<std::string>());
                if (httpMethodIt == HttpMethodsFromString.end())
                    throw std::runtime_error("Invalid http method " + data["method"].get<std::string>());

                std::unordered_map<std::string, std::string> headers;
                auto jsonHeaders = data["headers"];
                if (jsonHeaders.is_object()) {
                    for (const auto &header: jsonHeaders.items()) {
                        headers[header.key()] = header.value();
                    }
                }

                Task::Checks checks;
                auto jsonChecks = data["checks"];
                if (jsonChecks.is_object()) {
                    auto jsonCode = jsonChecks["code"];
                    if (jsonCode.is_number())
                        checks.statusCode = jsonCode.get<uint16_t>();
                    else if (!jsonCode.is_null())
                        throw std::runtime_error("checks.code must be number");

                    auto jsonCheckHeaders = jsonChecks["headers"];
                    if (jsonCheckHeaders.is_object()) {
                        for (const auto &header: jsonCheckHeaders.items()) {
                            checks.headers[header.key()] = header.value();
                        }
                    }

                    auto jsonBody = jsonChecks["jsonBody"];
                    if (!jsonBody.is_null())
                        checks.jsonBody = jsonBody;

                    auto jsonTextBody = jsonChecks["textBody"];
                    if (!jsonTextBody.is_null())
                        checks.textBody = jsonTextBody.get<std::string>();
                }

                auto task = new Task(data["id"].get<uint32_t>(), data["dependsOn"].size(), httpMethodIt->second,
                                     data["location"].get<std::string>(), data["path"].get<std::string>(),
                                     data.contains("query") ? data["query"].get<std::string>() : "",
                                     "127.0.0.1:8080", headers,
                                     data.contains("body") ? data["body"].get<std::string>() : "",
                                     checks
                );

                tasksMtx.lock();
                tasks.emplace_back(task);
                tasksMtx.unlock();

                for (const auto &jsonId: data["dependsOn"]) {
                    taskAffectsMtx.lock();
                    taskAffects[jsonId.get<uint32_t>()].emplace_back(task);
                    taskAffectsMtx.unlock();
                }
            }
        });
    }

    for (auto &thread: threads)
        thread.join();

    restTasks = tasks.size();
    readyTasks = 0;

    for (auto i = tasks.size(); i > 0; --i) {
        if (!tasks[i - 1]->HasDependency()) {
            tasksStack.emplace(tasks[i - 1]);
            readyTasks.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void TasksManager::FinishTask(Task *task) {
//    std::cerr << "Finish task " << task->Id() << "\n";
    task->Finish();
    restTasks.fetch_sub(1);
    const auto affectedTasksIt = taskAffects.find(task->Id());
    if (affectedTasksIt != taskAffects.end())
        for (const auto dTask: affectedTasksIt->second) {
            if (dTask->FinishDependency()) {
                tasksStackMtx.lock();
                tasksStack.emplace(dTask);
                readyTasks.fetch_add(1, std::memory_order_relaxed);
                tasksStackMtx.unlock();
            }
        }
}
