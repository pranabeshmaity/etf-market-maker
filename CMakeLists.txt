cmake_minimum_required(VERSION 3.16)
project(trading_engine_cpp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(TE_NATIVE "Optimise for the build machine (-march=native)" ON)
option(TE_SANITIZE "Build with address + undefined-behaviour sanitizers" OFF)

add_library(trading_engine INTERFACE)
target_include_directories(trading_engine INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(trading_engine INTERFACE -Wall -Wextra -Wpedantic)
if(TE_NATIVE AND NOT TE_SANITIZE)
  target_compile_options(trading_engine INTERFACE -march=native)
endif()
if(TE_SANITIZE)
  target_compile_options(trading_engine INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(trading_engine INTERFACE -fsanitize=address,undefined)
endif()

# ---- tools -------------------------------------------------------------------
add_executable(bench_lob bench/bench_lob.cpp)
target_link_libraries(bench_lob PRIVATE trading_engine)

add_executable(itch_replay apps/itch_replay.cpp)
target_link_libraries(itch_replay PRIVATE trading_engine)

add_executable(itch_gen apps/itch_gen.cpp)
target_link_libraries(itch_gen PRIVATE trading_engine)

add_executable(itch_filter apps/itch_filter.cpp)
target_link_libraries(itch_filter PRIVATE trading_engine)

add_executable(etf_sim apps/etf_sim.cpp)
target_link_libraries(etf_sim PRIVATE trading_engine)

add_executable(etf_backtest apps/etf_backtest.cpp)
target_link_libraries(etf_backtest PRIVATE trading_engine)

# ---- tests -------------------------------------------------------------------
enable_testing()
add_executable(unit_tests tests/test_main.cpp tests/test_lob.cpp tests/test_itch.cpp tests/test_etf.cpp tests/test_bt.cpp)
target_link_libraries(unit_tests PRIVATE trading_engine)
add_test(NAME unit_tests COMMAND unit_tests)
