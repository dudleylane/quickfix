cmake_minimum_required(VERSION 3.31 FATAL_ERROR)

set (quickfix_PROJECT_NAME quickfix)

add_definitions(-DNOMINMAX)

# Large file support
if(UNIX)
  add_definitions(-D_FILE_OFFSET_BITS=64)
endif()

project(${quickfix_PROJECT_NAME} VERSION 5.2.0 LANGUAGES CXX C)
message("-- Project name ${CMAKE_PROJECT_NAME}")

# The releases are named dudleylane-quickfix and numbered from 1: v1.0.0 was first published as v19.0.0
# (#330). Builds that call themselves 18.0.0 to 23.0.0 are installed, and whatever compares numbers takes
# them for newer than 5.0.0, so a new number never goes under a name that was compared with the old ones:
# the library is libdudleylane-quickfix, its pkg-config file is dudleylane-quickfix.pc, and
# QuickFIXVersion.h has DUDLEYLANE_QUICKFIX_VERSION to compare, 50000 for 5.0.0. Majors 18 to 23 are used
# up, because find_package(quickfix 18) must not mean two releases.
if(PROJECT_VERSION_MAJOR GREATER_EQUAL 18 AND PROJECT_VERSION_MAJOR LESS_EQUAL 23)
  message(FATAL_ERROR "Majors 18 to 23 belong to releases from before they were numbered from 1 (#330): use 24.")
endif()
math(EXPR QUICKFIX_VERSION_NUMBER
     "${PROJECT_VERSION_MAJOR} * 10000 + ${PROJECT_VERSION_MINOR} * 100 + ${PROJECT_VERSION_PATCH}")

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# No source here is a module. Without this CMake scans every one of them for imports, and compiles it with -fmodules-ts,
# which ccache refuses (#389).
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

# Allow overriding the output directory for libraries and executables.
# Default: <project-root>/lib
set(QUICKFIX_LIB_OUTPUT_DIR "${CMAKE_SOURCE_DIR}/lib" CACHE PATH "Top-level output directory for quickfix libraries and runtime files")

# Only the tree that builds into the default lib/ points the test/{ut,at,pt} and
# bin/{executor,ordermatch,tradeclient} links at its binaries. A second tree -- CI's database build, a
# sanitizer build -- configured with its own output directory used to re-point them too, so whichever
# built last owned them and test/ut silently ran the wrong binary (#54, and #83 for bin/). Run such a
# tree's binaries by path.
get_filename_component(_quickfix_output_dir "${QUICKFIX_LIB_OUTPUT_DIR}" REALPATH)
get_filename_component(_quickfix_default_output_dir "${CMAKE_SOURCE_DIR}/lib" REALPATH)
if(_quickfix_output_dir STREQUAL _quickfix_default_output_dir)
  set(QUICKFIX_OWNS_SOURCE_LINKS ON)
else()
  set(QUICKFIX_OWNS_SOURCE_LINKS OFF)
endif()

# Single-config generators
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${QUICKFIX_LIB_OUTPUT_DIR}")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${QUICKFIX_LIB_OUTPUT_DIR}")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${QUICKFIX_LIB_OUTPUT_DIR}")

# Multi-config generators (Visual Studio, Xcode) � set per-config variables
foreach(cfg IN ITEMS Debug Release RelWithDebInfo MinSizeRel)
  string(TOUPPER "${cfg}" cfg_up)
  set("CMAKE_ARCHIVE_OUTPUT_DIRECTORY_${cfg_up}" "${QUICKFIX_LIB_OUTPUT_DIR}")
  set("CMAKE_LIBRARY_OUTPUT_DIRECTORY_${cfg_up}" "${QUICKFIX_LIB_OUTPUT_DIR}")
  set("CMAKE_RUNTIME_OUTPUT_DIRECTORY_${cfg_up}" "${QUICKFIX_LIB_OUTPUT_DIR}")
endforeach()

set(CMAKE_MODULE_PATH ${CMAKE_MODULE_PATH} "${CMAKE_CURRENT_SOURCE_DIR}/cmake/")

include(QuickfixPlatformSettings)
include(QuickfixPrebuildSetup)

# Call cmake with-DHAVE_SSL=ON to compile with SSL. Similarly for others.
option(HAVE_SSL "Build with SSL")
option(HAVE_MYSQL "Build with MySQL")
option(HAVE_POSTGRESQL "Build with PostgreSQL")
option(HAVE_ODBC "Build with ODBC")
option(HAVE_PYTHON3 "Build with default Python3 version")
option(HAVE_RUBY "Build the Ruby binding")
option(HAVE_JAVA "Build the Java binding")
option(ENABLE_TBB_ALLOCATOR "Use TBB scalable allocator for internal containers")

# add option to build shared or static
option(QUICKFIX_SHARED_LIBS "Build using shared libraries" ON)
# add option to build other targets
option(QUICKFIX_EXAMPLES "Build quickfix examples" ON)
option(QUICKFIX_TESTS "Build quickfix tests" ON)

#Make sure that a previous config.h has not undefined HAVE_SSL
if(HAVE_SSL)
# Can set location explicitly, example, cmake -DOPENSSL_ROOT_DIR=/usr/local/ssl -DOPENSSL_LIBRARIES=/usr/local/ssl/lib

find_package(OpenSSL REQUIRED)
include_directories(${OPENSSL_INCLUDE_DIR})

message("-- OPENSSL_INCLUDE_DIR: ${OPENSSL_INCLUDE_DIR}")
message("-- OPENSSL_LIBRARIES: ${OPENSSL_LIBRARIES}")
message("-- OPENSSL_ROOT_DIR: ${OPENSSL_ROOT_DIR}")

message("-- Building with SSL")
endif()

if(HAVE_MYSQL)
find_package(MySQL REQUIRED)
include_directories(${MYSQL_INCLUDE_DIR})

message("-- Building with MySQL")
endif()

if(HAVE_POSTGRESQL)
find_package(PostgreSQL REQUIRED)
include_directories(${PostgreSQL_INCLUDE_DIRS})

message("-- Building with POSTGRESQL")
endif()

if(HAVE_ODBC)
find_package(ODBC REQUIRED)
include_directories(SYSTEM ${ODBC_INCLUDE_DIRS})
set(ODBC_LIBRARIES "ODBC::ODBC")

message("-- Building with ODBC")
endif()

if (HAVE_PYTHON3)
  # Development.Module, not Development: src/python3/CMakeLists.txt deliberately
  # does not link libpython, because an extension module resolves the
  # interpreter's symbols at load time. The include directory is the only thing
  # needed here, and requiring Development would add a dependency on the shared
  # library that nothing links against.
  #
  # FindPythonLibs was what this used, and cmake_minimum_required(VERSION 3.31)
  # above makes CMP0148 NEW, which removes that module -- find_package then fell
  # through to config mode and failed, so -DHAVE_PYTHON3=ON could not configure
  # at all.
  #
  # Interpreter is there only for src/python3/CMakeLists.txt to ask where modules are installed
  # (#108); FindPython keeps it and the headers to one Python.
  find_package(Python3 COMPONENTS Interpreter Development.Module REQUIRED)
  include_directories(${Python3_INCLUDE_DIRS})
endif ()

if (HAVE_RUBY)
  # The interpreter, to ask RbConfig where modules go, and the headers; the module links libruby, as
  # mkmf's does (#118).
  find_package(Ruby 3 REQUIRED)
endif ()

if (HAVE_JAVA)
  # javac and jar for quickfix.jar (UseJava), and jni.h for the JNI library, which links no JVM library: the
  # JVM that loads it provides the JNI functions (#148).
  find_package(Java 21 REQUIRED COMPONENTS Development)
  find_package(JNI REQUIRED)
endif ()

add_subdirectory(src)

if (QUICKFIX_EXAMPLES)
  add_subdirectory(examples)
endif()

configure_file(cmake_config.h.in ${CMAKE_CURRENT_SOURCE_DIR}/src/C++/config.h @ONLY)
configure_file(cmake_config.h.in ${CMAKE_CURRENT_SOURCE_DIR}/include/quickfix/config.h @ONLY)

# QuickFIXVersion.h is generated from project() above, from the same PROJECT_VERSION* variables the
# soname is set from, so it cannot drift from the soname. It exists only in include/quickfix/, the
# quickfix target's INTERFACE include directory, which the install(DIRECTORY src/C++/) rule does
# not cover, so it is installed by name.
configure_file(src/C++/QuickFIXVersion.h.in ${CMAKE_CURRENT_SOURCE_DIR}/include/quickfix/QuickFIXVersion.h @ONLY)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/include/quickfix/QuickFIXVersion.h DESTINATION include/quickfix)

install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/spec/ DESTINATION share/quickfix FILES_MATCHING PATTERN "FIX*.xml")
 
