# Installed + relocated shader layout regression (CTest test_shader_source_installed).
#
# 1. `cmake --install <build> --prefix <tmp>/prefix --component shaders`
# 2. copy the probe (built with NEOETER_DISABLE_SOURCE_SHADER_DIR) to prefix/bin
# 3. rename the whole prefix (relocation)
# 4. run the probe from an unrelated temp cwd (it clears NEOETER_SHADER_DIR) and
#    load every packaged GL/GLES shader through <exedir>/../share/neoeter/shaders
# 5. delete one shader file and require the tried-paths failure (no masking)
#
# Inputs: NEOETER_BUILD_DIR, NEOETER_PROBE, NEOETER_WORK_DIR, NEOETER_EXE_SUFFIX.

if(NOT DEFINED NEOETER_BUILD_DIR OR NOT DEFINED NEOETER_PROBE OR NOT DEFINED NEOETER_WORK_DIR)
    message(FATAL_ERROR "run_shader_installed_test: missing NEOETER_BUILD_DIR/NEOETER_PROBE/NEOETER_WORK_DIR")
endif()
if(NOT DEFINED NEOETER_EXE_SUFFIX)
    set(NEOETER_EXE_SUFFIX "")
endif()

set(_shaders
    gl/dof.vert
    gl/dof.frag
    gl/combine.frag
    gles/dof.vert
    gles/dof.frag
    gles/fixed_function.vert
    gles/fixed_function.frag
)

if(NOT EXISTS "${NEOETER_PROBE}")
    message(FATAL_ERROR "probe binary not built: ${NEOETER_PROBE}")
endif()

file(REMOVE_RECURSE "${NEOETER_WORK_DIR}")
file(MAKE_DIRECTORY "${NEOETER_WORK_DIR}")
set(_prefix "${NEOETER_WORK_DIR}/prefix")

execute_process(
    COMMAND "${CMAKE_COMMAND}" --install "${NEOETER_BUILD_DIR}" --prefix "${_prefix}" --component shaders
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "cmake --install --component shaders failed (${_rc}):\n${_out}${_err}")
endif()
foreach(_f IN LISTS _shaders)
    if(NOT EXISTS "${_prefix}/share/neoeter/shaders/${_f}")
        message(FATAL_ERROR "installed shader payload missing: ${_prefix}/share/neoeter/shaders/${_f}\n${_out}${_err}")
    endif()
endforeach()

file(MAKE_DIRECTORY "${_prefix}/bin")
configure_file("${NEOETER_PROBE}" "${_prefix}/bin/shader_installed_probe${NEOETER_EXE_SUFFIX}" COPYONLY)

# Relocate the installed prefix and run from an unrelated working directory.
set(_reloc "${NEOETER_WORK_DIR}/relocated prefix")
file(RENAME "${_prefix}" "${_reloc}")
set(_cwd "${NEOETER_WORK_DIR}/unrelated_cwd")
file(MAKE_DIRECTORY "${_cwd}")
set(_probe "${_reloc}/bin/shader_installed_probe${NEOETER_EXE_SUFFIX}")

foreach(_f IN LISTS _shaders)
    execute_process(
        COMMAND "${_probe}" expect-ok "${_f}"
        WORKING_DIRECTORY "${_cwd}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0 OR NOT _out MATCHES "OK ${_f}")
        message(FATAL_ERROR "probe failed for ${_f} after relocation (rc=${_rc}):\n${_out}${_err}")
    endif()
endforeach()

# Missing payload must fail with the tried paths, never silently.
file(REMOVE "${_reloc}/share/neoeter/shaders/gl/dof.frag")
execute_process(
    COMMAND "${_probe}" expect-fail gl/dof.frag
    WORKING_DIRECTORY "${_cwd}"
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "probe did not report the removed shader (rc=${_rc}):\n${_out}${_err}")
endif()
set(_expected "${_reloc}/share/neoeter/shaders/gl/dof.frag")
string(FIND "${_out}" "${_expected}" _pos)
if(_pos EQUAL -1)
    message(FATAL_ERROR "failure output does not name the expected tried path ${_expected}:\n${_out}${_err}")
endif()

message(STATUS "test_shader_source_installed: PASS (${_reloc})")
