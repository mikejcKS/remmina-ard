# Standalone build of the Remmina ARD plugin.
#
# Builds ONLY remmina-plugin-ard.so, against Remmina's public plugin headers,
# without configuring (or needing the dependencies of) the rest of Remmina.
# You only need a Remmina SOURCE checkout of the release you run (headers
# only; nothing from it is compiled):
#
#   git clone --branch v1.4.44 --depth 1 https://gitlab.com/Remmina/Remmina.git remmina
#   cmake -S . -B build -DREMMINA_SOURCE_DIR=$PWD/remmina
#   cmake --build build
#
# ./build.sh does exactly this.  The in-tree build (overlaying src/ onto
# remmina/plugins/ard) still works: src/CMakeLists.txt is unchanged in that
# respect.

cmake_minimum_required(VERSION 3.10)
project(remmina-plugin-ard C)

set(REMMINA_SOURCE_DIR "" CACHE PATH
	"Remmina source tree (provides plugins/common/remmina_plugin.h and src/include/remmina/)")
set(REMMINA_RUNTIME_LOCALEDIR "/usr/share/locale" CACHE STRING
	"Locale dir the plugin binds its gettext domain to at run time (Flatpak: /app/share/locale)")
set(REMMINA_PLUGINDIR "${CMAKE_INSTALL_PREFIX}/lib/remmina/plugins" CACHE PATH
	"Where 'install' puts remmina-plugin-ard.so")
set(APPICONSCALE_EMBLEMS_DIR "${CMAKE_INSTALL_PREFIX}/share/icons/hicolor/scalable/emblems" CACHE PATH
	"Where 'install' puts the emblem icons")

if(NOT EXISTS "${REMMINA_SOURCE_DIR}/plugins/common/remmina_plugin.h")
	message(FATAL_ERROR
		"Set -DREMMINA_SOURCE_DIR=<Remmina source tree> "
		"(expected ${REMMINA_SOURCE_DIR}/plugins/common/remmina_plugin.h)")
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Release)
endif()
add_definitions(-D_GNU_SOURCE)

find_package(PkgConfig REQUIRED)
pkg_check_modules(GTK3 REQUIRED gtk+-3.0)
find_package(OpenSSL REQUIRED)
find_package(ZLIB REQUIRED)
find_package(Threads REQUIRED)

# The plugin reports Remmina's own version as its version.
file(READ "${REMMINA_SOURCE_DIR}/CMakeLists.txt" _remmina_cmake)
if(_remmina_cmake MATCHES "project\\([ \t\r\n]*Remmina[ \t\r\n]+VERSION[ \t]+([0-9][0-9.]*)")
	set(Remmina_VERSION "${CMAKE_MATCH_1}")
else()
	message(FATAL_ERROR "Cannot determine the Remmina version from ${REMMINA_SOURCE_DIR}/CMakeLists.txt")
endif()
message(STATUS "Building against Remmina ${Remmina_VERSION}")

include(CheckSymbolExists)
check_symbol_exists(malloc_trim "malloc.h" HAVE_MALLOC_TRIM)

# Minimal stand-in for Remmina's generated config.h (only what the plugin
# and remmina_plugin.h use).
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/cmake/config.h.in"
	"${CMAKE_CURRENT_BINARY_DIR}/generated/config.h")

set(REMMINA_COMMON_INCLUDE_DIRS
	${GTK3_INCLUDE_DIRS}
	"${REMMINA_SOURCE_DIR}/plugins"
	"${REMMINA_SOURCE_DIR}/src/include"
	"${CMAKE_CURRENT_BINARY_DIR}/generated")
set(REMMINA_COMMON_LIBRARIES ${GTK3_LINK_LIBRARIES} ${ZLIB_LIBRARIES} ${CMAKE_THREAD_LIBS_INIT})

add_subdirectory(src plugin-ard)
