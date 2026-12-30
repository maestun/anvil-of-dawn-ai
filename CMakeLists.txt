cmake_minimum_required(VERSION 3.16)
project(anvil_of_dawn LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(SDL2 REQUIRED)

add_executable(anvil_of_dawn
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
    src/game.cpp
)

if(TARGET SDL2::SDL2)
    target_link_libraries(anvil_of_dawn PRIVATE SDL2::SDL2)
else()
    target_include_directories(anvil_of_dawn PRIVATE ${SDL2_INCLUDE_DIRS})
    target_link_libraries(anvil_of_dawn PRIVATE ${SDL2_LIBRARIES})
endif()

if(MSVC)
    target_compile_options(anvil_of_dawn PRIVATE /W3)
else()
    target_compile_options(anvil_of_dawn PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
