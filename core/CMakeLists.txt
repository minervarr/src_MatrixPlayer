# ---------------------------------------------------------------------------
# matrix_core — portable static lib: library scan/DB/EQ/decode. Zero OS
# headers except the guarded #ifdef _WIN32 MMCSS block in decoder.cpp and the
# per-platform FolderWatcher backend under src/os/ (windows_folder_watch.cpp
# on Windows, linux_folder_watch.cpp elsewhere — see core/include/core/library.h).
# ---------------------------------------------------------------------------

add_library(matrix_core STATIC
    src/library.cpp
    src/variants.cpp
    src/facets.cpp
    src/credits.cpp
    src/db.cpp
    src/db_stats.cpp
    src/stats.cpp
    src/streamer_db.cpp
    src/eq_manager.cpp
    src/eq_profiles.cpp
    src/decoder.cpp
    $<IF:$<PLATFORM_ID:Windows>,src/os/windows_folder_watch.cpp,src/os/linux_folder_watch.cpp>
)

target_include_directories(matrix_core PUBLIC
    include
    ${CMAKE_CURRENT_SOURCE_DIR}/../third_party
    ${SOXR_SOURCE_DIR}/src)

# arc_fs is PUBLIC because core/include/core/streamer_db.h's search-path helper
# is arc::fs::ancestorsUpTo() — the header names it, so a consumer needs it too.
target_link_libraries(matrix_core PUBLIC ae_core sqlite3 arc_fs)

# Decode goes through audio_engine's backends (see src/decoder.cpp). Each is
# optional at the engine's end — libFLAC is a submodule and libmpg123 is a
# download — so link and advertise only what this build actually produced,
# and let decoder.cpp compile the matching branches out.
foreach(_codec flac mp3 dsd nava)
    string(TOUPPER ${_codec} _CODEC)
    if(TARGET ae_${_codec})
        target_link_libraries(matrix_core PRIVATE ae_${_codec})
        target_compile_definitions(matrix_core PRIVATE MATRIX_HAVE_${_CODEC}=1)
    elseif(NOT _codec STREQUAL "nava")   # nava is opt-in (AE_NAVA_DIR), so no warning
        message(WARNING "ae_${_codec} not built — matrix_player will not decode ${_CODEC}.")
    endif()
endforeach()

if(MSVC)
    target_compile_options(matrix_core PRIVATE /W3)
else()
    target_compile_options(matrix_core PRIVATE -Wall)
endif()

if(WIN32)
    target_compile_definitions(matrix_core PRIVATE NOMINMAX UNICODE _UNICODE)
    target_link_libraries(matrix_core PRIVATE avrt)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(matrix_core PRIVATE Threads::Threads)
endif()

# (The assert-based tests and matrix_fixture_gen live in test-matrix-player.)
