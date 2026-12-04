cmake_minimum_required(VERSION 3.20)
project(ring LANGUAGES CXX)

# The package the task shapes installs, found on CMAKE_PREFIX_PATH.
find_package(shapes CONFIG REQUIRED)

add_executable(ring main.cpp)
target_link_libraries(ring PRIVATE shapes::shapes)

install(TARGETS ring)
