cmake_minimum_required(VERSION 3.25)
project(uss VERSION 0.1.0 LANGUAGES CXX C)

option(USS_BUILD_TESTS "构建测试" ON)
option(USS_SANITIZE "启用 AddressSanitizer 与 UndefinedBehaviorSanitizer" OFF)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
if(CMAKE_SIZEOF_VOID_P LESS 8)
  message(FATAL_ERROR "只支持 64 位平台")
endif()

if(MSVC)
  add_compile_options(/W4 /utf-8 /permissive-)
else()
  add_compile_options(-Wall -Wextra -Wshadow -Wconversion -Wno-sign-conversion)
endif()
if(USS_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
  add_link_options(-fsanitize=address,undefined)
endif()

if(WIN32)
  # Windows 从程序所在目录找动态库，因此全部产物放在一起。
  set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
endif()
if(MINGW)
  add_link_options(-static) # 编译器自带的运行库也链接进来，交付时只有一个 uss.dll
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(LZ4 REQUIRED IMPORTED_TARGET liblz4>=1.9)
pkg_check_modules(ZSTD REQUIRED IMPORTED_TARGET libzstd>=1.5)
pkg_check_modules(YYJSON REQUIRED IMPORTED_TARGET yyjson>=0.8)
pkg_check_modules(XXHASH REQUIRED IMPORTED_TARGET libxxhash>=0.8)
get_target_property(USS_XXHASH_INCLUDE PkgConfig::XXHASH INTERFACE_INCLUDE_DIRECTORIES)

set(USS_SOURCES
  src/core/blocks.cpp
  src/core/c_api.cpp
  src/core/codec.cpp
  src/core/definition.cpp
  src/core/directory.cpp
  src/core/os_io.cpp
  src/core/raster.cpp
  src/core/reader.cpp
  src/core/verify.cpp
  src/core/wire.cpp
  src/core/writer.cpp)

function(uss_configure target)
  target_include_directories(${target} PUBLIC ${PROJECT_SOURCE_DIR}/include PRIVATE ${PROJECT_SOURCE_DIR}/src/core)
  if(USS_XXHASH_INCLUDE)
    target_include_directories(${target} SYSTEM PRIVATE ${USS_XXHASH_INCLUDE}) # 只用头文件
  endif()
  target_link_libraries(${target} PRIVATE PkgConfig::LZ4 PkgConfig::ZSTD PkgConfig::YYJSON)
  target_compile_definitions(${target} PRIVATE USS_VERSION="${PROJECT_VERSION}")
endfunction()

add_library(uss SHARED ${USS_SOURCES})
uss_configure(uss)
target_compile_definitions(uss PRIVATE USS_BUILD_SHARED)
if(UNIX)
  # 只导出 C 接口，不泄漏标准库模板实例。
  target_link_options(uss PRIVATE "-Wl,--version-script=${CMAKE_SOURCE_DIR}/src/core/exports.map")
  set_target_properties(uss PROPERTIES LINK_DEPENDS "${CMAKE_SOURCE_DIR}/src/core/exports.map")
endif()
if(WIN32)
  set_target_properties(uss PROPERTIES PREFIX "") # 各编译器都产出 uss.dll
endif()
set_target_properties(uss PROPERTIES VERSION ${PROJECT_VERSION} SOVERSION 0)

add_executable(uss-cli cli/main.cpp)
target_link_libraries(uss-cli PRIVATE uss)

include(GNUInstallDirs)
install(TARGETS uss uss-cli)
install(FILES include/uss_core.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

if(USS_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
