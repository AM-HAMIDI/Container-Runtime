add_library(unity STATIC ${CMAKE_SOURCE_DIR}/unity/unity.c)
target_include_directories(unity PUBLIC ${CMAKE_SOURCE_DIR}/unity)

# Unit tests: need neither root nor a container
foreach(test_name cli_test config_parser_test verifier_test cgroups_test)
    add_executable(${test_name} ${test_name}.c)
    target_link_libraries(${test_name} PRIVATE runtime unity)
    add_test(NAME ${test_name} COMMAND ${test_name})
endforeach()
target_compile_definitions(config_parser_test PRIVATE EXAMPLE_CONFIG="${CMAKE_SOURCE_DIR}/examples/config.json")

# Run real containers; skipped unless run as root
foreach(group isolation filesystem process cgroups userns lifecycle terminal concurrency hooks errors manager network)
    add_test(NAME integration_${group}
             COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/integration_test.sh $<TARGET_FILE:${PROJECT_NAME}> ${group})
    set_tests_properties(integration_${group} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
endforeach()
