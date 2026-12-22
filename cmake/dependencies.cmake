# Each dependency is used from the parent project or the system if it is there,
# and downloaded otherwise.
include(FetchContent)

find_package(Threads REQUIRED)
find_package(CURL 7.68 REQUIRED)

set(ABSL_PROPAGATE_CXX_STD ON)
set(ABSL_ENABLE_INSTALL ON)
FetchContent_Declare(absl
  URL https://github.com/abseil/abseil-cpp/archive/refs/tags/20250814.2.tar.gz
  SYSTEM FIND_PACKAGE_ARGS)
set(JSON_BuildTests OFF)
FetchContent_Declare(nlohmann_json
  URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
  SYSTEM FIND_PACKAGE_ARGS)
FetchContent_MakeAvailable(absl nlohmann_json)

# OpenFeature's C++ SDK is built with Bazel and has no CMakeLists.txt.
if(NOT TARGET openfeature::sdk)
  FetchContent_Declare(openfeature_cpp_sdk
    URL https://github.com/open-feature/cpp-sdk/archive/refs/tags/v0.1.5.tar.gz)
  FetchContent_MakeAvailable(openfeature_cpp_sdk)
  file(GLOB openfeature_sources CONFIGURE_DEPENDS
    ${openfeature_cpp_sdk_SOURCE_DIR}/openfeature/*.cpp
    ${openfeature_cpp_sdk_SOURCE_DIR}/openfeature/hooks/*.cpp
    ${openfeature_cpp_sdk_SOURCE_DIR}/openfeature/memory_provider/*.cpp)
  add_library(openfeature_cpp_sdk STATIC ${openfeature_sources})
  add_library(openfeature::sdk ALIAS openfeature_cpp_sdk)
  target_compile_features(openfeature_cpp_sdk PUBLIC cxx_std_17)
  target_include_directories(openfeature_cpp_sdk SYSTEM
    PUBLIC ${openfeature_cpp_sdk_SOURCE_DIR})
  target_link_libraries(openfeature_cpp_sdk PUBLIC
    absl::status absl::statusor absl::strings absl::time absl::log
    Threads::Threads)
endif()

# PCRE2 over 16-bit characters, as JavaScript's regular expressions are.
add_library(featurehub_pcre2 INTERFACE)
find_path(FEATUREHUB_PCRE2_INCLUDE_DIR pcre2.h)
find_library(FEATUREHUB_PCRE2_LIBRARY pcre2-16)
if(FEATUREHUB_PCRE2_INCLUDE_DIR AND FEATUREHUB_PCRE2_LIBRARY)
  target_include_directories(featurehub_pcre2 SYSTEM
    INTERFACE ${FEATUREHUB_PCRE2_INCLUDE_DIR})
  target_link_libraries(featurehub_pcre2 INTERFACE ${FEATUREHUB_PCRE2_LIBRARY})
else()
  set(PCRE2_BUILD_PCRE2_8 OFF)
  set(PCRE2_BUILD_PCRE2_16 ON)
  set(PCRE2_BUILD_PCRE2GREP OFF)
  set(PCRE2_BUILD_TESTS OFF)
  FetchContent_Declare(pcre2
    URL https://github.com/PCRE2Project/pcre2/releases/download/pcre2-10.47/pcre2-10.47.tar.gz)
  FetchContent_MakeAvailable(pcre2)
  target_link_libraries(featurehub_pcre2 INTERFACE pcre2-16-static)
endif()

if(FEATUREHUB_LOCAL_YAML)
  set(YAML_CPP_BUILD_TOOLS OFF)
  set(YAML_CPP_BUILD_TESTS OFF)
  FetchContent_Declare(yaml-cpp
    URL https://github.com/jbeder/yaml-cpp/archive/refs/tags/yaml-cpp-0.9.0.tar.gz
    SYSTEM FIND_PACKAGE_ARGS)
  FetchContent_MakeAvailable(yaml-cpp)
endif()

if(FEATUREHUB_REDIS)
  add_library(featurehub_hiredis INTERFACE)
  find_package(hiredis CONFIG QUIET)
  if(TARGET hiredis::hiredis)
    target_link_libraries(featurehub_hiredis INTERFACE hiredis::hiredis)
  else()
    # A function, to keep these settings from other projects.
    function(featurehub_fetch_hiredis)
      # Without it hiredis's options ignore the variables.
      set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
      set(DISABLE_TESTS ON)
      set(ENABLE_SSL OFF)
      set(BUILD_SHARED_LIBS OFF)
      # Its headers are included as <hiredis/hiredis.h>, as when installed.
      set(parent ${FETCHCONTENT_BASE_DIR}/featurehub_hiredis)
      FetchContent_Declare(hiredis
        URL https://github.com/redis/hiredis/archive/refs/tags/v1.3.0.tar.gz
        SOURCE_DIR ${parent}/hiredis)
      FetchContent_MakeAvailable(hiredis)
      target_include_directories(featurehub_hiredis SYSTEM INTERFACE ${parent})
      target_link_libraries(featurehub_hiredis INTERFACE hiredis)
    endfunction()
    featurehub_fetch_hiredis()
  endif()
endif()

if(FEATUREHUB_BUILD_TESTS)
  set(INSTALL_GTEST OFF)
  FetchContent_Declare(googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.17.0.tar.gz
    SYSTEM FIND_PACKAGE_ARGS NAMES GTest)
  FetchContent_MakeAvailable(googletest)
endif()

if(FEATUREHUB_BUILD_EXAMPLES)
  set(HTTPLIB_USE_OPENSSL_IF_AVAILABLE OFF)
  set(HTTPLIB_USE_BROTLI_IF_AVAILABLE OFF)
  set(HTTPLIB_USE_ZSTD_IF_AVAILABLE OFF)
  set(HTTPLIB_USE_ZLIB_IF_AVAILABLE OFF)
  FetchContent_Declare(httplib
    URL https://github.com/yhirose/cpp-httplib/archive/refs/tags/v0.72.0.tar.gz
    SYSTEM FIND_PACKAGE_ARGS)
  FetchContent_MakeAvailable(httplib)
endif()
