# Compatibility within one major (docs/mechanisms/compatibility.md), included from the top-level
# CMakeLists.txt with the other test/compat/*.cmake files.
set(compat_dir "${CMAKE_CURRENT_SOURCE_DIR}/test/compat")
add_executable(compat_test "${compat_dir}/compat_test.cc")
target_link_libraries(compat_test PRIVATE strata::placement)
target_compile_definitions(compat_test PRIVATE STRATA_COMPAT_FIXTURES="${compat_dir}/fixtures")
foreach(case t1 t2-records t2-segment t2-log writers)
  add_test(NAME compat_${case} COMMAND compat_test ${case})
endforeach()
add_executable(compat_root_fence_test "${compat_dir}/root_fence_test.cc")
target_link_libraries(compat_root_fence_test PRIVATE strata::placement)
foreach(seed 1 2 3)
  add_test(NAME compat_root_fence_${seed} COMMAND compat_root_fence_test ${seed})
endforeach()
