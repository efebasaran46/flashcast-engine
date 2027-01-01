cmake_minimum_required(VERSION 3.24)

project(ZeroCopyStream
    VERSION 0.1.0
    DESCRIPTION "Ultra low latency zero-copy screen streaming core engine"
    LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "ZeroCopyStream requires Windows (DXGI Desktop Duplication + D3D11).")
endif()

# ---------------------------------------------------------------------------
# Global settings
# ---------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Export all symbols is NOT used: the public ABI is explicitly exported with
# __declspec(dllexport) in stream_api.h (ZCS_API).
set(CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS OFF)

option(ZCS_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
option(ZCS_ENABLE_ENCODER "Link the FFmpeg-based hardware encoder module (when available)" ON)
option(ZCS_ENABLE_AUDIO "Build optional WASAPI loopback + Opus audio modules (when available)" ON)

# ---------------------------------------------------------------------------
# Module ("puzzle piece") source lists
# Each module is independent: capture -> encoder -> network, glued by the core
# engine (src/core/StreamEngine) and the C-ABI layer (src/api/stream_api.cpp).
# ---------------------------------------------------------------------------
set(ZCS_CORE_SOURCES
    src/api/stream_api.cpp
    src/core/StreamEngine.h
    src/core/StreamEngine.cpp
)

set(ZCS_CAPTURE_SOURCES
    src/capture/CaptureDXGI.h
    src/capture/CaptureDXGI.cpp
)

set(ZCS_ENCODER_SOURCES
    src/encoder/HardwareEncoder.h
    src/encoder/HardwareEncoder.cpp
)

set(ZCS_AUDIO_SOURCES
    src/audio/AudioCaptureWASAPI.h
    src/audio/AudioCaptureWASAPI.cpp
)

set(ZCR_AUDIO_SOURCES
    src/receiver/AudioPlayerWASAPI.h
    src/receiver/AudioPlayerWASAPI.cpp
)

set(ZCS_NETWORK_SOURCES
    src/network/NetworkUDP.h
    src/network/NetworkUDP.cpp
)

set(ZCR_RECEIVER_SOURCES
    src/receiver/receiver_api.cpp
    src/receiver/ReceiverEngine.h
    src/receiver/ReceiverEngine.cpp
    src/receiver/HardwareDecoder.h
    src/receiver/HardwareDecoder.cpp
    src/receiver/D3D11Renderer.h
    src/receiver/D3D11Renderer.cpp
)

# ---------------------------------------------------------------------------
# Optional: FFmpeg (libavcodec/libavutil) for the hardware encoder module.
# Dev package is located through ZCS_FFMPEG_ROOT (folder containing include/
# and lib/) or through CMAKE_PREFIX_PATH. When it is missing the core + capture
# + network layers still build; the encoder module stays disabled.
# ---------------------------------------------------------------------------
if(ZCS_ENABLE_ENCODER)
    set(ZCS_FFMPEG_ROOT "" CACHE PATH "Root of an FFmpeg dev package (include/ and lib/)")

    find_path(ZCS_FFMPEG_INCLUDE_DIR
        NAMES libavcodec/avcodec.h
        HINTS ${ZCS_FFMPEG_ROOT}
        PATH_SUFFIXES include
    )
    find_library(ZCS_AVCODEC_LIBRARY
        NAMES avcodec
        HINTS ${ZCS_FFMPEG_ROOT}
        PATH_SUFFIXES lib
    )
    find_library(ZCS_AVUTIL_LIBRARY
        NAMES avutil
        HINTS ${ZCS_FFMPEG_ROOT}
        PATH_SUFFIXES lib
    )
    find_library(ZCS_SWSCALE_LIBRARY
        NAMES swscale
        HINTS ${ZCS_FFMPEG_ROOT}
        PATH_SUFFIXES lib
    )
    find_library(ZCS_SWRESAMPLE_LIBRARY
        NAMES swresample
        HINTS ${ZCS_FFMPEG_ROOT}
        PATH_SUFFIXES lib
    )

    if(ZCS_FFMPEG_INCLUDE_DIR AND ZCS_AVCODEC_LIBRARY AND ZCS_AVUTIL_LIBRARY)
        add_library(zcs_ffmpeg INTERFACE)
        target_include_directories(zcs_ffmpeg INTERFACE ${ZCS_FFMPEG_INCLUDE_DIR})
        target_link_libraries(zcs_ffmpeg INTERFACE ${ZCS_AVCODEC_LIBRARY} ${ZCS_AVUTIL_LIBRARY})
        message(STATUS "FFmpeg found: ${ZCS_FFMPEG_INCLUDE_DIR}")
    else()
        message(STATUS "FFmpeg not found - encoder module disabled (set ZCS_FFMPEG_ROOT to enable)")
    endif()
endif()

# Encoder sources are compiled ONLY when FFmpeg is available: HardwareEncoder.cpp
# includes libavcodec headers unconditionally.
set(ZCS_LIBRARY_SOURCES
    ${ZCS_CORE_SOURCES}
    ${ZCS_CAPTURE_SOURCES}
    ${ZCS_NETWORK_SOURCES}
)
if(TARGET zcs_ffmpeg)
    list(APPEND ZCS_LIBRARY_SOURCES ${ZCS_ENCODER_SOURCES})
    if(ZCS_ENABLE_AUDIO AND ZCS_SWRESAMPLE_LIBRARY)
        list(APPEND ZCS_LIBRARY_SOURCES ${ZCS_AUDIO_SOURCES})
    endif()
endif()

# ---------------------------------------------------------------------------
# Shared library: ZeroCopyStream.dll
# ---------------------------------------------------------------------------
add_library(ZeroCopyStream SHARED
    ${ZCS_LIBRARY_SOURCES}
)
add_library(zcs::ZeroCopyStream ALIAS ZeroCopyStream)

set_target_properties(ZeroCopyStream PROPERTIES
    OUTPUT_NAME "ZeroCopyStream"
    PREFIX ""                 # ZeroCopyStream.dll (no "lib" prefix on MinGW either)
    DEBUG_POSTFIX "d"
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

target_include_directories(ZeroCopyStream
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_definitions(ZeroCopyStream
    PRIVATE
        ZCS_BUILDING_DLL
        UNICODE
        _UNICODE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
)

# DXGI Desktop Duplication + D3D11 (no dxguid needed: IIDs come from __uuidof)
# + Winsock2 for the UDP sender / discovery module.
target_link_libraries(ZeroCopyStream PRIVATE d3d11 dxgi ws2_32)

if(TARGET zcs_ffmpeg)
    target_compile_definitions(ZeroCopyStream PRIVATE ZCS_HAVE_FFMPEG=1)
    target_link_libraries(ZeroCopyStream PRIVATE zcs_ffmpeg)
endif()
if(TARGET zcs_ffmpeg AND ZCS_ENABLE_AUDIO AND ZCS_SWRESAMPLE_LIBRARY)
    target_compile_definitions(ZeroCopyStream PRIVATE ZCS_HAVE_AUDIO=1)
    target_link_libraries(ZeroCopyStream PRIVATE ${ZCS_SWRESAMPLE_LIBRARY} ole32 uuid avrt)
    message(STATUS "WASAPI/Opus sender module enabled")
else()
    message(STATUS "WASAPI/Opus sender module disabled (requires ZCS_ENABLE_AUDIO, FFmpeg and swresample)")
endif()

# ---------------------------------------------------------------------------
# Compiler flags
# ---------------------------------------------------------------------------
if(MSVC)
    target_compile_options(ZeroCopyStream PRIVATE
        /W4 /permissive- /utf-8 /Zc:__cplusplus /EHsc /MP
        $<$<BOOL:${ZCS_WARNINGS_AS_ERRORS}>:/WX>
    )
else()
    target_compile_options(ZeroCopyStream PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow
        $<$<BOOL:${ZCS_WARNINGS_AS_ERRORS}>:-Werror>
    )
endif()

# Calisma zamaninda FFmpeg DLL'lerini ZeroCopyStream.dll'in yanina kopyala
if(TARGET zcs_ffmpeg AND ZCS_FFMPEG_ROOT AND EXISTS "${ZCS_FFMPEG_ROOT}/bin")
    file(GLOB ZCS_FFMPEG_RUNTIME_DLLS "${ZCS_FFMPEG_ROOT}/bin/*.dll")
    if(ZCS_FFMPEG_RUNTIME_DLLS)
        add_custom_command(TARGET ZeroCopyStream POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                ${ZCS_FFMPEG_RUNTIME_DLLS}
                $<TARGET_FILE_DIR:ZeroCopyStream>
            COMMENT "Copying FFmpeg runtime DLLs next to ZeroCopyStream"
        )
    endif()
endif()

# ---------------------------------------------------------------------------
# Tests (encoder smoke test needs FFmpeg + a live Windows desktop session)
# ---------------------------------------------------------------------------
if(TARGET zcs_ffmpeg)
    enable_testing()
    add_executable(test_encoder
        tests/test_encoder.cpp
        ${ZCS_CAPTURE_SOURCES}
        ${ZCS_ENCODER_SOURCES}
    )
    target_include_directories(test_encoder PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_compile_definitions(test_encoder PRIVATE
        UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX
    )
    target_link_libraries(test_encoder PRIVATE zcs_ffmpeg d3d11 dxgi)
    if(MSVC)
        target_compile_options(test_encoder PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus /EHsc)
    else()
        target_compile_options(test_encoder PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
    endif()

    # Calisma zamaninda FFmpeg DLL'lerini test exe'sinin yanina kopyala
    if(ZCS_FFMPEG_ROOT AND EXISTS "${ZCS_FFMPEG_ROOT}/bin")
        file(GLOB ZCS_FFMPEG_RUNTIME_DLLS "${ZCS_FFMPEG_ROOT}/bin/*.dll")
        if(ZCS_FFMPEG_RUNTIME_DLLS)
            add_custom_command(TARGET test_encoder POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    ${ZCS_FFMPEG_RUNTIME_DLLS}
                    $<TARGET_FILE_DIR:test_encoder>
                COMMENT "Copying FFmpeg runtime DLLs next to test_encoder"
            )
        endif()
    endif()

    add_test(NAME encoder_smoke COMMAND test_encoder --frames 10)
endif()

# ---------------------------------------------------------------------------
# Shared library: ZeroCopyReceiver.dll
# ---------------------------------------------------------------------------
add_library(ZeroCopyReceiver SHARED
    ${ZCR_RECEIVER_SOURCES}
    ${ZCS_NETWORK_SOURCES}
)
if(TARGET zcs_ffmpeg AND ZCS_ENABLE_AUDIO AND ZCS_SWRESAMPLE_LIBRARY)
    target_sources(ZeroCopyReceiver PRIVATE ${ZCR_AUDIO_SOURCES})
endif()
add_library(zcs::ZeroCopyReceiver ALIAS ZeroCopyReceiver)

set_target_properties(ZeroCopyReceiver PROPERTIES
    OUTPUT_NAME "ZeroCopyReceiver"
    PREFIX ""                 # ZeroCopyReceiver.dll (no "lib" prefix on MinGW either)
    DEBUG_POSTFIX "d"
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

target_include_directories(ZeroCopyReceiver
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_definitions(ZeroCopyReceiver
    PRIVATE
        ZCR_BUILDING_DLL
        UNICODE
        _UNICODE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
)

target_link_libraries(ZeroCopyReceiver PRIVATE d3d11 dxgi ws2_32 user32)

if(TARGET zcs_ffmpeg)
    target_compile_definitions(ZeroCopyReceiver PRIVATE ZCR_HAVE_FFMPEG=1)
    target_link_libraries(ZeroCopyReceiver PRIVATE zcs_ffmpeg)
    if(ZCS_SWSCALE_LIBRARY)
        target_compile_definitions(ZeroCopyReceiver PRIVATE ZCR_HAVE_SWSCALE=1)
        target_link_libraries(ZeroCopyReceiver PRIVATE ${ZCS_SWSCALE_LIBRARY})
    endif()
endif()
if(TARGET zcs_ffmpeg AND ZCS_ENABLE_AUDIO AND ZCS_SWRESAMPLE_LIBRARY)
    target_compile_definitions(ZeroCopyReceiver PRIVATE ZCR_HAVE_AUDIO=1)
    target_link_libraries(ZeroCopyReceiver PRIVATE ${ZCS_SWRESAMPLE_LIBRARY} ole32 uuid avrt)
    message(STATUS "WASAPI/Opus receiver module enabled")
else()
    message(STATUS "WASAPI/Opus receiver module disabled (requires ZCS_ENABLE_AUDIO, FFmpeg and swresample)")
endif()

if(MSVC)
    target_compile_options(ZeroCopyReceiver PRIVATE
        /W4 /permissive- /utf-8 /Zc:__cplusplus /EHsc /MP
        $<$<BOOL:${ZCS_WARNINGS_AS_ERRORS}>:/WX>
    )
else()
    target_compile_options(ZeroCopyReceiver PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow
        $<$<BOOL:${ZCS_WARNINGS_AS_ERRORS}>:-Werror>
    )
endif()

if(TARGET zcs_ffmpeg AND ZCS_FFMPEG_ROOT AND EXISTS "${ZCS_FFMPEG_ROOT}/bin")
    file(GLOB ZCR_FFMPEG_RUNTIME_DLLS "${ZCS_FFMPEG_ROOT}/bin/*.dll")
    if(ZCR_FFMPEG_RUNTIME_DLLS)
        add_custom_command(TARGET ZeroCopyReceiver POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                ${ZCR_FFMPEG_RUNTIME_DLLS}
                $<TARGET_FILE_DIR:ZeroCopyReceiver>
            COMMENT "Copying FFmpeg runtime DLLs next to ZeroCopyReceiver"
        )
    endif()
endif()

# ---------------------------------------------------------------------------
# Standalone Win32 desktop host (uses only the public sender C-ABI).
# ---------------------------------------------------------------------------
add_executable(FlashCastHost WIN32
    apps/host-gui/FlashCastHost.cpp
)
target_include_directories(FlashCastHost PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_definitions(FlashCastHost PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)
target_link_libraries(FlashCastHost PRIVATE
    ZeroCopyStream
    comctl32
    shell32
    user32
    gdi32
)
set_target_properties(FlashCastHost PROPERTIES
    OUTPUT_NAME "FlashCastHost"
    PREFIX ""
)
if(MSVC)
    target_compile_options(FlashCastHost PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus /EHsc)
else()
    target_compile_options(FlashCastHost PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
endif()

if(MINGW)
    foreach(target ZeroCopyStream ZeroCopyReceiver FlashCastHost)
        target_link_options(${target} PRIVATE -static-libgcc -static-libstdc++)
        target_link_libraries(${target} PRIVATE
            -Wl,-Bstatic
            -lstdc++
            -lwinpthread
            -Wl,-Bdynamic
        )
    endforeach()
endif()

# ---------------------------------------------------------------------------
# Install
# ---------------------------------------------------------------------------
include(GNUInstallDirs)
install(TARGETS ZeroCopyStream ZeroCopyReceiver FlashCastHost
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(FILES include/stream_api.h include/receiver_api.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
