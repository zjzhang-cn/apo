cmake_minimum_required(VERSION 3.25)

project(MicInject VERSION 1.0.0 LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "MicInject is a Windows-only project")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Only 64-bit (x64) builds are supported")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Static CRT so the APO DLL can be loaded by audiodg without a VC runtime dependency.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Put all artifacts next to each other: <build>/bin.
foreach(cfg DEBUG RELEASE RELWITHDEBINFO MINSIZEREL)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_${cfg} "${CMAKE_BINARY_DIR}/bin")
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_${cfg} "${CMAKE_BINARY_DIR}/bin")
    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY_${cfg} "${CMAKE_BINARY_DIR}/lib")
endforeach()

add_compile_definitions(
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _WIN32_WINNT=0x0A00
    WINVER=0x0A00
)

if(MSVC)
    add_compile_options(/W4 /utf-8 /permissive- /wd4100)
endif()

# ---------------------------------------------------------------------------
# MicInjectApo.dll : capture stream-effect APO (in-proc COM server for audiodg)
# ---------------------------------------------------------------------------
add_library(MicInjectApo SHARED
    src/apo/MicInjectApo.cpp
    src/apo/MicInjectApo.h
    src/apo/MicInjectApoDll.cpp
    src/apo/MicInjectApo.def
)
target_include_directories(MicInjectApo PRIVATE include src/apo)
target_link_libraries(MicInjectApo PRIVATE ole32 oleaut32 uuid advapi32)
# An embedded manifest makes audiodg reject the APO; keep the DLL manifest-free.
target_link_options(MicInjectApo PRIVATE /MANIFEST:NO)
set_target_properties(MicInjectApo PROPERTIES
    PREFIX ""
    OUTPUT_NAME "MicInjectApo"
)

# ---------------------------------------------------------------------------
# MicInjector.exe : WASAPI capture -> processor chain -> shared-memory ring
# ---------------------------------------------------------------------------
add_executable(MicInjector
    src/injector/MicInjector.cpp
    src/injector/PassThroughProcessor.cpp
    src/injector/PassThroughProcessor.h
    src/injector/RingSink.cpp
    src/injector/RingSink.h
    src/injector/WavSink.cpp
    src/injector/WavSink.h
)
target_include_directories(MicInjector PRIVATE include src/injector)
target_link_libraries(MicInjector PRIVATE ole32 oleaut32 uuid advapi32 avrt)

# ---------------------------------------------------------------------------
# MicInjectSelfTest.exe : offline tests (pipeline, ring, APO COM via its DLL)
# ---------------------------------------------------------------------------
add_executable(MicInjectSelfTest
    tests/MicInjectSelfTest.cpp
    src/injector/PassThroughProcessor.cpp
    src/injector/RingSink.cpp
)
target_include_directories(MicInjectSelfTest PRIVATE include src/injector)
target_link_libraries(MicInjectSelfTest PRIVATE ole32 oleaut32 uuid advapi32)

enable_testing()
add_test(NAME MicInjectSelfTest
    COMMAND MicInjectSelfTest $<TARGET_FILE:MicInjectApo>
)

install(TARGETS MicInjectApo MicInjector
    RUNTIME DESTINATION bin
    LIBRARY DESTINATION bin
)
install(FILES scripts/install-apo.ps1 scripts/uninstall-apo.ps1
    DESTINATION scripts
)
