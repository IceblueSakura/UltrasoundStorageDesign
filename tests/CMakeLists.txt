# 测试直接编译核心源码，以便使用读写注入点和内部类型。
add_library(uss_testing STATIC)
foreach(source IN LISTS USS_SOURCES)
  target_sources(uss_testing PRIVATE ${CMAKE_SOURCE_DIR}/${source})
endforeach()
uss_configure(uss_testing)
target_include_directories(uss_testing PUBLIC ${CMAKE_SOURCE_DIR}/src/core)
target_link_libraries(uss_testing PUBLIC uss_deps)
target_compile_definitions(uss_testing PUBLIC USS_TESTING USS_STATIC)

add_executable(uss_core_tests
  core/main.cpp
  core/allocation.cpp
  core/codec_test.cpp
  core/definition_test.cpp
  core/directory_test.cpp
  core/roundtrip_test.cpp
  core/raster_test.cpp
  core/failure_test.cpp
  core/corruption_test.cpp
  core/hostile_test.cpp)
target_link_libraries(uss_core_tests PRIVATE uss_testing doctest::doctest)

# 每个测试套件单独登记，便于并行。
foreach(suite codec definition directory roundtrip live raster failure powerloss corruption hostile)
  add_test(NAME core.${suite} COMMAND uss_core_tests --test-suite=${suite} --no-skipped-summary)
endforeach()

# 公开头文件能被 C11 编译，且共享库可独立完成一次写读。
add_executable(uss_c_smoke core/c_smoke.c)
target_link_libraries(uss_c_smoke PRIVATE uss)
add_test(NAME c_api.smoke COMMAND uss_c_smoke ${CMAKE_CURRENT_BINARY_DIR}/c_smoke.uss)

if(UNIX AND NOT USS_SANITIZE)
  add_library(uss_close_fail_shim SHARED core/close_fail_shim.c)
  target_link_libraries(uss_close_fail_shim PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME c_api.close_fail COMMAND uss_c_smoke --close-fail ${CMAKE_CURRENT_BINARY_DIR}/c_close_fail)
  set_tests_properties(c_api.close_fail PROPERTIES ENVIRONMENT "LD_PRELOAD=$<TARGET_FILE:uss_close_fail_shim>;USS_TEST_CLOSE_FAIL_BY_SUFFIX=1")
endif()

# 跨进程：边写边读，以及随机强制结束写进程；后者按种子分成几份并行。
add_executable(uss_process_test core/process_test.cpp)
target_link_libraries(uss_process_test PRIVATE uss)
add_test(NAME process.live COMMAND uss_process_test live ${CMAKE_CURRENT_BINARY_DIR}/live.uss)
foreach(seed 1 2 3 4)
  add_test(NAME process.kill${seed} COMMAND uss_process_test kill ${CMAKE_CURRENT_BINARY_DIR}/kill${seed}.uss 40 ${seed})
endforeach()

# 独立参考实现：自检、与本库互读、命令行退出码。脚本自带内存上限，见 tools/memlimit.py。
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  execute_process(COMMAND ${Python3_EXECUTABLE} -c "import numpy, lz4.block, zstandard, xxhash, resource"
    RESULT_VARIABLE missing OUTPUT_QUIET ERROR_QUIET)
endif()
if(Python3_FOUND AND missing EQUAL 0 AND NOT USS_SANITIZE) # Python 进程有地址空间上限，装不下带内存检查的库
  set(has_reference ON)
else()
  set(has_reference OFF)
endif()
option(USS_REFERENCE_TESTS "运行独立参考实现的测试，需要 Python 及 numpy、lz4、zstandard、xxhash" ${has_reference})
if(USS_REFERENCE_TESTS)
  set(reference ${CMAKE_COMMAND} -E env PYTHONDONTWRITEBYTECODE=1 ${Python3_EXECUTABLE})
  foreach(case fixtures partial_reads tiling head_and_seal rasters definitions corruption declared_counts random_flips random_metadata)
    add_test(NAME reference.self.${case} COMMAND ${reference} ${CMAKE_SOURCE_DIR}/tools/test_ref.py ${case})
  endforeach()
  foreach(part samples definitions cli)
    add_test(NAME reference.cross.${part} COMMAND ${reference} ${CMAKE_SOURCE_DIR}/tools/cross_check.py $<TARGET_FILE:uss> ${part})
  endforeach()
  foreach(part written mutations)
    foreach(seed 1 2 3)
      add_test(NAME reference.cross.${part}${seed} COMMAND ${reference} ${CMAKE_SOURCE_DIR}/tools/cross_check.py $<TARGET_FILE:uss> ${part} ${seed})
    endforeach()
  endforeach()
else()
  message(WARNING "没有运行参考实现测试所需的 Python 模块，跳过 reference.*")
endif()

get_property(all_tests DIRECTORY PROPERTY TESTS)
set_tests_properties(${all_tests} PROPERTIES TIMEOUT 120)

# .NET 绑定：先编译，再按用例逐个运行。net48 的产物在 Linux 上用 Mono 运行。首次编译需要联网取 NuGet 包。
find_program(DOTNET dotnet)
find_program(MONO mono)
if(DOTNET AND NOT CMAKE_CROSSCOMPILING)
  set(has_dotnet ON)
else()
  set(has_dotnet OFF)
endif()
option(USS_DOTNET_TESTS "编译并运行 .NET 绑定的测试，需要 .NET 10 SDK" ${has_dotnet})
if(USS_DOTNET_TESTS)
  set(dotnet_out ${CMAKE_BINARY_DIR}/dotnet)
  set(dotnet_bin ${dotnet_out}/bin/Uss.Core.Tests/release_)
  add_test(NAME dotnet.build COMMAND ${DOTNET} build
    ${CMAKE_SOURCE_DIR}/bindings/dotnet/Uss.Core.Tests/Uss.Core.Tests.csproj -c Release --artifacts-path ${dotnet_out} --disable-build-servers)
  set_tests_properties(dotnet.build PROPERTIES FIXTURES_SETUP dotnet TIMEOUT 600 ENVIRONMENT "DOTNET_CLI_TELEMETRY_OPTOUT=1;DOTNET_NOLOGO=1")
  set(run_net10.0 ${DOTNET} ${dotnet_bin}net10.0/Uss.Core.Tests.dll)
  if(WIN32)
    set(run_net48 ${dotnet_bin}net48/Uss.Core.Tests.exe)
    set(library_path PATH)
  else()
    set(run_net48 ${MONO} ${dotnet_bin}net48/Uss.Core.Tests.exe)
    set(library_path LD_LIBRARY_PATH)
  endif()
  set(frameworks net10.0 net48)
  if(NOT WIN32 AND NOT MONO)
    list(REMOVE_ITEM frameworks net48)
    message(WARNING "没有 Mono，跳过 dotnet.net48.*")
  endif()
  foreach(framework IN LISTS frameworks)
    foreach(case roundtrip pointers live failure recovery salvage sidecar verify fixtures arguments)
      set(name dotnet.${framework}.${case})
      add_test(NAME ${name} COMMAND ${run_${framework}} ${CMAKE_CURRENT_SOURCE_DIR}/fixtures ${case})
      set_tests_properties(${name} PROPERTIES FIXTURES_REQUIRED dotnet TIMEOUT 120
        ENVIRONMENT_MODIFICATION "${library_path}=path_list_prepend:$<TARGET_FILE_DIR:uss>")
    endforeach()
    if(UNIX AND NOT USS_SANITIZE)
      set(close_name dotnet.${framework}.close_failure)
      add_test(NAME ${close_name} COMMAND ${run_${framework}} ${CMAKE_CURRENT_SOURCE_DIR}/fixtures close_failure)
      set_tests_properties(${close_name} PROPERTIES FIXTURES_REQUIRED dotnet TIMEOUT 120
        ENVIRONMENT "LD_PRELOAD=$<TARGET_FILE:uss_close_fail_shim>;USS_TEST_CLOSE_FAIL_BY_SUFFIX=1"
        ENVIRONMENT_MODIFICATION "${library_path}=path_list_prepend:$<TARGET_FILE_DIR:uss>")
    endif()
  endforeach()
endif()

add_executable(uss_bench core/bench.cpp)
target_link_libraries(uss_bench PRIVATE uss)
