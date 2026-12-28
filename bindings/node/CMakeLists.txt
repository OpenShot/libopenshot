####################### CMakeLists.txt (libopenshot) #########################
# @brief CMake build file for libopenshot (used to generate Node.js Node-API SWIG bindings)
#
# Produces an npm package in ${CMAKE_CURRENT_BINARY_DIR}/package:
#   openshot.node        native addon (swig -javascript -napi)
#   dist/                compiled TypeScript (typed exports + helpers)
#
# The package directory is what users consume, through npm
# (`npm install <dir>`, or `npm pack` for a tarball); there is no
# `cmake --install` step for the Node bindings.
#
# Prerequisite (once): `npm install` in bindings/node, for node-addon-api
# (the C++ header the generated wrapper uses) and TypeScript.
#
# @section LICENSE
#
# Copyright (c) 2008-2026 OpenShot Studios, LLC
#
# SPDX-License-Identifier: LGPL-3.0-or-later

############### SWIG NODE-API BINDINGS ################
if (CMAKE_VERSION VERSION_LESS 3.14)
  message(WARNING "Node.js bindings require CMake >= 3.14; skipping")
  return()
endif()

# The Node-API (-napi) backend first shipped in SWIG 4.1
find_package(SWIG 4.1)
if (NOT SWIG_FOUND)
  message(WARNING "Node.js bindings require SWIG >= 4.1 (Node-API backend); skipping")
  return()
endif()
include(${SWIG_USE_FILE})

### Use modern SWIG target behavior (both policies exist in CMake 3.14)
cmake_policy(SET CMP0078 NEW)
cmake_policy(SET CMP0086 NEW)

### Locate Node.js, its Node-API headers, and node-addon-api
find_program(NODE_EXECUTABLE NAMES node nodejs DOC "Node.js executable")
if (NOT NODE_EXECUTABLE)
  message(WARNING "Node.js bindings: node executable not found; skipping")
  return()
endif()

execute_process(
  COMMAND ${NODE_EXECUTABLE} -p "process.versions.node"
  OUTPUT_VARIABLE NODE_VERSION OUTPUT_STRIP_TRAILING_WHITESPACE)
execute_process(
  COMMAND ${NODE_EXECUTABLE} -p "require('path').resolve(process.execPath, '..', '..', 'include', 'node')"
  OUTPUT_VARIABLE _node_default_include OUTPUT_STRIP_TRAILING_WHITESPACE)
find_path(NODE_API_INCLUDE_DIR node_api.h
  HINTS "${_node_default_include}" /usr/include/node /usr/local/include/node
  DOC "Directory containing node_api.h")

execute_process(
  COMMAND ${NODE_EXECUTABLE} -p "require('path').dirname(require.resolve('node-addon-api/package.json'))"
  WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
  OUTPUT_VARIABLE _napi_addon_dir OUTPUT_STRIP_TRAILING_WHITESPACE
  RESULT_VARIABLE _napi_addon_result ERROR_QUIET)
find_path(NODE_ADDON_API_DIR napi.h
  HINTS "${_napi_addon_dir}"
  DOC "Directory containing node-addon-api's napi.h")

if (NOT NODE_API_INCLUDE_DIR OR NOT NODE_ADDON_API_DIR)
  message(WARNING "Node.js bindings: missing Node-API headers "
    "(node_api.h: ${NODE_API_INCLUDE_DIR}, napi.h: ${NODE_ADDON_API_DIR}). "
    "Run `npm install` in ${CMAKE_CURRENT_SOURCE_DIR}; skipping")
  return()
endif()

# Windows has no lazy symbol lookup, so the addon must link against node.lib
# (download it from https://nodejs.org/dist/<version>/win-x64/node.lib)
set(NODE_LIBRARY "" CACHE FILEPATH "node.lib to link the Node.js addon against (Windows only)")
if (WIN32 AND NOT NODE_LIBRARY)
  message(WARNING "Node.js bindings on Windows need -DNODE_LIBRARY=<path to node.lib>; skipping")
  return()
endif()

message(STATUS "Node.js bindings: node ${NODE_VERSION} (${NODE_EXECUTABLE})")

### Output package layout
set(NODE_PACKAGE_DIR "${CMAKE_CURRENT_BINARY_DIR}/package")
set(NODE_SWIG_XML "${CMAKE_CURRENT_BINARY_DIR}/openshot.xml")
file(MAKE_DIRECTORY "${NODE_PACKAGE_DIR}")

### Enable C++ in SWIG, select the Node-API backend, and dump the parse
### tree (used to generate the TypeScript types)
set_property(SOURCE openshot.i PROPERTY CPLUSPLUS ON)
set_property(SOURCE openshot.i PROPERTY SWIG_MODULE_NAME openshot)
set_property(SOURCE openshot.i PROPERTY COMPILE_OPTIONS
  -napi -xmlout ${NODE_SWIG_XML})

### Pass the library's compile definitions to SWIG (e.g. USE_OPENCV)
set_property(SOURCE openshot.i PROPERTY
  COMPILE_DEFINITIONS $<TARGET_PROPERTY:openshot,COMPILE_DEFINITIONS>)

### Suppress a ton of warnings in the generated SWIG C++ code (GCC / Clang)
if (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  set(_swig_cxx_flags
    -Wno-unused-variable -Wno-unused-function -Wno-deprecated-copy
    -Wno-class-memaccess -Wno-cast-function-type -Wno-unused-parameter
    -Wno-catch-value -Wno-sign-compare -Wno-ignored-qualifiers
    -Wno-unused-label -Wno-unused-but-set-variable)
  if (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # Some of the above are GCC-only; don't warn about them
    list(APPEND _swig_cxx_flags -Wno-unknown-warning-option)
  endif()
  set_property(SOURCE openshot.i PROPERTY GENERATED_COMPILE_OPTIONS ${_swig_cxx_flags})
endif()

### Take include dirs from target
set_property(SOURCE openshot.i PROPERTY
  INCLUDE_DIRECTORIES $<TARGET_PROPERTY:openshot,INCLUDE_DIRECTORIES>)

### Properly manage dependencies (regenerate bindings after changes)
if (CMAKE_VERSION VERSION_GREATER 3.20)
  set_property(SOURCE openshot.i PROPERTY USE_SWIG_DEPENDENCIES TRUE)
endif()

### Add the SWIG interface file (which defines all the SWIG methods)
set(SWIG_MODULE_nodeopenshot_EXTRA_DEPS
  "${PROJECT_SOURCE_DIR}/src/GpuDevices.h"
  "${PROJECT_SOURCE_DIR}/src/GpuMetrics.h"
  "${PROJECT_SOURCE_DIR}/src/Timeline.h"
  "${PROJECT_SOURCE_DIR}/src/FFmpegWriter.h"
  "${PROJECT_SOURCE_DIR}/src/Qt/VulkanOpenGLPresenter.h")
swig_add_library(nodeopenshot
  TYPE MODULE
  LANGUAGE javascript
  OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}"
  OUTFILE_DIR "${CMAKE_CURRENT_BINARY_DIR}"
  SOURCES openshot.i)

target_include_directories(nodeopenshot PRIVATE
  "${NODE_API_INCLUDE_DIR}" "${NODE_ADDON_API_DIR}")
target_compile_definitions(nodeopenshot PRIVATE
  NODE_GYP_MODULE_NAME=openshot BUILDING_NODE_EXTENSION)

### A Node addon is a loadable module named openshot.node
set_target_properties(nodeopenshot PROPERTIES
  PREFIX "" SUFFIX ".node" OUTPUT_NAME "openshot"
  LIBRARY_OUTPUT_DIRECTORY "${NODE_PACKAGE_DIR}")

### Node-API symbols are provided by the node executable at load time
if (APPLE)
  target_link_options(nodeopenshot PRIVATE -undefined dynamic_lookup)
elseif (WIN32)
  target_link_libraries(nodeopenshot PRIVATE ${NODE_LIBRARY})
endif()

target_link_libraries(nodeopenshot PUBLIC openshot)

############### TYPESCRIPT PACKAGE ################
set(_ts_sources
  "${CMAKE_CURRENT_SOURCE_DIR}/src/index.ts"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/iterable.ts"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/loader.ts")
file(GLOB _ts_tests CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/test/*.ts")
set(_ts_generated "${NODE_PACKAGE_DIR}/src/openshot.ts")

# package.json, with the libopenshot version (the source copy says 0.0.0).
# Rewritten when the source file changes; only touched if the result differs.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/package.json")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/package.json" _package_json)
string(REGEX REPLACE "\"version\": \"[^\"]*\""
  "\"version\": \"${PROJECT_VERSION_FULL}\"" _package_json "${_package_json}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/package.json.in" "${_package_json}")
configure_file("${CMAKE_CURRENT_BINARY_DIR}/package.json.in"
  "${NODE_PACKAGE_DIR}/package.json" COPYONLY)

# Reuse bindings/node/node_modules (typescript, @types/node) from the package
if (NOT EXISTS "${NODE_PACKAGE_DIR}/node_modules")
  file(CREATE_LINK "${CMAKE_CURRENT_SOURCE_DIR}/node_modules"
    "${NODE_PACKAGE_DIR}/node_modules" SYMBOLIC COPY_ON_ERROR)
endif()
set(_tsc "${CMAKE_CURRENT_SOURCE_DIR}/node_modules/typescript/bin/tsc")

if (NOT EXISTS "${_tsc}")
  message(WARNING "Node.js bindings: TypeScript not found (run `npm install` in "
    "${CMAKE_CURRENT_SOURCE_DIR}); only the untyped openshot.node will be built")
else()
  add_custom_command(
    OUTPUT "${NODE_PACKAGE_DIR}/dist/src/index.js" "${_ts_generated}"
    # Package skeleton
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${CMAKE_CURRENT_SOURCE_DIR}/tsconfig.json"
      "${CMAKE_CURRENT_SOURCE_DIR}/README.md"
      "${NODE_PACKAGE_DIR}/"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${NODE_PACKAGE_DIR}/src" "${NODE_PACKAGE_DIR}/test"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_ts_sources} "${NODE_PACKAGE_DIR}/src/"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_ts_tests} "${NODE_PACKAGE_DIR}/test/"
    # Typed module generated from the SWIG parse tree: the script reads
    # ../openshot.xml and writes src/openshot.ts, relative to NODE_PACKAGE_DIR
    COMMAND ${NODE_EXECUTABLE}
      "${CMAKE_CURRENT_SOURCE_DIR}/scripts/generate-types.mjs"
    # Compile package and tests (dist/src, dist/test)
    COMMAND ${NODE_EXECUTABLE} "${_tsc}" -p "${NODE_PACKAGE_DIR}/tsconfig.json"
    DEPENDS
      nodeopenshot
      ${_ts_sources} ${_ts_tests}
      "${CMAKE_CURRENT_SOURCE_DIR}/scripts/generate-types.mjs"
      "${CMAKE_CURRENT_SOURCE_DIR}/package.json"
      "${CMAKE_CURRENT_SOURCE_DIR}/tsconfig.json"
      "${CMAKE_CURRENT_SOURCE_DIR}/README.md"
    WORKING_DIRECTORY "${NODE_PACKAGE_DIR}"
    COMMENT "Generating and compiling the TypeScript package for the Node.js bindings"
    VERBATIM)
  add_custom_target(nodeopenshot_ts ALL
    DEPENDS "${NODE_PACKAGE_DIR}/dist/src/index.js")
endif()

### No install() rules: Node.js packages are consumed with npm, so the package
### directory above is the deliverable (`npm install <dir>` or `npm pack`).

if(BUILD_TESTING AND EXISTS "${_tsc}")
  set(_ts_test_js)
  foreach(_t ${_ts_tests})
    get_filename_component(_tname "${_t}" NAME_WLE)
    list(APPEND _ts_test_js "${NODE_PACKAGE_DIR}/dist/test/${_tname}.js")
  endforeach()
  add_test(NAME Node:Bindings
    COMMAND ${NODE_EXECUTABLE} --test ${_ts_test_js}
    WORKING_DIRECTORY "${NODE_PACKAGE_DIR}")
  set_tests_properties(Node:Bindings PROPERTIES
    LABELS "Node"
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;OPENSHOT_TEST_MEDIA_DIR=${PROJECT_SOURCE_DIR}/examples")
endif()
