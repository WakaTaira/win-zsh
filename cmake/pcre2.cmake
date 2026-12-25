# PCRE2 を用意し、静的ライブラリ pcre2-8 を作る。用意できなければ WINZSH_HAVE_PCRE2 を偽にし、zsh/pcre だけを外す
#
# 公式リリースの書庫を upstream/ に置く。無ければ取得する。ネットワークに接続できない環境では、
# 同じ書庫を upstream/ に手で置くか、-DWINZSH_PCRE=OFF を指定する。
option(WINZSH_PCRE "PCRE2 を組み込み、zsh/pcre モジュールを有効にする" ON)

# 版を上げるときは、書庫の NON-AUTOTOOLS-BUILD.md にあるソースの一覧と PCRE2_SOURCES を見比べる
set(PCRE2_VERSION 10.50)
set(PCRE2_SHA256 7fab184d17d8f24f52deb4eb3782af7484541913cbc75295c5d292b1cf9e1a1d)
set(PCRE2_ARCHIVE "${CMAKE_SOURCE_DIR}/upstream/pcre2-${PCRE2_VERSION}.tar.bz2")
set(PCRE2_URL "https://github.com/PCRE2Project/pcre2/releases/download/pcre2-${PCRE2_VERSION}/pcre2-${PCRE2_VERSION}.tar.bz2")
# 取得全体の上限 (秒)。INACTIVITY_TIMEOUT は、接続が確立するまでの間は働かない
set(PCRE2_DOWNLOAD_TIMEOUT 60)
set(PCRE2_WORK_DIR "${CMAKE_BINARY_DIR}/pcre2")
set(PCRE2_SOURCE_DIR "${PCRE2_WORK_DIR}/pcre2-${PCRE2_VERSION}")
set(PCRE2_INCLUDE_DIR "${PCRE2_WORK_DIR}/include")
set(PCRE2_LICENSE "${CMAKE_BINARY_DIR}/licenses/LICENSE-pcre2")

set(PCRE2_SOURCES
    auto_possess chkdint compile compile_cgroup compile_class config context convert dfa_match error extuni
    find_bracket jit_compile maketables match match_data match_next newline ord2utf pattern_info script_run
    serialize string_utils study substitute substring tables ucd valid_utf xclass)

# ファイルのハッシュが一致すれば out を真にする
function(pcre2_check_hash file out)
    file(SHA256 "${file}" actual)
    if(actual STREQUAL PCRE2_SHA256)
        set(${out} TRUE PARENT_SCOPE)
    else()
        message(STATUS "SHA256 が一致しない: ${file} (${actual})")
        set(${out} FALSE PARENT_SCOPE)
    endif()
endfunction()

# 書庫を取得する。別名で受け取り、ハッシュが一致したものだけを upstream/ に置く
function(pcre2_download)
    message(STATUS "PCRE2 を取得する (最長 ${PCRE2_DOWNLOAD_TIMEOUT} 秒): ${PCRE2_URL}")
    set(part "${PCRE2_WORK_DIR}/download.part")
    file(DOWNLOAD "${PCRE2_URL}" "${part}" STATUS status
         TIMEOUT ${PCRE2_DOWNLOAD_TIMEOUT} INACTIVITY_TIMEOUT 20 TLS_VERIFY ON)
    list(GET status 0 code)
    if(NOT code EQUAL 0)
        message(STATUS "取得に失敗した: ${status}")
    else()
        pcre2_check_hash("${part}" valid)
        if(valid)
            file(RENAME "${part}" "${PCRE2_ARCHIVE}")
        endif()
    endif()
    file(REMOVE "${part}")
endfunction()

# 正しい書庫が upstream/ にあれば out を真にする。無ければ取得する。用意できないときは、直し方を警告する
function(pcre2_prepare_archive out)
    set(valid FALSE)
    set(advice "組み込むには ${PCRE2_URL} を ${PCRE2_ARCHIVE} に置くこと")
    if(NOT EXISTS "${PCRE2_ARCHIVE}")
        pcre2_download()
    endif()
    if(EXISTS "${PCRE2_ARCHIVE}")
        pcre2_check_hash("${PCRE2_ARCHIVE}" valid)
        set(advice "壊れた書庫 ${PCRE2_ARCHIVE} を削除して構成をやり直すか、${PCRE2_URL} で置き換えること")
    endif()
    if(NOT valid)
        message(WARNING "PCRE2 を用意できないため、zsh/pcre を外してビルドする。${advice}")
    endif()
    set(${out} ${valid} PARENT_SCOPE)
endfunction()

function(pcre2_extract)
    if(EXISTS "${PCRE2_SOURCE_DIR}")
        return()
    endif()
    file(REMOVE_RECURSE "${PCRE2_WORK_DIR}/extract")
    file(ARCHIVE_EXTRACT INPUT "${PCRE2_ARCHIVE}" DESTINATION "${PCRE2_WORK_DIR}/extract"
         PATTERNS "*/src/*" "*/LICENCE.md")
    file(RENAME "${PCRE2_WORK_DIR}/extract/pcre2-${PCRE2_VERSION}" "${PCRE2_SOURCE_DIR}")
endfunction()

# JIT は使わない。効くのは pcre_study の後の pcre_match だけで、長い文字列では JIT 用スタックの上限により失敗する
function(pcre2_add_library)
    set(src "${PCRE2_SOURCE_DIR}/src")
    # pcre2.h だけを別のフォルダへ置き、PCRE2 の config.h が zsh のものを隠さないようにする
    configure_file("${src}/pcre2.h.generic" "${PCRE2_INCLUDE_DIR}/pcre2.h" COPYONLY)
    configure_file("${src}/config.h.generic" "${src}/config.h" COPYONLY)
    configure_file("${src}/pcre2_chartables.c.dist" "${src}/pcre2_chartables.c" COPYONLY)
    list(TRANSFORM PCRE2_SOURCES REPLACE "(.+)" "${src}/pcre2_\\1.c")
    add_library(pcre2-8 STATIC ${PCRE2_SOURCES} "${src}/pcre2_chartables.c")
    target_include_directories(pcre2-8 PRIVATE "${src}" PUBLIC "${PCRE2_INCLUDE_DIR}")
    target_compile_definitions(pcre2-8 PUBLIC PCRE2_STATIC
        PRIVATE HAVE_CONFIG_H=1 PCRE2_CODE_UNIT_WIDTH=8 SUPPORT_PCRE2_8=1 SUPPORT_UNICODE=1)
    target_compile_options(pcre2-8 PRIVATE -O2)
endfunction()

set(WINZSH_HAVE_PCRE2 FALSE)
if(WINZSH_PCRE)
    pcre2_prepare_archive(WINZSH_HAVE_PCRE2)
endif()

if(WINZSH_HAVE_PCRE2)
    pcre2_extract()
    pcre2_add_library()
    configure_file("${PCRE2_SOURCE_DIR}/LICENCE.md" "${PCRE2_LICENSE}" COPYONLY)
else()
    file(REMOVE "${PCRE2_LICENSE}")
endif()
