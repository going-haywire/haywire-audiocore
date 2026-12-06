cmake_minimum_required(VERSION 3.20)
# The C runtime linked in on Windows: the DLL then needs no vcruntime beside it.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
project(haywire_audiocore LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

# The sources once, for the library and for the test, which also reaches the internals.
add_library(rt_objects OBJECT csrc/rt_ring.c csrc/rt_stream.c)
target_include_directories(rt_objects PUBLIC include csrc)
target_compile_definitions(rt_objects PUBLIC RT_BUILDING)
if(MSVC)
  target_compile_options(rt_objects PRIVATE /W4)
else()
  target_compile_options(rt_objects PRIVATE -Wall -Wextra -Wpedantic)
endif()

# A plain shared library: no Python headers, and neither PortAudio nor JACK linked.
add_library(haywire_audiocore SHARED $<TARGET_OBJECTS:rt_objects>)
target_include_directories(haywire_audiocore PUBLIC include)
if(UNIX AND NOT APPLE)
  target_link_libraries(haywire_audiocore PRIVATE m)
endif()
if(WIN32)
  set_target_properties(haywire_audiocore PROPERTIES PREFIX "")
endif()

if(SKBUILD)
  # Into the Python package, beside the loader that finds it.
  install(TARGETS haywire_audiocore
          LIBRARY DESTINATION haywire_audiocore
          RUNTIME DESTINATION haywire_audiocore)
endif()

include(CTest)
if(BUILD_TESTING AND NOT SKBUILD)
  find_package(Threads REQUIRED)
  add_executable(test_rt tests/c/test_rt.c $<TARGET_OBJECTS:rt_objects>)
  target_include_directories(test_rt PRIVATE include csrc)
  target_compile_definitions(test_rt PRIVATE RT_BUILDING)
  target_link_libraries(test_rt PRIVATE Threads::Threads)
  if(UNIX AND NOT APPLE)
    target_link_libraries(test_rt PRIVATE m)
  endif()
  add_test(NAME test_rt
           COMMAND test_rt ${CMAKE_CURRENT_SOURCE_DIR}/src/haywire_audiocore/adc_gaps.tsv)
endif()
