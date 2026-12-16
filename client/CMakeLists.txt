# ==============================================================================
# SampVoice Plus - Portable Client Core & Windows Client (sampvoice.asi)
# ==============================================================================

set(TP_DIR "${CMAKE_SOURCE_DIR}/third_party")

# 1. Opus (static, warnings suppressed; shared by portable client core and PC client)
if(SVPLUS_BUILD_CLIENT_CORE OR (SVPLUS_BUILD_CLIENT AND WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 4))
    set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
    set(OPUS_BUILD_TESTING        OFF CACHE BOOL "" FORCE)
    set(OPUS_BUILD_PROGRAMS       OFF CACHE BOOL "" FORCE)
    set(OPUS_INSTALL_PKG_CONFIG_MODULE  OFF CACHE BOOL "" FORCE)
    set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
    if(MSVC AND CMAKE_MSVC_RUNTIME_LIBRARY MATCHES "^MultiThreaded")
        set(OPUS_STATIC_RUNTIME ON CACHE BOOL "" FORCE)
    endif()
    if(NOT TARGET opus)
        add_subdirectory("${TP_DIR}/opus" "${CMAKE_BINARY_DIR}/third_party/opus" EXCLUDE_FROM_ALL)
        if(TARGET opus)
            if(MSVC)
                target_compile_options(opus PRIVATE /W0)
            else()
                target_compile_options(opus PRIVATE -w)
            endif()
            if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.25")
                set_target_properties(opus PROPERTIES SYSTEM ON)
            endif()
        endif()
    endif()

    # RNNoise (static, BSD-3-Clause; microphone noise suppression shared by PC and Android)
    if(NOT TARGET svplus_rnnoise)
        set(RNNOISE_DIR "${TP_DIR}/rnnoise")
        set(_svp_rnnoise_lpc   "${RNNOISE_DIR}/src/celt_lpc.c")
        set(_svp_rnnoise_pitch "${RNNOISE_DIR}/src/pitch.c")
        if(MSVC)
            # MSVC's C compiler has no variable-length arrays: build generated copies of the two
            # affected files with each VLA turned into an equivalent _alloca() (submodule untouched).
            # Patterns omit the trailing semicolon because CMake lists split on it.
            set(_svp_rnnoise_gen "${CMAKE_BINARY_DIR}/generated/rnnoise")
            file(MAKE_DIRECTORY "${_svp_rnnoise_gen}")
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                "${_svp_rnnoise_lpc}" "${_svp_rnnoise_pitch}")
            set(_svp_rnnoise_vla_celt_lpc
                "opus_val16 xx[n]|opus_val16 *xx = (opus_val16*)_alloca(sizeof(opus_val16)*(n))")
            set(_svp_rnnoise_vla_pitch
                "opus_val16 x_lp4[len>>2]|opus_val16 *x_lp4 = (opus_val16*)_alloca(sizeof(opus_val16)*(len>>2))"
                "opus_val16 y_lp4[lag>>2]|opus_val16 *y_lp4 = (opus_val16*)_alloca(sizeof(opus_val16)*(lag>>2))"
                "opus_val32 xcorr[max_pitch>>1]|opus_val32 *xcorr = (opus_val32*)_alloca(sizeof(opus_val32)*(max_pitch>>1))"
                "opus_val32 yy_lookup[maxperiod+1]|opus_val32 *yy_lookup = (opus_val32*)_alloca(sizeof(opus_val32)*(maxperiod+1))")
            foreach(_svp_rn IN ITEMS celt_lpc pitch)
                file(READ "${RNNOISE_DIR}/src/${_svp_rn}.c" _svp_rn_src)
                foreach(_svp_rn_pair IN LISTS _svp_rnnoise_vla_${_svp_rn})
                    string(FIND "${_svp_rn_pair}" "|" _svp_rn_bar)
                    string(SUBSTRING "${_svp_rn_pair}" 0 ${_svp_rn_bar} _svp_rn_from)
                    math(EXPR _svp_rn_to_at "${_svp_rn_bar} + 1")
                    string(SUBSTRING "${_svp_rn_pair}" ${_svp_rn_to_at} -1 _svp_rn_to)
                    string(FIND "${_svp_rn_src}" "${_svp_rn_from}" _svp_rn_hit)
                    if(_svp_rn_hit EQUAL -1)
                        message(FATAL_ERROR "RNNoise ${_svp_rn}.c changed: '${_svp_rn_from}' not found")
                    endif()
                    string(REPLACE "${_svp_rn_from}" "${_svp_rn_to}" _svp_rn_src "${_svp_rn_src}")
                endforeach()
                file(WRITE "${_svp_rnnoise_gen}/${_svp_rn}.c.tmp" "#include <malloc.h>\n${_svp_rn_src}")
                configure_file("${_svp_rnnoise_gen}/${_svp_rn}.c.tmp" "${_svp_rnnoise_gen}/${_svp_rn}.c" COPYONLY)
            endforeach()
            set(_svp_rnnoise_lpc   "${_svp_rnnoise_gen}/celt_lpc.c")
            set(_svp_rnnoise_pitch "${_svp_rnnoise_gen}/pitch.c")
        endif()
        add_library(svplus_rnnoise STATIC
            "${_svp_rnnoise_lpc}"
            "${RNNOISE_DIR}/src/denoise.c"
            "${RNNOISE_DIR}/src/kiss_fft.c"
            "${_svp_rnnoise_pitch}"
            "${RNNOISE_DIR}/src/rnn.c"
            "${RNNOISE_DIR}/src/rnn_data.c"
            "${RNNOISE_DIR}/src/rnn_reader.c"
        )
        target_include_directories(svplus_rnnoise SYSTEM PUBLIC "${RNNOISE_DIR}/include")
        target_include_directories(svplus_rnnoise PRIVATE "${RNNOISE_DIR}/src")
        # Keep RNNoise's only unprefixed extern helper out of the global namespace shared with Opus.
        target_compile_definitions(svplus_rnnoise PRIVATE compute_rnn=svplus_rnnoise_compute_rnn _USE_MATH_DEFINES)
        set_target_properties(svplus_rnnoise PROPERTIES POSITION_INDEPENDENT_CODE ON)
        if(MSVC)
            target_compile_options(svplus_rnnoise PRIVATE /W0)
        else()
            target_compile_options(svplus_rnnoise PRIVATE -w)
            target_link_libraries(svplus_rnnoise PRIVATE m)
        endif()
        if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.25")
            set_target_properties(svplus_rnnoise PROPERTIES SYSTEM ON)
        endif()
    endif()

    add_subdirectory(core)
endif()

if(SVPLUS_BUILD_MOBILE)
    add_subdirectory(mobile)
endif()

if(NOT SVPLUS_BUILD_CLIENT)
    return()
endif()

if(NOT WIN32 OR NOT (CMAKE_SIZEOF_VOID_P EQUAL 4))
    message(STATUS "Skipping sampvoice.asi target (requires 32-bit x86 Windows)")
    return()
endif()

# 2. MinHook (static, warnings suppressed)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
add_subdirectory("${TP_DIR}/minhook" "${CMAKE_BINARY_DIR}/third_party/minhook" EXCLUDE_FROM_ALL)
if(TARGET minhook)
    if(MSVC)
        target_compile_options(minhook PRIVATE /W0)
    else()
        target_compile_options(minhook PRIVATE -w)
    endif()
endif()

# 3. Dear ImGui (v1.91.5 core + Win32 backend; the DX9 backend is a copy in src/ui with D3DPOOL_MANAGED objects)
set(IMGUI_DIR "${TP_DIR}/imgui")
add_library(svplus_imgui STATIC
    "${IMGUI_DIR}/imgui.cpp"
    "${IMGUI_DIR}/imgui_draw.cpp"
    "${IMGUI_DIR}/imgui_tables.cpp"
    "${IMGUI_DIR}/imgui_widgets.cpp"
    "${IMGUI_DIR}/backends/imgui_impl_win32.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ui/imgui_impl_dx9_managed.cpp"
)
target_include_directories(svplus_imgui SYSTEM PUBLIC
    "${IMGUI_DIR}"
    "${IMGUI_DIR}/backends"
)
if(MSVC)
    target_compile_options(svplus_imgui PRIVATE /W0)
endif()

# 4. RakNet lightweight BitStream / interface sources (from RakHook)
set(RAKNET_DIR "${TP_DIR}/rakhook")
add_library(svplus_raknet STATIC
    "${RAKNET_DIR}/src/RakNet/BitStream.cpp"
    "${RAKNET_DIR}/src/RakNet/DS_HuffmanEncodingTree.cpp"
    "${RAKNET_DIR}/src/RakNet/PluginInterface.cpp"
    "${RAKNET_DIR}/src/RakNet/StringCompressor.cpp"
)
target_include_directories(svplus_raknet SYSTEM PUBLIC
    "${RAKNET_DIR}/include"
    "${RAKNET_DIR}/include/RakNet"
)
if(MSVC)
    target_compile_options(svplus_raknet PRIVATE /W0)
endif()
if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.25")
    foreach(_tp_target IN ITEMS opus minhook svplus_imgui svplus_raknet)
        if(TARGET ${_tp_target})
            set_target_properties(${_tp_target} PROPERTIES SYSTEM ON)
        endif()
    endforeach()
endif()

# 5. Final standalone sampvoice.asi module with .rc embedded UI resources
add_library(sampvoice SHARED
    resources/ResourceIds.hpp
    resources/resources.rc
    src/PluginMain.cpp
    src/ShutdownState.hpp
    src/assets/EmbeddedAssets.cpp
    src/assets/EmbeddedAssets.hpp
    src/audio/BassLoader.cpp
    src/audio/BassLoader.hpp
    src/config/ClientConfig.cpp
    src/config/ClientConfig.hpp
    src/diag/FreezeWatchdog.cpp
    src/diag/FreezeWatchdog.hpp
    src/diag/ModDiagnostics.cpp
    src/diag/ModDiagnostics.hpp
    src/platform/Win32Platform.cpp
    src/platform/UpdateChecker.cpp
    src/platform/Win32Platform.hpp
    src/platform/UpdateChecker.hpp
    src/samp/RakClientInterfaceStubs.cpp
    src/samp/SampBridge.cpp
    src/samp/SampBridge.hpp
    src/samp/VersionDetector.hpp
    src/ui/ConfigMenu.cpp
    src/ui/ConfigMenu.hpp
    src/ui/D3D9Hook.cpp
    src/ui/D3D9Hook.hpp
    src/ui/HudOverlay.cpp
    src/ui/HudOverlay.hpp
    src/ui/Localization.cpp
    src/ui/Localization.hpp
    src/ui/MenuLayout.cpp
    src/ui/MenuLayout.hpp
    src/util/Utf8Util.hpp
)

target_include_directories(sampvoice
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/resources"
)
target_include_directories(sampvoice SYSTEM PRIVATE "${TP_DIR}/stb")

target_compile_features(sampvoice PRIVATE cxx_std_20)
target_compile_definitions(sampvoice PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
svplus_set_warnings(sampvoice)

target_link_libraries(sampvoice
    PRIVATE
        svplus::client_core
        svplus_imgui
        svplus_raknet
        minhook
        d3d9
        ws2_32
        winmm
        shell32
        bcrypt
        version
        psapi
        winhttp
        ole32
)

set_target_properties(sampvoice PROPERTIES
    OUTPUT_NAME "sampvoice"
    PREFIX ""
    SUFFIX ".asi"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/client"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin/client"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}/bin/client"
)
