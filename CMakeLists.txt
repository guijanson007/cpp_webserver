cmake_minimum_required(VERSION 4.3)

project(webserver LANGUAGES CXX)

add_compile_options(-Wall -Wextra -Wpedantic)

option(WEBSERVER_SANITIZE "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(WEBSERVER_PROFILE "Profiling build: exactly -O2 -g -fno-omit-frame-pointer" OFF)

# WEB-19: the numbers in docs/PERFORMANCE.md come from this build. A build type would add its own
# flags (-DNDEBUG, -O3), and sanitizers would make every measurement meaningless.
if(WEBSERVER_PROFILE)
  if(WEBSERVER_SANITIZE)
    message(FATAL_ERROR "WEBSERVER_PROFILE and WEBSERVER_SANITIZE cannot be combined")
  endif()
  if(CMAKE_BUILD_TYPE)
    message(FATAL_ERROR "WEBSERVER_PROFILE sets its own flags: configure with -DCMAKE_BUILD_TYPE= (got '${CMAKE_BUILD_TYPE}')")
  endif()
  add_compile_options(-O2 -g -fno-omit-frame-pointer)
endif()

if(WEBSERVER_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
  add_link_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_subdirectory(common)
add_subdirectory(server)

enable_testing()
add_subdirectory(tests)
