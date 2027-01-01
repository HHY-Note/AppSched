cmake_minimum_required(VERSION 3.18)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
    message(FATAL_ERROR "请在项目根目录使用 cmake -S . -B build 进行构建")
endif()
project(AppSched LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/lib")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/lib")
set(CMAKE_BUILD_RPATH_USE_ORIGIN ON)

include(cmake/yaml-cpp.cmake)
include(cmake/mysqlclient.cmake)

# 负载机只需数据库客户端、YAML 解析库和线程库。
find_package(Threads REQUIRED)
add_executable(mysql_workload
    mysql_workload/runner/main.cpp
    mysql_workload/runner/runner.cpp
    mysql_workload/mysql_client.cpp
    mysql_workload/oltp/oltp.cpp
    mysql_workload/olap/olap.cpp)
target_include_directories(mysql_workload PRIVATE ${PROJECT_SOURCE_DIR} mysql_workload)
target_link_libraries(mysql_workload PRIVATE mysqlclient yaml-cpp::yaml-cpp Threads::Threads)
target_link_options(mysql_workload PRIVATE
    "-Wl,--export-dynamic-symbol=work_*" "-Wl,--export-dynamic-symbol=request_*")

option(APPSCHED_BUILD_CLASSIFIER "构建服务端线程分类器" ON)
option(APPSCHED_BUILD_COLLECTORS "构建客户端和服务端采集器" ${APPSCHED_BUILD_CLASSIFIER})
option(APPSCHED_BUILD_SCHEDULER "构建双类 sched_ext 调度器" ${APPSCHED_BUILD_CLASSIFIER})
if(NOT APPSCHED_BUILD_CLASSIFIER AND NOT APPSCHED_BUILD_COLLECTORS AND NOT APPSCHED_BUILD_SCHEDULER)
    return()
endif()

include(cmake/libbpf.cmake)
find_program(CLANG clang REQUIRED)
find_program(BPFTOOL bpftool REQUIRED)
set(generated "${PROJECT_BINARY_DIR}/generated")

# 每个 BPF 对象只生成一份 Skeleton，附加参数列出依赖的项目头文件。
function(appsched_bpf name source)
    set(obj "${generated}/${name}.bpf.o")
    set(skel "${generated}/${name}.skel.h")
    add_custom_command(OUTPUT ${obj}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${generated}
        COMMAND ${CLANG} -target bpfel -D__TARGET_ARCH_x86 -O2 -g -Wall
                -I${PROJECT_SOURCE_DIR} -I${libbpf_include} -I${libbpf_source}/include/uapi
                -I/usr/include/${CMAKE_LIBRARY_ARCHITECTURE}
                -c ${PROJECT_SOURCE_DIR}/${source} -o ${obj}
        DEPENDS ${libbpf_archive} ${source} ${ARGN}
        VERBATIM)
    add_custom_command(OUTPUT ${skel}
        COMMAND ${BPFTOOL} gen skeleton ${obj} name ${name}_bpf > ${skel}
        DEPENDS ${obj}
        VERBATIM)
endfunction()

# 服务端程序和客户端采集器共用项目内的 libbpf、yaml-cpp 及生成的头文件。
function(appsched_loader name)
    add_executable(${name} ${ARGN})
    target_include_directories(${name} PRIVATE ${PROJECT_SOURCE_DIR} ${generated})
    target_link_libraries(${name} PRIVATE libbpf yaml-cpp::yaml-cpp)
endfunction()

set(context_headers common/mysql_context.bpf.h common/mysql_request.h)
set(server collector/mysql)
set(collect_headers ${server}/collect.bpf.h ${context_headers})
set(request_headers ${server}/request/request.bpf.h ${server}/request/request.h ${collect_headers})

if(APPSCHED_BUILD_CLASSIFIER)
    set(mysql_dir classifier/mysql)
    appsched_bpf(mysql ${mysql_dir}/mysql.bpf.c ${mysql_dir}/mysql.bpf.h ${mysql_dir}/mysql_classifier.h
                 ${request_headers} common/task.h common/thread_map.bpf.h)
    appsched_loader(mysql_classifier ${mysql_dir}/mysql.cpp ${mysql_dir}/mysql_init.cpp
                    ${generated}/mysql.skel.h)
    target_link_libraries(mysql_classifier PRIVATE mysqlclient)

    add_executable(classifier classifier/classifier.cpp)
    target_link_libraries(classifier PRIVATE yaml-cpp::yaml-cpp)
    add_dependencies(classifier mysql_classifier)
endif()

if(APPSCHED_BUILD_COLLECTORS)
    set(client_dir collector/mysql_workload)
    appsched_bpf(client_work ${client_dir}/work.bpf.c ${client_dir}/workload_collector.h)
    appsched_bpf(client_request ${client_dir}/request.bpf.c ${client_dir}/workload_collector.h)
    appsched_loader(workload_collector ${client_dir}/workload_collector.cpp
                    ${generated}/client_work.skel.h ${generated}/client_request.skel.h)
    target_link_libraries(workload_collector PRIVATE Threads::Threads)

    appsched_bpf(mysql_cpu ${server}/cpu/cpu.bpf.c ${request_headers} ${server}/cpu/cpu.h)
    appsched_bpf(mysql_lock ${server}/lock/lock.bpf.c ${collect_headers} ${server}/span.h)
    appsched_bpf(mysql_userspace ${server}/userspace/userspace.bpf.c ${collect_headers}
                 ${server}/span.h ${server}/userspace/userspace.h)
    appsched_bpf(mysql_io ${server}/block/io.bpf.c ${collect_headers} ${server}/block/block.h)
    appsched_bpf(mysql_block ${server}/block/block.bpf.c ${server}/block/block.h)
    appsched_bpf(mysql_offcpu ${server}/offcpu/offcpu.bpf.c ${collect_headers} ${server}/offcpu/offcpu.h)
    appsched_bpf(mysql_background ${server}/background/background.bpf.c ${server}/cpu/cpu.h)

    appsched_loader(mysql_collector ${server}/mysql_collector.cpp ${server}/request/request.cpp
                    ${server}/cpu/cpu.cpp ${server}/lock/lock.cpp ${server}/userspace/userspace.cpp
                    ${server}/block/block.cpp ${server}/offcpu/offcpu.cpp ${server}/background/background.cpp
                    ${server}/scheduler/scheduler.cpp
                    ${generated}/mysql_cpu.skel.h ${generated}/mysql_lock.skel.h
                    ${generated}/mysql_userspace.skel.h ${generated}/mysql_io.skel.h
                    ${generated}/mysql_block.skel.h ${generated}/mysql_offcpu.skel.h
                    ${generated}/mysql_background.skel.h)
    target_link_libraries(mysql_collector PRIVATE mysqlclient Threads::Threads)
endif()

if(APPSCHED_BUILD_SCHEDULER)
    set(sched_dir scheduler/bpf)
    appsched_bpf(sched_main ${sched_dir}/sched_main.bpf.c scheduler/scheduler.h scheduler/service.h
                 common/task.h common/thread_map.bpf.h ${context_headers} ${sched_dir}/scx.bpf.h
                 ${sched_dir}/sched_state.bpf.h ${sched_dir}/runtime.bpf.h
                 ${sched_dir}/class_policy.bpf.h ${sched_dir}/cpu_queue.bpf.h
                 ${sched_dir}/dispatch.bpf.h)
    appsched_loader(scheduler scheduler/scheduler.cpp scheduler/policy.cpp ${generated}/sched_main.skel.h)
endif()
