cmake_minimum_required(VERSION 3.22.1)

project("emux_recompiler")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_library(log-lib log)

# 1. Lightweight ABI/JNI Shim + On-the-fly Mono JIT Translator
add_library(
    emux_shim
    SHARED
    shim/emux_shim.cpp
    recompiler/elf32_parser.cpp
    recompiler/arm32_decoder.cpp
    recompiler/a64_emitter.cpp
)

target_include_directories(
    emux_shim
    PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/recompiler
)

target_link_libraries(
    emux_shim
    ${log-lib}
    dl
    android
    OpenSLES
)

target_link_options(
    emux_shim
    PRIVATE
    "-Wl,-z,max-page-size=16384"
)

# 2. Static AOT Recompiler Engine (ARM32/Thumb ELF32 -> AArch64 ELF64)
add_library(
    emux_recompiler
    SHARED
    recompiler/elf32_parser.cpp
    recompiler/arm32_decoder.cpp
    recompiler/a64_emitter.cpp
    recompiler/elf64_writer.cpp
    recompiler/recompiler_jni.cpp
)

target_include_directories(
    emux_recompiler
    PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/recompiler
)

target_link_libraries(
    emux_recompiler
    ${log-lib}
)

target_link_options(
    emux_recompiler
    PRIVATE
    "-Wl,-z,max-page-size=16384"
)
