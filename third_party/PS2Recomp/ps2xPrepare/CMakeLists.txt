cmake_minimum_required(VERSION 3.20)
project(PS2Prepare LANGUAGES CXX)

# Translates somebody's own copy of the game and compiles it into the module that the runner loads (PS2X_GAME_MODULE).
add_executable(preparar src/main.cpp src/vu1_compiler.cpp)
set_target_properties(preparar PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
find_package(Threads REQUIRED)
target_link_libraries(preparar PRIVATE ps2_recomp_lib Threads::Threads)
