cmake_minimum_required(VERSION 3.16)
project(anvil_of_dawn LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(AOD_BACKEND "sdl2" CACHE STRING "Platform backend (e.g. sdl2)")

set(AOD_GAME_SOURCES
    src/main.cpp
    src/vfs.cpp
    src/res.cpp
    src/d3gr.cpp
    src/video.cpp
    src/dfa.cpp
    src/audio.cpp
    src/anvil_dat.cpp
    src/level.cpp
    src/renderer.cpp
    src/scripts.cpp
    src/loc.cpp
    src/game.cpp
)

if(AOD_BACKEND STREQUAL "sdl2")
    find_package(SDL2 REQUIRED)
    set(AOD_SYS_SOURCES src/sys/sdl2/sys_sdl2.cpp)
else()
    message(FATAL_ERROR "Unsupported AOD_BACKEND: ${AOD_BACKEND}")
endif()

add_executable(anvil_of_dawn ${AOD_GAME_SOURCES} ${AOD_SYS_SOURCES})
target_include_directories(anvil_of_dawn PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

if(AOD_BACKEND STREQUAL "sdl2")
    if(TARGET SDL2::SDL2)
        target_link_libraries(anvil_of_dawn PRIVATE SDL2::SDL2)
    else()
        target_include_directories(anvil_of_dawn PRIVATE ${SDL2_INCLUDE_DIRS})
        target_link_libraries(anvil_of_dawn PRIVATE ${SDL2_LIBRARIES})
    endif()
    if(APPLE)
        target_link_libraries(anvil_of_dawn PRIVATE "-framework AudioToolbox" "-framework CoreAudio")
    endif()
endif()

if(MSVC)
    target_compile_options(anvil_of_dawn PRIVATE /W3)
else()
    target_compile_options(anvil_of_dawn PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
