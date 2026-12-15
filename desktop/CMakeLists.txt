cmake_minimum_required(VERSION 3.16)
project(SprigDesktop C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

find_package(SDL2 REQUIRED)

add_executable(sprig-desktop
    main.c
    ../ext/minigb_apu/minigb_apu.c
)

target_include_directories(sprig-desktop PRIVATE
    ../inc
    ../ext/minigb_apu
    ../ext/walnut_cgb
)

target_link_libraries(sprig-desktop PRIVATE SDL2::SDL2)
if(TARGET SDL2::SDL2main)
    target_link_libraries(sprig-desktop PRIVATE SDL2::SDL2main)
endif()

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(sprig-desktop PRIVATE -Wall -Wextra)
endif()
