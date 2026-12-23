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

add_library(shm_ipc INTERFACE)
target_include_directories(shm_ipc INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(shm_ipc INTERFACE cxx_std_20)

if(UNIX AND NOT APPLE)
    target_compile_definitions(shm_ipc INTERFACE _GNU_SOURCE)
    find_library(RT_LIBRARY rt)
    if(RT_LIBRARY)
        target_link_libraries(shm_ipc INTERFACE ${RT_LIBRARY})
    endif()
endif()

enable_testing()

function(shm_ipc_apply_flags target_name)
    target_link_libraries(${target_name} PRIVATE shm_ipc Threads::Threads)
    target_compile_options(${target_name} PRIVATE
        -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Wnull-dereference
    )
    if(SHM_IPC_ENABLE_ASAN)
        target_compile_options(${target_name} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(${target_name} PRIVATE -fsanitize=address,undefined)
    elseif(SHM_IPC_ENABLE_TSAN)
        target_compile_options(${target_name} PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
        target_link_options(${target_name} PRIVATE -fsanitize=thread)
    endif()
endfunction()

function(shm_ipc_add_test name)
    set(target_name "test_${name}")
    add_executable(${target_name} "tests/test_${name}.cpp")
    shm_ipc_apply_flags(${target_name})
    add_test(NAME ${name} COMMAND ${target_name})
endfunction()

shm_ipc_add_test(shm_region)