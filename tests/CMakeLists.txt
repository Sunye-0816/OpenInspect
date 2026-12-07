add_executable(oi_core_tests core/test_main.cpp)
target_link_libraries(oi_core_tests PRIVATE oi::core)
if(OI_BUILD_PLUGINS)
  add_dependencies(oi_core_tests oi_plugin_example_threshold)
  target_compile_definitions(oi_core_tests PRIVATE
    OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
    OI_TEST_PLUGIN_DIR="$<TARGET_FILE_DIR:oi_plugin_example_threshold>")
endif()
add_test(NAME oi_core_tests COMMAND oi_core_tests)
