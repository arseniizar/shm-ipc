cmake_minimum_required(VERSION 3.20)
project(shm_ipc LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(SHM_IPC_ENABLE_ASAN "Enable AddressSanitizer and UndefinedBehaviorSanitizer" ON)
option(SHM_IPC_ENABLE_TSAN "Enable ThreadSanitizer" OFF)

if(SHM_IPC_ENABLE_ASAN AND SHM_IPC_ENABLE_TSAN)
    message(FATAL_ERROR "ASan and TSan cannot be enabled in the same build")
endif()

find_package(Threads REQUIRED)

add_library(shm_ipc STATIC
    src/shm_region.cpp
)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(shm_ipc PRIVATE src/platform_linux.cpp)
elseif(APPLE)
    target_sources(shm_ipc PRIVATE src/platform_macos.cpp)
else()
    message(FATAL_ERROR "Unsupported platform: shm-ipc targets Linux and macOS (POSIX)")
endif()

target_include_directories(shm_ipc PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(shm_ipc PUBLIC cxx_std_20)
target_link_libraries(shm_ipc PUBLIC Threads::Threads)

if(UNIX AND NOT APPLE)
    target_compile_definitions(shm_ipc PUBLIC _GNU_SOURCE)
    find_library(RT_LIBRARY rt)
    if(RT_LIBRARY)
        target_link_libraries(shm_ipc PUBLIC ${RT_LIBRARY})
    endif()
endif()

target_compile_options(shm_ipc PRIVATE
    -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Wnull-dereference
)

if(SHM_IPC_ENABLE_ASAN)
    target_compile_options(shm_ipc PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(shm_ipc PUBLIC -fsanitize=address,undefined)
elseif(SHM_IPC_ENABLE_TSAN)
    target_compile_options(shm_ipc PUBLIC -fsanitize=thread -fno-omit-frame-pointer)
    target_link_options(shm_ipc PUBLIC -fsanitize=thread)
endif()

enable_testing()

function(shm_ipc_apply_warnings target_name)
    target_compile_options(${target_name} PRIVATE
        -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Wnull-dereference
    )
endfunction()

function(shm_ipc_add_test name)
    set(target_name "test_${name}")
    add_executable(${target_name} "tests/test_${name}.cpp")
    target_link_libraries(${target_name} PRIVATE shm_ipc)
    shm_ipc_apply_warnings(${target_name})
    add_test(NAME ${name} COMMAND ${target_name})
endfunction()

shm_ipc_add_test(shm_region)
shm_ipc_add_test(bus_channel)

add_executable(monitor_tui tools/monitor_tui.cpp)
target_link_libraries(monitor_tui PRIVATE shm_ipc)
shm_ipc_apply_warnings(monitor_tui)

add_executable(demo_bus tools/demo_bus.cpp)
target_link_libraries(demo_bus PRIVATE shm_ipc)
shm_ipc_apply_warnings(demo_bus)

add_executable(bench_ipc bench/bench_ipc.cpp)
target_link_libraries(bench_ipc PRIVATE shm_ipc)
shm_ipc_apply_warnings(bench_ipc)

add_executable(example_minimal_spsc examples/minimal_spsc.cpp)
target_link_libraries(example_minimal_spsc PRIVATE shm_ipc)
shm_ipc_apply_warnings(example_minimal_spsc)

add_executable(example_order_book_feed examples/order_book_feed.cpp)
target_link_libraries(example_order_book_feed PRIVATE shm_ipc)
shm_ipc_apply_warnings(example_order_book_feed)



