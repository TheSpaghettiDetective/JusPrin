add_library(jusprin_mcp_bridge_core STATIC
    Bridge.cpp HttpExchange.cpp
    ../McpProtocol.cpp ../McpDiscoveryFile.cpp
    ../../Agent/ToolRegistry.cpp ../../Agent/ToolResults.cpp
)
target_include_directories(jusprin_mcp_bridge_core PUBLIC
    ${CMAKE_SOURCE_DIR}/src ${CMAKE_BINARY_DIR}/src/libslic3r
)
# SYSTEM, as OrcaSlicer includes its bundled libraries: its clang and gcc
# builds turn warnings into errors and exempt only system headers.
target_include_directories(jusprin_mcp_bridge_core SYSTEM PUBLIC ${CMAKE_SOURCE_DIR}/deps_src)
# boost_headeronly carries the project's Asio configuration (on macOS,
# BOOST_ASIO_DISABLE_KQUEUE). Every file linked with the bridge must see the
# same one: agent_bridge_tests mixed a kqueue bridge with select-reactor tests,
# and the bridge's requests then never completed.
target_link_libraries(jusprin_mcp_bridge_core PUBLIC nlohmann_json Boost::system boost_headeronly Threads::Threads)
if(WIN32)
    target_link_libraries(jusprin_mcp_bridge_core PUBLIC ws2_32)
endif()

add_executable(jusprin-mcp main.cpp ../../Support/AppFolders.cpp)
set_target_properties(jusprin-mcp PROPERTIES MACOSX_BUNDLE FALSE
    RUNTIME_OUTPUT_DIRECTORY "$<TARGET_FILE_DIR:OrcaSlicer>")
target_link_libraries(jusprin-mcp PRIVATE jusprin_mcp_bridge_core)
if(WIN32)
    target_link_libraries(jusprin-mcp PRIVATE shell32) # CommandLineToArgvW, for the wide command line
endif()
add_dependencies(OrcaSlicer jusprin-mcp)
if(NOT APPLE)
    if(WIN32)
        install(TARGETS jusprin-mcp RUNTIME DESTINATION ".")
    else()
        install(TARGETS jusprin-mcp RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
        set(SLIC3R_PACKAGE_EXTRA_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/package_linux.sh" PARENT_SCOPE)
    endif()
endif()
