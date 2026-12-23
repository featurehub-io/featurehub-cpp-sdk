include(GoogleTest)

add_executable(featurehub_test
  config_test.cc
  context_change_test.cc
  context_test.cc
  feature_updater_test.cc
  golden_fixture_test.cc
  js_test.cc
  polling_test.cc
  provider_test.cc
  regex_semver_test.cc
  repository_test.cc
  request_urls_test.cc
  strategies_test.cc
  streaming_test.cc
  test_server.cc)
target_include_directories(featurehub_test PRIVATE ${PROJECT_SOURCE_DIR})
target_compile_definitions(featurehub_test PRIVATE
  FEATUREHUB_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
target_link_libraries(featurehub_test PRIVATE
  featurehub_openfeature absl::strings absl::time CURL::libcurl GTest::gmock
  GTest::gtest_main)
if(FEATUREHUB_LOCAL_YAML)
  target_sources(featurehub_test PRIVATE local_yaml_test.cc)
  target_link_libraries(featurehub_test PRIVATE featurehub_local_yaml)
endif()
gtest_discover_tests(featurehub_test PROPERTIES TIMEOUT 60)
