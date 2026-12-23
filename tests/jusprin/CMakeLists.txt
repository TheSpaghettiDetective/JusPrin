include(${CMAKE_SOURCE_DIR}/tests/jusprin_support/PythonRuntime.cmake)

# GUI-free contract tests for fork-owned JusPrin data structures that carry no
# wx or Orca types. The sources under test are compiled directly into the test
# binary, so nothing here links libslic3r_gui.
add_executable(jusprin_tests
    test_filament_chip_model.cpp
    test_printer_facts_store.cpp
    test_host_locale.cpp
    test_decimal_text.cpp
    test_home_snapshot.cpp
    test_project_status.cpp
    test_home_host.cpp
    test_onboarding_model.cpp
    test_orca_import.cpp
    test_printer_names.cpp
    test_host_lanes.cpp
    test_installed_models.cpp
    test_viewport_tool_strip.cpp
    test_left_pane_model.cpp
    test_project_pane_model.cpp
    test_print_issues.cpp
    test_load_facts.cpp
    test_printer_catalog.cpp
    test_check_print_report.cpp
    test_sentry_event.cpp
    test_throw_stack.cpp
    test_page_files.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Shell/FilamentChipModel.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Shell/LeftPaneModel.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Shell/ProjectPaneModel.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Shell/CheckPrintReportModel.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Workspace/PrinterFactsStore.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Workspace/LoadFacts.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Home/HomeSnapshot.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Home/ProjectStatus.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Home/HomeHost.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Home/OnboardingModel.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Home/OrcaImport.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/PrinterSetup/PrinterCatalog.cpp
    # Orca's locale-independent number parsing, which PrinterCatalog and LoadFacts use.
    ${CMAKE_SOURCE_DIR}/src/libslic3r/LocalesUtils.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Printers/PrinterNames.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Printers/HostLanes.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Printers/InstalledModels.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Canvas/ViewportToolStripLayout.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/PrintIssues/IssueContext.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/PrintIssues/IssueOverlayLayout.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/PrintIssues/PrintIssue.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Support/SentryEvent.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Support/ThrowStack.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Support/Files.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Support/PageFiles.cpp
)

target_compile_definitions(jusprin_tests PRIVATE
    JUSPRIN_SOURCE_DIR=R"\(${CMAKE_SOURCE_DIR}\)"
)
target_include_directories(jusprin_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)
target_include_directories(jusprin_tests SYSTEM PRIVATE ${CMAKE_SOURCE_DIR}/deps_src)
# test_common carries the macOS framework link (CoreFoundation) that
# HostLocale.hpp needs there; on Windows and Linux it adds nothing but the
# shared test defines. boost_libs brings Boost.Log, which HomeHost, OrcaImport
# and HostLanes write to.
target_link_libraries(jusprin_tests PRIVATE test_common Catch2WithMain nlohmann_json boost_libs)
# SentryEvent.cpp builds Sentry's own event values (deps/Sentry).
find_package(sentry 0.17 REQUIRED CONFIG)
target_link_libraries(jusprin_tests PRIVATE sentry::sentry)
# test_throw_stack.cpp knows a function's frames by its address range. GCC
# otherwise moves the throw into a separate ".cold" part of the function,
# outside that range.
if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set_source_files_properties(test_throw_stack.cpp PROPERTIES COMPILE_OPTIONS -fno-reorder-blocks-and-partition)
endif ()

orcaslicer_discover_tests(jusprin_tests)

# The printer form's plates and filaments, read from the packaged profiles by
# OrcaSlicer's own preset loader, and the Preferences window's settings, read
# from and written to OrcaSlicer's AppConfig: this links libslic3r, but no GUI.
add_executable(jusprin_profile_tests
    test_setup_options.cpp
    test_preferences_settings.cpp
    test_printer_origin.cpp
    test_slice_result_warnings.cpp
    test_gcode_file.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/PrinterSetup/SetupOptionsLoader.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Printers/PrinterOrigin.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Workspace/SliceResultWarnings.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Workspace/GcodeFile.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Preferences/PreferencesSettings.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Updates/UpdateRecord.cpp
)
target_compile_definitions(jusprin_profile_tests PRIVATE
    JUSPRIN_SOURCE_DIR=R"\(${CMAKE_SOURCE_DIR}\)"
)
target_include_directories(jusprin_profile_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)
target_link_libraries(jusprin_profile_tests PRIVATE test_common libslic3r Catch2WithMain nlohmann_json)
orcaslicer_copy_test_dlls(jusprin_profile_tests)
orcaslicer_discover_tests(jusprin_profile_tests)

# JusPrin's update check: reading GitHub's release list and the record kept in
# AppConfig. Links libslic3r for Semver and AppConfig, but no GUI.
add_executable(jusprin_update_tests
    test_update_check.cpp
    test_launch_record.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Updates/LaunchRecord.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Updates/ReleaseFeed.cpp
    ${CMAKE_SOURCE_DIR}/src/slic3r/GUI/JusPrin/Updates/UpdateRecord.cpp
)
target_include_directories(jusprin_update_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)
target_link_libraries(jusprin_update_tests PRIVATE test_common libslic3r Catch2WithMain nlohmann_json)
orcaslicer_copy_test_dlls(jusprin_update_tests)
orcaslicer_discover_tests(jusprin_update_tests)

# ShellTheme reads the same token file but hands out wxColour and wxFont, and
# its fonts go through OrcaSlicer's Label::sysFont, so its tests link the GUI
# library and initialise wx themselves.
if (SLIC3R_GUI)
    add_executable(shell_theme_tests
        test_shell_theme.cpp
        test_notice_kinds.cpp
        test_dropped_file_url.cpp
    )
    target_compile_definitions(shell_theme_tests PRIVATE
        JUSPRIN_SOURCE_DIR=R"\(${CMAKE_SOURCE_DIR}\)"
    )
    target_include_directories(shell_theme_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/src
    )
    target_link_libraries(shell_theme_tests PRIVATE Catch2WithMain libslic3r_gui)
    jusprin_copy_python_runtime(shell_theme_tests)
    # As OrcaSlicer's GUI tests do: its precompiled header brings in wx before
    # libslic3r, whose OCCT headers define NOUSER on Windows and hide part of
    # commctrl.h from wx.
    if (SLIC3R_PCH AND NOT SLIC3R_SYNTAXONLY)
        add_precompiled_header(shell_theme_tests ${CMAKE_SOURCE_DIR}/src/slic3r/pchheader.hpp FORCEINCLUDE)
    endif ()

    orcaslicer_discover_tests(shell_theme_tests)

    add_executable(jusprin_fake_bambu_tests
        test_fake_bambu_agent.cpp
    )
    target_include_directories(jusprin_fake_bambu_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/slic3r/GUI
    )
    target_link_libraries(jusprin_fake_bambu_tests PRIVATE test_common libslic3r_gui libslic3r Catch2::Catch2WithMain)
    jusprin_copy_python_runtime(jusprin_fake_bambu_tests)
    set_property(TARGET jusprin_fake_bambu_tests PROPERTY FOLDER "tests")
    orcaslicer_copy_test_dlls(jusprin_fake_bambu_tests)
    orcaslicer_discover_tests(jusprin_fake_bambu_tests)
endif()
