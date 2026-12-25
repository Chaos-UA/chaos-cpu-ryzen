cmake_minimum_required(VERSION 3.20)
project(ChaosCpuTray LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "ChaosCpuTray is Windows-only.")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(ChaosCpuTray WIN32
    src/autostart.cpp
    src/app.rc
    src/app_controller.cpp
    src/main.cpp
    src/pawnio_client.cpp
    src/smu_service.cpp
    src/profiles.cpp
    src/lenovo_thermal_listener.cpp
    src/toast.cpp
)
set_target_properties(ChaosCpuTray PROPERTIES OUTPUT_NAME "ChaosCPU")

target_compile_definitions(ChaosCpuTray PRIVATE
    UNICODE _UNICODE
    WINVER=0x0A00
    _WIN32_WINNT=0x0A00
    NOMINMAX
)

target_link_libraries(ChaosCpuTray PRIVATE
    user32 gdi32 shell32 advapi32 secur32 version shlwapi powrprof comctl32
    ole32 oleaut32 taskschd wbemuuid dwmapi uxtheme
)

# Logging is compiled in ONLY when requested (build-debug.bat). Default OFF:
# the release binary contains no log-writing code at all — LOG_LINE call
# sites vanish at compile time and their arguments are never evaluated.
option(CHAOS_ENABLE_LOGGING "Compile chaos-cpu.log logging into the binary" OFF)
if(CHAOS_ENABLE_LOGGING)
    target_compile_definitions(ChaosCpuTray PRIVATE CHAOS_DEBUG_LOGGING=1)
endif()

if(MSVC)
    target_compile_options(ChaosCpuTray PRIVATE /W4 /permissive- /EHsc /utf-8 /Zi)
    # PDB next to the exe: lets the in-app crash handler symbolize stack
    # traces (and makes WER/LocalDumps minidumps analyzable).
    target_link_options(ChaosCpuTray PRIVATE /DEBUG)
    # Static runtime: single self-contained exe, no VC++ redistributable needed.
    set_property(TARGET ChaosCpuTray PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()

# Bundle the signed PawnIO RyzenSMU module next to the exe when present
# (fetch it with scripts/download_modules.ps1).
set(RYZENSMU_BIN "${CMAKE_CURRENT_SOURCE_DIR}/assets/modules/RyzenSMU.bin")
if(EXISTS "${RYZENSMU_BIN}")
    add_custom_command(TARGET ChaosCpuTray POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${RYZENSMU_BIN}" "$<TARGET_FILE_DIR:ChaosCpuTray>/RyzenSMU.bin"
        COMMENT "Copying RyzenSMU.bin next to exe")
endif()
