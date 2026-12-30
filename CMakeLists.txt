cmake_minimum_required(VERSION 3.24)
project(featurehub_openfeature VERSION 0.1.0 LANGUAGES C CXX)

if(PROJECT_IS_TOP_LEVEL)
  set(CMAKE_CXX_STANDARD 17)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
  set(CMAKE_CXX_EXTENSIONS OFF)
  if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
  endif()
endif()

option(FEATUREHUB_LOCAL_YAML "Build the local YAML store and interceptor" ON)
option(FEATUREHUB_REDIS "Build the Redis store" ${PROJECT_IS_TOP_LEVEL})
option(FEATUREHUB_MEMCACHE "Build the Memcache store" ${PROJECT_IS_TOP_LEVEL})
option(FEATUREHUB_BUILD_TESTS "Build the tests" ${PROJECT_IS_TOP_LEVEL})
option(FEATUREHUB_BUILD_EXAMPLES "Build the examples" ${PROJECT_IS_TOP_LEVEL})
set(FEATUREHUB_SANITIZE "" CACHE STRING
    "Sanitizers to build with, such as address,undefined or thread")

if(FEATUREHUB_SANITIZE)
  add_compile_options(-fsanitize=${FEATUREHUB_SANITIZE} -fno-omit-frame-pointer)
  add_link_options(-fsanitize=${FEATUREHUB_SANITIZE})
endif()

include(cmake/dependencies.cmake)

add_library(featurehub_openfeature
  src/config.cc
  src/context.cc
  src/feature.cc
  src/feature_updater.cc
  src/hash.cc
  src/http.cc
  src/js.cc
  src/polling_transport.cc
  src/provider.cc
  src/regex.cc
  src/repository.cc
  src/semver.cc
  src/shared_store.cc
  src/sse.cc
  src/strategies.cc
  src/streaming_transport.cc)
add_library(featurehub::openfeature ALIAS featurehub_openfeature)
target_compile_features(featurehub_openfeature PUBLIC cxx_std_17)
target_include_directories(featurehub_openfeature
  PUBLIC include
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(featurehub_openfeature
  PUBLIC
    openfeature::sdk
    absl::status
    absl::statusor
    nlohmann_json::nlohmann_json
    Threads::Threads
  PRIVATE
    absl::strings
    absl::str_format
    absl::time
    CURL::libcurl
    featurehub_pcre2)

if(FEATUREHUB_LOCAL_YAML)
  add_library(featurehub_local_yaml src/local_yaml.cc)
  add_library(featurehub::local_yaml ALIAS featurehub_local_yaml)
  target_include_directories(featurehub_local_yaml
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(featurehub_local_yaml
    PUBLIC featurehub_openfeature
    PRIVATE absl::strings yaml-cpp::yaml-cpp)
endif()

if(FEATUREHUB_REDIS)
  add_library(featurehub_redis src/redis_store.cc)
  add_library(featurehub::redis ALIAS featurehub_redis)
  target_include_directories(featurehub_redis
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(featurehub_redis
    PUBLIC featurehub_openfeature
    PRIVATE absl::strings featurehub_hiredis)
endif()

if(FEATUREHUB_MEMCACHE)
  add_library(featurehub_memcache src/memcache_store.cc)
  add_library(featurehub::memcache ALIAS featurehub_memcache)
  target_include_directories(featurehub_memcache
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(featurehub_memcache
    PUBLIC featurehub_openfeature
    PRIVATE absl::strings)
endif()

if(PROJECT_IS_TOP_LEVEL)
  foreach(target featurehub_openfeature featurehub_local_yaml featurehub_redis
                 featurehub_memcache)
    if(TARGET ${target} AND NOT MSVC)
      target_compile_options(${target} PRIVATE -Wall -Wextra)
    endif()
  endforeach()
endif()

if(FEATUREHUB_BUILD_TESTS)
  enable_testing()
  add_subdirectory(test)
endif()
if(FEATUREHUB_BUILD_EXAMPLES)
  add_subdirectory(examples/todo-server)
endif()
