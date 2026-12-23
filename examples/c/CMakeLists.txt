# cmake -S . -B build -DCMAKE_PREFIX_PATH=<解压后的 uss 目录>
cmake_minimum_required(VERSION 3.25)
project(quickstart LANGUAGES C)
find_package(uss 0.1 REQUIRED)
add_executable(quickstart quickstart.c)
target_link_libraries(quickstart PRIVATE uss::uss $<$<BOOL:${UNIX}>:m>)
if(WIN32)
  add_custom_command(TARGET quickstart POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:uss::uss> $<TARGET_FILE_DIR:quickstart>)
endif()
