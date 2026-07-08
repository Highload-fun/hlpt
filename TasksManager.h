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

#ifndef HLPT_TASKSMANAGER_H
#define HLPT_TASKSMANAGER_H

#include <vector>
#include <atomic>
#include <stack>
#include "Task.h"

class TasksManager {
public:
    virtual ~TasksManager();

    void LoadFromJson(const std::string &filename);

    Task *NextTask();

    inline const std::vector<Task *> &Tasks() { return tasks; }

    void FinishTask(Task *task);

    void CancelByTimeOut() { timeOut.store(true, std::memory_order_relaxed); }

    inline bool AllDone() { return timeOut.load(std::memory_order_relaxed) || restTasks.load() == 0; };

    inline bool HasTasksInStack() { return readyTasks.load(std::memory_order_relaxed) > 0; };

private:
    std::vector<Task *> tasks;
    std::stack<Task *> tasksStack;
    std::mutex tasksStackMtx;
    std::unordered_map<uint32_t, std::vector<Task *>> taskAffects;
    std::atomic_uint32_t restTasks{};
    std::atomic_uint32_t readyTasks{};
    std::atomic_bool timeOut = false;
};

#endif //HLPT_TASKSMANAGER_H
