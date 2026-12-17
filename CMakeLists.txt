cmake_minimum_required(VERSION 3.22.1)
project(gp2recomp LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(ANDROID)
    # Guarantee full -O3 + universal ARM64 NEON (-march=armv8-a+simd) Release optimization even under Gradle assembleDebug
    set(CMAKE_C_FLAGS_DEBUG "-O3 -march=armv8-a+simd -fomit-frame-pointer -DNDEBUG" CACHE STRING "" FORCE)
    set(CMAKE_CXX_FLAGS_DEBUG "-O3 -march=armv8-a+simd -fomit-frame-pointer -DNDEBUG" CACHE STRING "" FORCE)
    set(CMAKE_C_FLAGS_RELEASE "-O3 -march=armv8-a+simd -fomit-frame-pointer -DNDEBUG" CACHE STRING "" FORCE)
    set(CMAKE_CXX_FLAGS_RELEASE "-O3 -march=armv8-a+simd -fomit-frame-pointer -DNDEBUG" CACHE STRING "" FORCE)
endif()

option(GP2_BUILD_TOOLS "Build offline static lifter CLI tool (gp2_lift)" OFF)

add_library(gp2_recomp_core STATIC
    src/recomp/le_loader.cpp
    src/recomp/x86_lifter.cpp
    src/recomp/recomp_runtime.cpp
    src/byoa/byoa_loader.cpp
)
target_include_directories(gp2_recomp_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
if(ANDROID)
    target_compile_options(gp2_recomp_core PRIVATE -O3 -march=armv8-a+simd -fomit-frame-pointer -flto=thin -DNDEBUG)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(gp2_recomp_core PRIVATE -O3 -fomit-frame-pointer -DNDEBUG)
endif()

if(GP2_BUILD_TOOLS)
    add_executable(gp2_lift tools/gp2_lift_main.cpp)
    target_link_libraries(gp2_lift PRIVATE gp2_recomp_core)
endif()

if(ANDROID)
    set(SDL2_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/SDL2" CACHE PATH "Path to SDL2 source")
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
    set(SDL_TEST OFF CACHE BOOL "" FORCE)
    add_subdirectory(${SDL2_DIR} ${CMAKE_CURRENT_BINARY_DIR}/sdl2-build EXCLUDE_FROM_ALL)
    if(TARGET SDL2-static)
        target_compile_options(SDL2-static PRIVATE -O3 -march=armv8-a+simd -fomit-frame-pointer -DNDEBUG)
    endif()

    add_library(main SHARED
        src/engine/gp2_engine.cpp
        src/hal/cockpit_wheel_overlay.cpp
        src/hal/hal_video.cpp
        src/hal/hal_audio.cpp
        src/hal/hal_dos_dpmi.cpp
        src/platform/crash_logger.cpp
        src/main.cpp
    )
    target_include_directories(main PRIVATE ${SDL2_DIR}/include)
    target_compile_options(main PRIVATE -O3 -march=armv8-a+simd -fomit-frame-pointer -flto=thin -DNDEBUG)
    target_link_options(main PRIVATE -flto=thin)

    find_library(ANDROID_LIB android)
    find_library(LOG_LIB log)
    find_library(GLESV2_LIB GLESv2)
    find_library(DL_LIB dl)

    target_link_libraries(main PRIVATE
        gp2_recomp_core
        SDL2-static
        SDL2main
        ${ANDROID_LIB}
        ${LOG_LIB}
        ${GLESV2_LIB}
        ${DL_LIB}
    )
elseif(NOT GP2_BUILD_TOOLS)
    find_package(SDL2 REQUIRED)
    add_executable(gp2recomp_desktop
        src/engine/gp2_engine.cpp
        src/hal/cockpit_wheel_overlay.cpp
        src/hal/hal_video.cpp
        src/hal/hal_audio.cpp
        src/hal/hal_dos_dpmi.cpp
        src/platform/crash_logger.cpp
        src/main.cpp
    )
    target_include_directories(gp2recomp_desktop PRIVATE ${SDL2_INCLUDE_DIRS})
    target_link_libraries(gp2recomp_desktop PRIVATE gp2_recomp_core ${SDL2_LIBRARIES} ${CMAKE_DL_LIBS})
endif()
