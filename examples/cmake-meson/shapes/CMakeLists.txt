cmake_minimum_required(VERSION 3.20)
project(shapes LANGUAGES CXX)

add_library(shapes src/shapes.cpp)
target_include_directories(shapes PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_compile_features(shapes PUBLIC cxx_std_17)

add_executable(shapes-info src/info.cpp)
target_link_libraries(shapes-info PRIVATE shapes)

install(TARGETS shapes EXPORT shapes-targets)
install(TARGETS shapes-info)
install(DIRECTORY include/ DESTINATION include)

# A CMake package, so that other CMake projects find_package(shapes) and
# link shapes::shapes.
install(EXPORT shapes-targets NAMESPACE shapes:: DESTINATION lib/cmake/shapes
        FILE shapesConfig.cmake)
