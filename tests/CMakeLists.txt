cmake_minimum_required(VERSION 3.25)
project(reprise_launcher_tests LANGUAGES CXX)
enable_testing()

add_executable(texture_upload_test texture_upload_test.cpp)
target_include_directories(texture_upload_test PRIVATE ../src/gpu ../src/engine)
target_compile_features(texture_upload_test PRIVATE cxx_std_20)
add_test(NAME texture_upload COMMAND texture_upload_test)

add_executable(prepare_content_test prepare_content_test.cpp ../src/installer/prepare_content.cpp)
target_include_directories(prepare_content_test PRIVATE ../src/installer)
target_compile_features(prepare_content_test PRIVATE cxx_std_23)

add_executable(pipeline_recipe_test pipeline_recipe_test.cpp)
target_include_directories(pipeline_recipe_test PRIVATE ../src/gpu)
target_compile_features(pipeline_recipe_test PRIVATE cxx_std_20)

add_test(NAME pipeline_recipe COMMAND pipeline_recipe_test)
add_test(NAME prepare_content COMMAND prepare_content_test)

find_package(Threads REQUIRED)
add_executable(renderer_timing_test renderer_timing_test.cpp)
target_include_directories(renderer_timing_test PRIVATE ../src/core)
target_compile_features(renderer_timing_test PRIVATE cxx_std_20)
target_link_libraries(renderer_timing_test PRIVATE Threads::Threads)
add_test(NAME renderer_timing COMMAND renderer_timing_test)
