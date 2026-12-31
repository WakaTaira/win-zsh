cmake_minimum_required(VERSION 3.20)
project(win_zsh C)

set(CMAKE_C_STANDARD 11)
# 2GB を超えるファイルのため off_t を 64bit にする (本体と shim で必ず揃える)
add_compile_definitions(_FILE_OFFSET_BITS=64)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# 別の版を試すときは -DZSH_UPSTREAM_DIR=... で差し替える (scripts/sync_upstream.py try が使う)
set(ZSH_UPSTREAM_DIR "${CMAKE_SOURCE_DIR}/upstream/zsh" CACHE PATH "パッチ適用済みの本家 zsh ソース")
set(WIN32_INCLUDE_DIR "${CMAKE_SOURCE_DIR}/win32/include")
# win-zsh 専用のモジュール (構成は本家と同じ Src/<分類>/*.mdd)
set(WIN32_MODULE_DIR "${CMAKE_SOURCE_DIR}/win32/modules")
set(GEN_DIR "${CMAKE_BINARY_DIR}/generated")
set(SHARE_DIR "${CMAKE_BINARY_DIR}/share/zsh")

find_package(Python3 REQUIRED COMPONENTS Interpreter)

include(cmake/windres.cmake)
include(cmake/pcre2.cmake)
set(GEN_EXCLUDES)
if(NOT WINZSH_HAVE_PCRE2)
    list(APPEND GEN_EXCLUDES --exclude zsh/pcre)
endif()

# CMake 構成時に zsh の自動生成コード一式を作成する
execute_process(
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/gen_zsh_code.py"
            --zsh-root "${ZSH_UPSTREAM_DIR}"
            --win32-inc "${WIN32_INCLUDE_DIR}"
            --extra-root "${WIN32_MODULE_DIR}"
            --out-dir "${GEN_DIR}"
            --share-dir "${SHARE_DIR}"
            --cc "${CMAKE_C_COMPILER}"
            ${GEN_EXCLUDES}
    RESULT_VARIABLE GEN_RC
)
if(NOT GEN_RC EQUAL 0)
    message(FATAL_ERROR "gen_zsh_code.py failed with code ${GEN_RC}")
endif()

include("${GEN_DIR}/generated_sources.cmake")

# Win32 / NT POSIX 互換層 (shim) ライブラリ
file(GLOB WINZSH_SHIM_SOURCES "${CMAKE_SOURCE_DIR}/win32/src/*.c")
add_library(winzsh_shim STATIC ${WINZSH_SHIM_SOURCES})
target_include_directories(winzsh_shim PRIVATE "${WIN32_INCLUDE_DIR}")
target_compile_options(winzsh_shim PRIVATE -O2 -funsigned-char -Wall -Wextra -Wno-unused-parameter)

# 本家 zsh 本体 (静的モジュール一式統合)
set(WINZSH_RES_DIR "${CMAKE_SOURCE_DIR}/win32/res")
add_executable(zsh ${ZSH_GENERATED_SOURCES} "${ZSH_UPSTREAM_DIR}/Src/zsh.rc" "${WINZSH_RES_DIR}/manifest.rc")
set_source_files_properties("${WINZSH_RES_DIR}/manifest.rc" PROPERTIES
    OBJECT_DEPENDS "${WINZSH_RES_DIR}/zsh.manifest")

target_include_directories(zsh BEFORE PRIVATE
    "${WIN32_INCLUDE_DIR}"
    "${GEN_DIR}"
    "${GEN_DIR}/Src"
    "${GEN_DIR}/Src/Builtins"
    "${GEN_DIR}/Src/Modules"
    "${GEN_DIR}/Src/Zle"
    "${GEN_DIR}/Src/Win"
    "${ZSH_UPSTREAM_DIR}/Src"
    "${ZSH_UPSTREAM_DIR}/Src/Builtins"
    "${ZSH_UPSTREAM_DIR}/Src/Modules"
    "${ZSH_UPSTREAM_DIR}/Src/Zle"
    "${WIN32_MODULE_DIR}/Src/Win"
)

target_compile_definitions(zsh PRIVATE
    HAVE_CONFIG_H=1
)

target_compile_options(zsh PRIVATE
    -O2
    -funsigned-char
    -include "${WIN32_INCLUDE_DIR}/winzsh_compat.h"
    -Wno-unused-parameter
    -Wno-sign-compare
    -Wno-implicit-fallthrough
    -fno-strict-aliasing
)

target_link_options(zsh PRIVATE
    # 主スタックの全域コミットは起動時に自分で行う (shim_stack.c)
    -Xlinker --stack=8388608,65536
)

target_link_libraries(zsh PRIVATE
    winzsh_shim
    ws2_32
    advapi32
    # user32 はリンクしない (理由は shim_clipboard_helper.c)
    ntdll
)

if(WINZSH_HAVE_PCRE2)
    target_compile_definitions(zsh PRIVATE HAVE_PCRE2_H=1 HAVE_PCRE2_COMPILE_8=1)
    target_link_libraries(zsh PRIVATE pcre2-8)
endif()

# ConPTY 対話統合テスト実行バイナリ
add_executable(test_conpty_interactive "${CMAKE_SOURCE_DIR}/tests/test_conpty_interactive.c")
target_compile_options(test_conpty_interactive PRIVATE -O2 -municode)
target_link_options(test_conpty_interactive PRIVATE -municode)
target_link_libraries(test_conpty_interactive PRIVATE kernel32)

# Ctrl-C の検査で動かす、後始末をするプログラム
add_executable(test_cleanup_on_interrupt "${CMAKE_SOURCE_DIR}/tests/test_cleanup_on_interrupt.c")
target_compile_options(test_cleanup_on_interrupt PRIVATE -O2)

# ztst.zsh 用の MSYS2 非依存ネイティブ diff / chmod / grep / sed / ln / rm ヘルパー
add_executable(diff "${CMAKE_SOURCE_DIR}/tests/ztst_diff.c")
set_target_properties(diff PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/ztst_helpers")
target_compile_options(diff PRIVATE -O2)

add_executable(chmod "${CMAKE_SOURCE_DIR}/tests/ztst_chmod.c")
set_target_properties(chmod PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/ztst_helpers")
target_compile_options(chmod PRIVATE -O2 -municode)
target_link_options(chmod PRIVATE -municode)

add_executable(grep "${CMAKE_SOURCE_DIR}/tests/ztst_grep.c")
set_target_properties(grep PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/ztst_helpers")
target_include_directories(grep PRIVATE "${WIN32_INCLUDE_DIR}")
target_compile_options(grep PRIVATE -O2)
target_link_libraries(grep PRIVATE winzsh_shim ws2_32 advapi32 ntdll)

add_executable(sed "${CMAKE_SOURCE_DIR}/tests/ztst_sed.c")
set_target_properties(sed PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/ztst_helpers")
target_include_directories(sed PRIVATE "${WIN32_INCLUDE_DIR}")
target_compile_options(sed PRIVATE -O2)
target_link_libraries(sed PRIVATE winzsh_shim ws2_32 advapi32 ntdll)

foreach(helper diff chmod grep sed)
    target_sources(${helper} PRIVATE "${CMAKE_SOURCE_DIR}/tests/ztst_noglob.c")
endforeach()

foreach(helper ln rm)
    add_executable(${helper} "${CMAKE_SOURCE_DIR}/tests/ztst_${helper}.c" "${CMAKE_SOURCE_DIR}/tests/ztst_noglob.c")
    set_target_properties(${helper} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/ztst_helpers")
    target_include_directories(${helper} PRIVATE "${WIN32_INCLUDE_DIR}")
    target_link_libraries(${helper} PRIVATE winzsh_shim ws2_32 advapi32 ntdll)
endforeach()
