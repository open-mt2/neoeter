# src/neoeter_platform_base/tests/CMakeLists.txt

set(TEST_TARGETS
    test_bench_mode
    test_tea
    test_crc32
    test_lzo
    test_file
    test_stl
    test_timer
    test_poly
    test_crc32_vectors
    test_lzo_invariants
    test_tea_invariants
    test_image_loader
    test_render_seam
    test_shader_source
    test_compat_image_decode
    test_platform_port
    test_version
)

foreach(TEST_NAME ${TEST_TARGETS})
    add_executable(${TEST_NAME} ${TEST_NAME}.cpp)
    target_link_libraries(${TEST_NAME} PRIVATE neoeter_platform_base)
    target_include_directories(${TEST_NAME} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    # Asserts must stay active in every build type.
    target_compile_options(${TEST_NAME} PRIVATE $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
    add_test(NAME ${TEST_NAME} COMMAND ${TEST_NAME})
endforeach()

target_compile_definitions(test_version PRIVATE NEOETER_VERSION_STRING="${_NEOETER_BASE_VERSION}")

# Installed/relocated shader layout regression: only meaningful when the
# repository root install rules (cmake/NeoeterInstall.cmake, component
# "shaders") are part of the configure; skipped for a standalone
# platform/base build.
if(EXISTS "${CMAKE_SOURCE_DIR}/cmake/NeoeterInstall.cmake")
    add_executable(test_shader_source_installed_probe
        shader_installed_probe.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/../ShaderSource.cpp
    )
    target_include_directories(test_shader_source_installed_probe PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${NEOETER_INCLUDE_DIR}
    )
    # No compile-time source-tree fallback: a missing packaged payload must fail.
    target_compile_definitions(test_shader_source_installed_probe PRIVATE
        NEOETER_DISABLE_SOURCE_SHADER_DIR
    )
    target_compile_options(test_shader_source_installed_probe PRIVATE
        $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>
    )
    add_test(NAME test_shader_source_installed
        COMMAND ${CMAKE_COMMAND}
            -DNEOETER_BUILD_DIR=${CMAKE_BINARY_DIR}
            -DNEOETER_PROBE=$<TARGET_FILE:test_shader_source_installed_probe>
            -DNEOETER_WORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/shader_installed_test
            -DNEOETER_EXE_SUFFIX=${CMAKE_EXECUTABLE_SUFFIX}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/run_shader_installed_test.cmake
    )
endif()
