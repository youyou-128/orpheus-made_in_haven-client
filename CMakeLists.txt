cmake_minimum_required(VERSION 3.20)
project(remote_debugger LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "The remote debugger requires Windows and Direct3D 11")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(MSVC)
    add_compile_options(/utf-8)
endif()
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

include(CTest)
option(IMGUI_OVERLAY_BUILD_NODE_VIEWER_TEST "Build the node viewer test window" ON)
option(IMGUI_OVERLAY_BUILD_DEBUGGER_PROTOCOL_TEST "Build the protocol smoke test" ON)
set(REMOTE_DEBUGGER_RELEASE_DIR "${CMAKE_BINARY_DIR}/release" CACHE PATH "Release staging directory")
set(REMOTE_DEBUGGER_DEPLOY_DIR "" CACHE PATH "Optional directory for post-build overlay DLL deployment")

# The package provides libprotobuf-lite and its Abseil and utf8_range dependencies.
list(APPEND CMAKE_PREFIX_PATH "${CMAKE_CURRENT_SOURCE_DIR}/.deps/protobuf-install")
set(CMAKE_MAP_IMPORTED_CONFIG_RELWITHDEBINFO Release)
set(CMAKE_MAP_IMPORTED_CONFIG_MINSIZEREL Release)
find_package(Protobuf CONFIG REQUIRED)
if(NOT Protobuf_VERSION VERSION_EQUAL "37.1.0")
    message(FATAL_ERROR "Protobuf 37.1 is required by the checked-in protocol sources (found ${Protobuf_VERSION})")
endif()

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS launcher.ini.example)
file(READ launcher.ini.example LAUNCHER_INI_CONTENT)
configure_file(injector/default_config.h.in config/default_config.h @ONLY)

add_library(launch_ini STATIC injector/ini_file.cpp)
target_include_directories(launch_ini PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")

add_library(hooks STATIC hooks/hooks.cpp hooks/win32_hook.cpp)
target_include_directories(hooks PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
if(MSVC)
    target_compile_options(hooks PRIVATE /W4)
endif()

add_executable(launcher main.cpp injector/config.cpp injector/preflight.cpp injector/injector.cpp)
target_include_directories(launcher PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/config")
target_link_libraries(launcher PRIVATE hooks launch_ini)

set(IMGUI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/imgui_Stack_Layout")
add_library(debugger_imgui STATIC
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/imgui_demo.cpp
    ${IMGUI_DIR}/imgui_stacklayout.cpp
    ${IMGUI_DIR}/backends/imgui_impl_win32.cpp
    ${IMGUI_DIR}/backends/imgui_impl_dx11.cpp
)
target_include_directories(debugger_imgui PUBLIC "${IMGUI_DIR}" "${IMGUI_DIR}/backends")
target_link_libraries(debugger_imgui PUBLIC d3d11 dxgi)
add_subdirectory(external/imgui-node-editor)
target_link_libraries(IMGUI_NODE_EDITOR PUBLIC debugger_imgui)

add_library(debugger_protocol STATIC UI/debug_client.cpp generated/remote_debugger.pb.cc)
target_include_directories(debugger_protocol PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}" generated)
target_link_libraries(debugger_protocol PUBLIC ws2_32 protobuf::libprotobuf-lite)

set(REMOTE_DEBUGGER_ZLIB_DEBUG "${CMAKE_CURRENT_SOURCE_DIR}/.deps/zlib-debug/libzsd.lib"
    CACHE FILEPATH "Optional MSVC Debug zlib static library")
set(zlib_release "${CMAKE_CURRENT_SOURCE_DIR}/external/zlib/lib/libzs.lib")
set(zlib_lib "${zlib_release}")
if(EXISTS "${REMOTE_DEBUGGER_ZLIB_DEBUG}")
    set(zlib_lib debug "${REMOTE_DEBUGGER_ZLIB_DEBUG}" optimized "${zlib_release}")
endif()

add_library(debugger_annotations STATIC UI/statescript_annotations.cpp)
target_include_directories(debugger_annotations PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}" PRIVATE external/json)

add_library(debugger_viewer STATIC
    UI/node_viewer.cpp
    UI/statescript_graph.cpp
    UI/graph_view_model.cpp
    UI/statescript_view.cpp
    UI/statescript_graph_builder.cpp
    UI/statescript_layout.cpp
    UI/utilities/builders.cpp
    UI/utilities/drawing.cpp
    UI/utilities/widgets.cpp
    stu/def.cpp
    stu/expr.cpp
)
target_include_directories(debugger_viewer PRIVATE external/json external/zlib/include)
target_link_libraries(debugger_viewer PUBLIC IMGUI_NODE_EDITOR launch_ini debugger_annotations PRIVATE ${zlib_lib})

add_library(debugger_ui STATIC UI/ui.cpp UI/camera_capture.cpp UI/world_markers.cpp)
target_link_libraries(debugger_ui PUBLIC debugger_viewer debugger_protocol)
add_library(d3d11_imgui_hook SHARED UI/d3d11hooks.cpp UI/utils.cpp)
target_link_libraries(d3d11_imgui_hook PRIVATE debugger_ui hooks)
add_executable(remote_debugger WIN32 remote_debugger.cpp)
target_link_libraries(remote_debugger PRIVATE debugger_ui)

add_custom_target(stage_node_names
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:launcher>/data"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/data/statescript_node_names.txt"
            "$<TARGET_FILE_DIR:launcher>/data/statescript_node_names.txt"
    VERBATIM)
add_dependencies(d3d11_imgui_hook stage_node_names)
add_dependencies(remote_debugger stage_node_names)

if(REMOTE_DEBUGGER_DEPLOY_DIR)
    add_custom_command(TARGET d3d11_imgui_hook POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${REMOTE_DEBUGGER_DEPLOY_DIR}/data"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:d3d11_imgui_hook>" "${REMOTE_DEBUGGER_DEPLOY_DIR}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/data/statescript_node_names.txt"
                "${REMOTE_DEBUGGER_DEPLOY_DIR}/data/statescript_node_names.txt"
        VERBATIM)
endif()

install(TARGETS launcher remote_debugger d3d11_imgui_hook RUNTIME DESTINATION . COMPONENT debugger)
install(FILES launcher.ini.example README.md DESTINATION . COMPONENT debugger)
install(DIRECTORY external/licenses/ DESTINATION licenses COMPONENT debugger)
install(FILES external/imgui_Stack_Layout/LICENSE.txt DESTINATION licenses COMPONENT debugger RENAME imgui.txt)
install(FILES external/imgui-node-editor/LICENSE DESTINATION licenses COMPONENT debugger RENAME imgui-node-editor.txt)
install(FILES external/zlib/share/doc/zlib/zlib/LICENSE DESTINATION licenses COMPONENT debugger RENAME zlib.txt)
install(FILES data/statescript_node_names.txt DESTINATION data COMPONENT debugger)
add_custom_target(package_release
    COMMAND ${CMAKE_COMMAND} -Dconfig=$<CONFIG> -P "${CMAKE_CURRENT_SOURCE_DIR}/scripts/require_release.cmake"
    COMMAND ${CMAKE_COMMAND} --install "${CMAKE_BINARY_DIR}" --config Release
            --component debugger --prefix "${REMOTE_DEBUGGER_RELEASE_DIR}"
    DEPENDS launcher remote_debugger d3d11_imgui_hook
    VERBATIM)

if(IMGUI_OVERLAY_BUILD_NODE_VIEWER_TEST)
    add_executable(node_viewer_test WIN32 tests/node_viewer_test.cpp)
    target_link_libraries(node_viewer_test PRIVATE debugger_viewer)
    add_dependencies(node_viewer_test stage_node_names)
endif()
if(IMGUI_OVERLAY_BUILD_DEBUGGER_PROTOCOL_TEST)
    add_executable(debugger_client_protocol_test tests/debugger_client_protocol_test.cpp)
    target_link_libraries(debugger_client_protocol_test PRIVATE debugger_protocol)
    if(BUILD_TESTING)
        add_test(NAME debugger_client_protocol COMMAND debugger_client_protocol_test)
    endif()
endif()
if(BUILD_TESTING)
    add_executable(statescript_annotations_test tests/statescript_annotations_test.cpp)
    target_link_libraries(statescript_annotations_test PRIVATE debugger_annotations)
    add_test(NAME statescript_annotations COMMAND statescript_annotations_test)
    add_test(NAME launcher_preflight COMMAND ${CMAKE_COMMAND}
        "-Dlauncher=$<TARGET_FILE:launcher>" "-Doverlay=$<TARGET_FILE:d3d11_imgui_hook>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/launcher_preflight.cmake")
endif()
