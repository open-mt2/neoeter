add_executable(test_eterlib
    test_eterlib.cpp
)

target_link_libraries(test_eterlib
    PRIVATE
        neoeter_render
)

add_test(NAME EterLib_SmokeTests COMMAND test_eterlib)

foreach(TEST_NAME test_grpmath test_detector test_jpeg test_input test_ime test_shader_stats test_debug_rows)
    add_executable(${TEST_NAME} ${TEST_NAME}.cpp)
    target_link_libraries(${TEST_NAME} PRIVATE neoeter_render)
    add_test(NAME ${TEST_NAME} COMMAND ${TEST_NAME})
endforeach()

# The font seam is FreeType-backed on the platforms that ship it; the Windows
# backend is compile-checked with the engine.
if(UNIX)
    add_executable(test_font_rasterizer test_font_rasterizer.cpp)
    target_link_libraries(test_font_rasterizer PRIVATE neoeter_render)
    target_include_directories(test_font_rasterizer PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/..
    )
    target_compile_options(test_font_rasterizer PRIVATE $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
    add_test(NAME test_font_rasterizer COMMAND test_font_rasterizer)
endif()

# TA.1: shared test helpers and always-on asserts (tests/support/TestAssert.h)
foreach(_test_target test_eterlib test_grpmath test_detector test_jpeg test_input test_ime test_shader_stats test_debug_rows)
    target_include_directories(${_test_target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_options(${_test_target} PRIVATE $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
endforeach()

# TA.4: headless renderer goldens.
#
# The scenes render through the real CGraphicDevice on a D3D9-compatibility
# façade. EGL's surfaceless platform + Mesa llvmpipe gives that pipeline an
# offscreen FBO without Xvfb, a window or a GPU, so `ctest` stays headless.
# The test is Linux-only: the EGL/GLX compatibility path does not exist on the
# Windows target yet.
if(UNIX)
    find_package(OpenGL QUIET COMPONENTS EGL)
    find_package(ZLIB QUIET)
    if(NEOETER_RENDERER STREQUAL "VK")
        find_package(Vulkan REQUIRED)
        set(_GOLDEN_SOURCES render_golden.cpp support/OffscreenVK.cpp support/Png.cpp)
        set(_OFFSCREEN_SOURCE support/OffscreenVK.cpp)
        set(_GOLDEN_GL_LIBS Vulkan::Vulkan)
        set(_GOLDEN_READY TRUE)
    elseif(NEOETER_RENDERER STREQUAL "GLES")
        find_library(GLESV2_LIBRARY NAMES GLESv2 REQUIRED)
        set(_GOLDEN_SOURCES render_golden.cpp support/OffscreenGL.cpp support/Png.cpp)
        set(_OFFSCREEN_SOURCE support/OffscreenGL.cpp)
        set(_GOLDEN_GL_LIBS ${GLESV2_LIBRARY} OpenGL::EGL)
        if(TARGET OpenGL::EGL)
            set(_GOLDEN_READY TRUE)
        else()
            set(_GOLDEN_READY FALSE)
        endif()
    else()
        set(_GOLDEN_SOURCES render_golden.cpp support/OffscreenGL.cpp support/Png.cpp)
        set(_OFFSCREEN_SOURCE support/OffscreenGL.cpp)
        set(_GOLDEN_GL_LIBS OpenGL::GL OpenGL::EGL)
        if(TARGET OpenGL::GL AND TARGET OpenGL::EGL)
            set(_GOLDEN_READY TRUE)
        else()
            set(_GOLDEN_READY FALSE)
        endif()
    endif()

    if(_GOLDEN_READY AND ZLIB_FOUND)
        add_executable(test_render_golden
            ${_GOLDEN_SOURCES}
        )

        target_link_libraries(test_render_golden
            PRIVATE
                neoeter_render
                ${_GOLDEN_GL_LIBS}
                ZLIB::ZLIB
        )

        target_include_directories(test_render_golden PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_compile_definitions(test_render_golden
            PRIVATE
                RENDER_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/golden/render"
                RENDER_DEFAULT_OUTPUT_DIR="${CMAKE_CURRENT_BINARY_DIR}/render-output"
        )
        target_compile_options(test_render_golden
            PRIVATE $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)

        add_test(NAME render_golden COMMAND test_render_golden)

        # Capability honesty: same offscreen harness, no rendering.
        add_executable(test_render_caps test_render_caps.cpp ${_OFFSCREEN_SOURCE})
        target_link_libraries(test_render_caps PRIVATE neoeter_render ${_GOLDEN_GL_LIBS})
        target_include_directories(test_render_caps PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_compile_options(test_render_caps PRIVATE $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
        add_test(NAME render_caps COMMAND test_render_caps)

        # Per-frame ring capacity: record-only 10,000-draw frame.
        add_executable(test_render_capacity test_render_capacity.cpp ${_OFFSCREEN_SOURCE})
        target_link_libraries(test_render_capacity PRIVATE neoeter_render ${_GOLDEN_GL_LIBS})
        target_include_directories(test_render_capacity PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_compile_options(test_render_capacity PRIVATE $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
        add_test(NAME render_capacity COMMAND test_render_capacity)

        # Leftover state pins and the pipeline key matrix: stages
        # 2-7 ignored, COLORVERTEX inert, D3DTA aliases, PSIZE skip, and one
        # single-field state variation per pipeline key field.
        add_executable(test_render_pins test_render_pins.cpp support/Png.cpp ${_OFFSCREEN_SOURCE})
        target_link_libraries(test_render_pins PRIVATE neoeter_render ${_GOLDEN_GL_LIBS} ZLIB::ZLIB)
        target_include_directories(test_render_pins PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_compile_options(test_render_pins PRIVATE $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
        add_test(NAME render_pins COMMAND test_render_pins)
        # Descriptor-pool churn: 1,200 texture generations across 30
        # frames, beyond the 1,024/2,048 descriptor budget.
        add_executable(test_render_churn test_render_churn.cpp support/Png.cpp ${_OFFSCREEN_SOURCE})
        target_link_libraries(test_render_churn PRIVATE neoeter_render ${_GOLDEN_GL_LIBS} ZLIB::ZLIB)
        target_include_directories(test_render_churn PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_compile_options(test_render_churn PRIVATE $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
        add_test(NAME render_churn COMMAND test_render_churn)
        # Target-state split and failure propagation.
        add_executable(test_render_targets test_render_targets.cpp support/Png.cpp ${_OFFSCREEN_SOURCE})
        target_link_libraries(test_render_targets PRIVATE neoeter_render ${_GOLDEN_GL_LIBS} ZLIB::ZLIB)
        target_include_directories(test_render_targets PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_compile_options(test_render_targets PRIVATE $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
        add_test(NAME render_targets COMMAND test_render_targets)
        # Alpha test comparison-domain probe: 8-bit alpha domain boundaries and the
        # binary32 drift case.
        add_executable(test_alpha_ref_probe test_alpha_ref_probe.cpp support/Png.cpp ${_OFFSCREEN_SOURCE})
        target_link_libraries(test_alpha_ref_probe PRIVATE neoeter_render ${_GOLDEN_GL_LIBS} ZLIB::ZLIB)
        target_include_directories(test_alpha_ref_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_compile_options(test_alpha_ref_probe PRIVATE $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
        add_test(NAME alpha_ref_probe COMMAND test_alpha_ref_probe)
        if(NEOETER_RENDERER STREQUAL "VK")
            # Pin the software Vulkan device (lavapipe) for the golden baseline.
            set_tests_properties(render_golden PROPERTIES
                ENVIRONMENT "VK_LOADER_DRIVERS_SELECT=lvp_icd*;LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe"
                TIMEOUT 180
            )
            # Same scenes under the Khronos validation layer: any validation
            # message fails the test (skipped when the layer is not installed).
            add_test(NAME render_golden_validation
                COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_validation.sh $<TARGET_FILE:test_render_golden>
            )
            set_tests_properties(render_golden_validation PROPERTIES
                ENVIRONMENT "VK_LOADER_DRIVERS_SELECT=lvp_icd*;LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe"
                TIMEOUT 300 SKIP_RETURN_CODE 77
            )
            # Capability honesty on the pinned software device.
            set_tests_properties(render_caps PROPERTIES
                ENVIRONMENT "VK_LOADER_DRIVERS_SELECT=lvp_icd*;LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe"
                TIMEOUT 60
            )
            set_tests_properties(render_capacity PROPERTIES
                ENVIRONMENT "VK_LOADER_DRIVERS_SELECT=lvp_icd*;LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe"
                TIMEOUT 120
            )
            set_tests_properties(render_pins PROPERTIES
                ENVIRONMENT "VK_LOADER_DRIVERS_SELECT=lvp_icd*;LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe"
                TIMEOUT 120
            )
            set_tests_properties(render_churn PROPERTIES
                ENVIRONMENT "VK_LOADER_DRIVERS_SELECT=lvp_icd*;LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe;OPENMT2_VK_DESC_POOL_SETS=32"
                TIMEOUT 180
            )
            set_tests_properties(render_targets PROPERTIES
                ENVIRONMENT "VK_LOADER_DRIVERS_SELECT=lvp_icd*;LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe"
                TIMEOUT 120
            )
            set_tests_properties(alpha_ref_probe PROPERTIES
                ENVIRONMENT "VK_LOADER_DRIVERS_SELECT=lvp_icd*;LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe"
                TIMEOUT 60
            )
            # Frame-safety fault witnesses (one process per fault).
            foreach(_fault drain_wait present_wait acquire_out_of_date acquire_fail acquire_real_fail acquire_retry_fail record_fail recreate_fail onetime_wait upload_wait upload_wait_lost upload_wait_unproven finalize_wait destroy_idle_fail destroy_idle_lost)
                add_test(NAME vulkan_fault_${_fault}
                         COMMAND test_vulkan_present --fault ${_fault})
                set_tests_properties(vulkan_fault_${_fault} PROPERTIES
                    ENVIRONMENT "VK_LOADER_DRIVERS_SELECT=lvp_icd*;LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe;SDL_VIDEODRIVER=x11"
                    TIMEOUT 120
                )
            endforeach()
            # Same churn under the validation layer: the descriptor pool budget
            # (32 sets) must be recycled without any VUID (skipped without the layer).
            add_test(NAME render_churn_validation
                COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_validation.sh $<TARGET_FILE:test_render_churn>
            )
            set_tests_properties(render_churn_validation PROPERTIES
                ENVIRONMENT "VK_LOADER_DRIVERS_SELECT=lvp_icd*;LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe;OPENMT2_VK_DESC_POOL_SETS=32"
                TIMEOUT 240 SKIP_RETURN_CODE 77
            )
            # Headless churn without per-frame capture: 3 frames x
            # 40 draws, 32-set budget, retired pools must be flushed at the
            # next BeginFrame idle point; MAX_LIVE=1 turns accumulated retired
            # pools into a pool-creation refusal.
            add_test(NAME render_churn_headless COMMAND test_render_churn --headless)
            set_tests_properties(render_churn_headless PROPERTIES
                ENVIRONMENT "VK_LOADER_DRIVERS_SELECT=lvp_icd*;LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe;OPENMT2_VK_DESC_POOL_SETS=32;OPENMT2_VK_DESC_POOL_MAX_LIVE=1;OPENMT2_VK_DESC_POOL_ACCOUNT=1"
                TIMEOUT 180
            )
            add_test(NAME render_churn_headless_validation
                COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_validation.sh $<TARGET_FILE:test_render_churn> --headless
            )
            set_tests_properties(render_churn_headless_validation PROPERTIES
                ENVIRONMENT "VK_LOADER_DRIVERS_SELECT=lvp_icd*;LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe;OPENMT2_VK_DESC_POOL_SETS=32;OPENMT2_VK_DESC_POOL_MAX_LIVE=1;OPENMT2_VK_DESC_POOL_ACCOUNT=1"
                TIMEOUT 240 SKIP_RETURN_CODE 77
            )
            # Swapchain presentation smoke test (hidden SDL window + VkSurfaceKHR).
            add_executable(test_vulkan_present test_vulkan_present.cpp)
            target_link_libraries(test_vulkan_present PRIVATE neoeter_render Vulkan::Vulkan SDL2::SDL2)
            target_include_directories(test_vulkan_present PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
            target_compile_options(test_vulkan_present PRIVATE $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
            add_test(NAME vulkan_present COMMAND test_vulkan_present)
            set_tests_properties(vulkan_present PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
            add_test(NAME vulkan_present_validation
                COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_validation.sh $<TARGET_FILE:test_vulkan_present>)
            set_tests_properties(vulkan_present_validation PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77)
            # Resize mid-run: the swapchain must be recreated at the new extent.
            add_test(NAME vulkan_present_resize COMMAND test_vulkan_present --resize)
            set_tests_properties(vulkan_present_resize PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
            # Resize/reacquire and same-layout reopen under validation.
            add_test(NAME vulkan_present_resize_validation
                COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_validation.sh $<TARGET_FILE:test_vulkan_present> --resize)
            set_tests_properties(vulkan_present_resize_validation PROPERTIES TIMEOUT 240 SKIP_RETURN_CODE 77)
        else()
            set_tests_properties(render_golden PROPERTIES
                ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe"
                TIMEOUT 180
            )
            add_test(NAME render_churn_headless COMMAND test_render_churn --headless)
            set_tests_properties(render_caps render_capacity render_pins render_churn render_churn_headless PROPERTIES
                ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe"
            )
            set_tests_properties(render_targets PROPERTIES
                ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe"
                TIMEOUT 120
            )
            set_tests_properties(alpha_ref_probe PROPERTIES
                ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe"
                TIMEOUT 60
            )
            set_tests_properties(render_churn_headless PROPERTIES TIMEOUT 120)
            set_tests_properties(render_churn PROPERTIES
                ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe"
                TIMEOUT 120
            )
            set_tests_properties(render_caps PROPERTIES
                ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe"
                TIMEOUT 60
            )
            set_tests_properties(render_capacity PROPERTIES
                ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe"
                TIMEOUT 120
            )
        endif()
    else()
        message(WARNING
            "EGL or zlib not found; skipping the headless render goldens (TA.4)")
    endif()
endif()
