function(console_target target)
    target_link_libraries(${target} PRIVATE vise::sdk_cpp)
    target_include_directories(${target} PRIVATE src)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endfunction()

# Compile the portable map parser without pulling the runtime into the ASI.
add_library(vise_console_engine STATIC
    src/console_engine.cpp
    "${PROJECT_SOURCE_DIR}/core/src/native_registry.cpp")
target_include_directories(vise_console_engine PRIVATE "${PROJECT_SOURCE_DIR}/core/include")
set_target_properties(vise_console_engine PROPERTIES POSITION_INDEPENDENT_CODE ON)
console_target(vise_console_engine)

if(VISE_BUILD_PLUGINS)
    add_library(vise_console_asi SHARED src/plugin.cpp src/input_hold.cpp)
    console_target(vise_console_asi)
    target_link_libraries(vise_console_asi PRIVATE vise_console_engine)
    set_target_properties(vise_console_asi PROPERTIES PREFIX "" OUTPUT_NAME "vise-console" SUFFIX ".asi")
endif()

if(BUILD_TESTING)
    add_executable(vise_console_tests tests/console_tests.cpp src/plugin.cpp src/input_hold.cpp)
    console_target(vise_console_tests)
    target_link_libraries(vise_console_tests PRIVATE vise_console_engine)
    add_test(NAME vise.offline.console_unit COMMAND vise_console_tests
        "${PROJECT_SOURCE_DIR}/profiles/1.0.2.1.json")
endif()
