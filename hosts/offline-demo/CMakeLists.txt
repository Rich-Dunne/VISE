add_executable(vise_offline_demo main.cpp)
target_link_libraries(vise_offline_demo PRIVATE vise::offline_core vise_luau_host_api)
set_target_properties(vise_offline_demo PROPERTIES OUTPUT_NAME "vise-offline-demo")
if(MSVC)
    target_compile_options(vise_offline_demo PRIVATE /W4 /permissive- /utf-8)
elseif(MINGW)
    target_link_options(vise_offline_demo PRIVATE -municode)
endif()
# The demo loads the plugin from its own folder, so put a copy there in the build tree too.
if(TARGET vise_luau_plugin)
    add_dependencies(vise_offline_demo vise_luau_plugin)
    add_custom_command(TARGET vise_offline_demo POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "$<TARGET_FILE:vise_luau_plugin>" "$<TARGET_FILE_DIR:vise_offline_demo>"
        VERBATIM)
endif()
add_executable(vise_sdk_host sdk_host.cpp)
target_link_libraries(vise_sdk_host PRIVATE vise::offline_core)
set_target_properties(vise_sdk_host PROPERTIES OUTPUT_NAME "vise-sdk-host")
if(MSVC)
    target_compile_options(vise_sdk_host PRIVATE /W4 /permissive- /utf-8)
elseif(MINGW)
    target_link_options(vise_sdk_host PRIVATE -municode)
endif()
install(TARGETS vise_offline_demo vise_sdk_host RUNTIME DESTINATION bin)
install(FILES original.luau edited.luau DESTINATION examples/demo)
install(FILES reminder.luau DESTINATION examples/starter)

if(BUILD_TESTING AND TARGET vise_luau_plugin)
    add_test(
        NAME vise.offline.demo.watch_commands
        COMMAND "${CMAKE_COMMAND}"
            "-DDEMO_EXE=$<TARGET_FILE:vise_offline_demo>"
            "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/watch_commands"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_watch_commands.cmake"
    )
    set_tests_properties(vise.offline.demo.watch_commands PROPERTIES TIMEOUT 15)
endif()

if(BUILD_TESTING AND
   TARGET vise_missing_export_fixture AND
   TARGET vise_incompatible_abi_fixture AND
   TARGET vise_incompatible_minor_fixture)
    add_test(
        NAME vise.offline.sdk_host.missing_export
        COMMAND "${CMAKE_COMMAND}"
            "-DHOST_EXE=$<TARGET_FILE:vise_sdk_host>"
            "-DPLUGIN_PATH=$<TARGET_FILE:vise_missing_export_fixture>"
            "-DEXPECTED_REGEX=VISE SDK host: plugin 'missing-export\\.asi' is missing required export 'vise_plugin_init'"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_sdk_host_diagnostic.cmake"
    )
    add_test(
        NAME vise.offline.sdk_host.incompatible_abi
        COMMAND "${CMAKE_COMMAND}"
            "-DHOST_EXE=$<TARGET_FILE:vise_sdk_host>"
            "-DPLUGIN_PATH=$<TARGET_FILE:vise_incompatible_abi_fixture>"
            "-DEXPECTED_REGEX=VISE SDK host: plugin 'incompatible-abi\\.asi' declared incompatible ABI 2\\.0 \\(host ABI is 1\\.7. ABI major version must match 1\\)"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_sdk_host_diagnostic.cmake"
    )
    add_test(
        NAME vise.offline.sdk_host.incompatible_minor
        COMMAND "${CMAKE_COMMAND}"
            "-DHOST_EXE=$<TARGET_FILE:vise_sdk_host>"
            "-DPLUGIN_PATH=$<TARGET_FILE:vise_incompatible_minor_fixture>"
            "-DEXPECTED_REGEX=VISE SDK host: plugin 'incompatible-minor\\.asi' declared incompatible ABI 1\\.8 \\(host ABI is 1\\.7. plugin requires host ABI minor >= 8\\)"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_sdk_host_diagnostic.cmake"
    )
    set_tests_properties(
        vise.offline.sdk_host.missing_export
        vise.offline.sdk_host.incompatible_abi
        vise.offline.sdk_host.incompatible_minor
        PROPERTIES TIMEOUT 15
    )
endif()
