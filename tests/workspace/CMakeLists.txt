include(${CMAKE_SOURCE_DIR}/tests/jusprin_support/PythonRuntime.cmake)

add_executable(workspace_contract_tests
    test_workspace_contract.cpp
    test_project_outline.cpp
)

target_include_directories(workspace_contract_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)
target_include_directories(workspace_contract_tests SYSTEM PRIVATE ${CMAKE_SOURCE_DIR}/deps_src)
target_link_libraries(workspace_contract_tests PRIVATE Catch2WithMain nlohmann_json)

orcaslicer_discover_tests(workspace_contract_tests)

# Setting definitions come from libslic3r alone, so the display rules are
# checked against every real setting without linking the GUI.
add_executable(setting_display_tests test_setting_display.cpp test_refusal_words.cpp)
target_include_directories(setting_display_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)
target_include_directories(setting_display_tests SYSTEM PRIVATE ${CMAKE_SOURCE_DIR}/deps_src)
target_link_libraries(setting_display_tests PRIVATE test_common libslic3r Catch2WithMain nlohmann_json)
orcaslicer_copy_test_dlls(setting_display_tests)
orcaslicer_discover_tests(setting_display_tests)

if (SLIC3R_GUI)
    add_executable(workspace_adapter_integration_harness
        real_adapter_harness.cpp
    )
    target_compile_definitions(workspace_adapter_integration_harness PRIVATE
        JUSPRIN_SOURCE_DIR=R"\(${CMAKE_SOURCE_DIR}\)"
    )
    target_include_directories(workspace_adapter_integration_harness PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/slic3r/GUI
    )
    target_link_libraries(workspace_adapter_integration_harness PRIVATE libslic3r_gui)
    jusprin_copy_python_runtime(workspace_adapter_integration_harness)
    # As OrcaSlicer's GUI tests do: its precompiled header brings in wx before
    # libslic3r, whose OCCT headers define NOUSER on Windows and hide part of
    # commctrl.h from wx.
    if (SLIC3R_PCH AND NOT SLIC3R_SYNTAXONLY)
        add_precompiled_header(workspace_adapter_integration_harness ${CMAKE_SOURCE_DIR}/src/slic3r/pchheader.hpp FORCEINCLUDE)
    endif ()
    if (APPLE)
        set_target_properties(workspace_adapter_integration_harness PROPERTIES
            OUTPUT_NAME "JusPrinWorkspaceHarness"
            MACOSX_BUNDLE_BUNDLE_NAME "JusPrin Workspace Harness"
            MACOSX_BUNDLE_GUI_IDENTIFIER "io.jusprin.workspace-harness"
            MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist.in"
        )
    endif()
endif()
