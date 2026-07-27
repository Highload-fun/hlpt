cmake_minimum_required(VERSION 3.16)
project(hlpt)

set(CMAKE_CXX_STANDARD 20)

add_subdirectory(third_party/zstr)

add_executable(hlpt main.cpp
        Tester.cpp
        Tester.h
        Connection.cpp
        Connection.h
        Task.h
        TasksManager.cpp
        TasksManager.h
        Defer.h
        HttpResponse.h
        strutils.h
        cpuutil.h
)

if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test/testserver.cpp)
    add_executable(hlpt_testserver test/testserver.cpp)
endif ()

target_link_options(hlpt PRIVATE "-rdynamic")
target_link_libraries(hlpt PRIVATE /usr/lib/x86_64-linux-gnu/libz.a)
target_include_directories(hlpt PRIVATE ${ZSTR_INCLUDE_DIRS})
