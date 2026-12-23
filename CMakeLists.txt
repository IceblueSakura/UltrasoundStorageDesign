cmake_minimum_required(VERSION 3.25)
file(STRINGS VERSION USS_VERSION LIMIT_COUNT 1) # 库、命令行与 .NET 绑定共用的版本号
project(uss VERSION ${USS_VERSION} LANGUAGES CXX C
  DESCRIPTION "Single-file storage for ultrasonic testing data"
  HOMEPAGE_URL "https://github.com/IceblueSakura/UltrasoundStorageDesign")

option(USS_BUILD_TESTS "构建测试" ON)
option(USS_SANITIZE "启用 AddressSanitizer 与 UndefinedBehaviorSanitizer" OFF)
option(USS_FUZZ "构建模糊测试，需要 Clang" OFF)
option(USS_BUNDLED_DEPS "下载固定版本的第三方源码并静态编译，而不用系统里的库" ${MSVC})
set(USS_DEPS_DIR "" CACHE PATH "已下载好的第三方源码包所在目录，文件名为 名称-版本.tar.gz；留空则联网下载")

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

include(cmake/Dependencies.cmake)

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
  target_include_directories(${target} PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include> PRIVATE ${PROJECT_SOURCE_DIR}/src/core)
  target_link_libraries(${target} PRIVATE uss_deps)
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
  set_target_properties(uss PROPERTIES PREFIX "" IMPORT_PREFIX "" IMPORT_SUFFIX ".lib") # 各编译器都产出 uss.dll 与 uss.lib
endif()
# 接口冻结（1.0）之前，次版本不同即不能混用；写进动态库的兼容名，装错版本时加载就会失败。
if(PROJECT_VERSION_MAJOR EQUAL 0)
  set(soversion ${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR})
else()
  set(soversion ${PROJECT_VERSION_MAJOR})
endif()
set_target_properties(uss PROPERTIES VERSION ${PROJECT_VERSION} SOVERSION ${soversion})

include(GNUInstallDirs)
add_executable(uss-cli cli/main.cpp)
target_link_libraries(uss-cli PRIVATE uss)
if(UNIX)
  file(RELATIVE_PATH lib_from_bin ${CMAKE_INSTALL_FULL_BINDIR} ${CMAKE_INSTALL_FULL_LIBDIR})
  set_target_properties(uss-cli PROPERTIES INSTALL_RPATH "$ORIGIN/${lib_from_bin}") # 解压到任何位置都能运行
endif()

include(CMakePackageConfigHelpers)
set(package_dir ${CMAKE_INSTALL_LIBDIR}/cmake/uss)
install(TARGETS uss EXPORT ussTargets)
install(TARGETS uss-cli)
install(FILES include/uss_core.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT ussTargets NAMESPACE uss:: DESTINATION ${package_dir})
configure_package_config_file(cmake/ussConfig.cmake.in ussConfig.cmake INSTALL_DESTINATION ${package_dir})
write_basic_package_version_file(ussConfigVersion.cmake COMPATIBILITY SameMinorVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/ussConfig.cmake ${CMAKE_CURRENT_BINARY_DIR}/ussConfigVersion.cmake DESTINATION ${package_dir})
# 都写成相对 uss.pc 自身的位置，解压到哪里都能用。
file(RELATIVE_PATH USS_PC_INCLUDEDIR ${CMAKE_INSTALL_FULL_LIBDIR}/pkgconfig ${CMAKE_INSTALL_FULL_INCLUDEDIR})
configure_file(cmake/uss.pc.in uss.pc @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/uss.pc DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)

if(USS_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
if(USS_FUZZ)
  enable_testing()
  add_subdirectory(tests/fuzz)
endif()
