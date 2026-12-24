# remmina-plugin-ard - a plugin for The Remmina GTK+ Remote Desktop Client
#
# Copyright (C) 2026 Remmina ARD plugin authors
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; either version 2 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software
# Foundation, Inc., 51 Franklin Street, Fifth Floor,
# Boston, MA  02110-1301, USA.
#
# In addition, as a special exception, the copyright holders give
# permission to link the code of portions of this program with the
# OpenSSL library under certain conditions as described in each
# individual source file, and distribute linked combinations
# including the two.
#
# This plugin is based on the work, uses concepts and findings of the iShareScreen
# project (https://github.com/renegadelink/iShareScreen)



set(REMMINA_PLUGIN_ARD_SRCS
	ard.c
	ard_protocol.c
	ard_crypto.c
	ard_media.c
	ard_srtp.c
	ard_avc.c
	ard_decode.c
	ard_audio.c
	ard_sink.c
)

add_library(remmina-plugin-ard MODULE ${REMMINA_PLUGIN_ARD_SRCS})
set_target_properties(remmina-plugin-ard PROPERTIES PREFIX "")
set_target_properties(remmina-plugin-ard PROPERTIES NO_SONAME 1)

include_directories(${REMMINA_COMMON_INCLUDE_DIRS})

# ── FFmpeg (video H.264 path) ─────────────────────────────────────────
# The audio (AAC-ELD-SBR) decode is NOT on FFmpeg any more: it uses
# Fraunhofer libfdk-aac loaded at RUN TIME with dlopen() (see
# ard_audio.c / FDK_AAC.md), so it is an optional, separately-shipped
# dependency and adds no NEEDED entry here.  FFmpeg remains a hard
# NEEDED dependency for the video path only (H.264: libavcodec;
# downscale: libswscale).
#
# Headers: libswscale is only in the workspace prefix (no system -dev
# package on noble); libavutil/libavcodec headers are in the system
# multilib include dir.
#
# Link: we bind to the runtime .so by exact soname. Noble (24.04) ships
# .so.7/.so.58/.so.60; other releases differ. Override via:
#   -DARD_FFMPEG_SWSCALE_LIB="/path/to/libswscale.so.X"
#   -DARD_FFMPEG_AVUTIL_LIB="/path/to/libavutil.so.X"
#   -DARD_FFMPEG_AVCODEC_LIB="/path/to/libavcodec.so.X"
# or pass plain soname links:
#   -DARD_FFMPEG_SWSCALE_LIB="-l:libswscale.so.8"

# FFmpeg is located with pkg-config (works on Ubuntu, Fedora, the Flatpak
# SDKs, ...).  The plugin then links the system library names pkg-config
# reports, so the NEEDED entries are the sonames of the FFmpeg you build
# against — which MUST be the FFmpeg that Remmina's run time provides (e.g.
# inside the Remmina Flatpak, build in the matching SDK).
#
# Escape hatch / legacy behaviour: if any ARD_FFMPEG_*_LIB is given, or
# pkg-config cannot find FFmpeg, bind to an exact soname instead (defaults
# are Ubuntu 24.04 "noble": .so.7/.so.58/.so.60):
#   -DARD_FFMPEG_SWSCALE_LIB="-l:libswscale.so.8"  (or an absolute path)
#   -DARD_FFMPEG_AVUTIL_LIB=...  -DARD_FFMPEG_AVCODEC_LIB=...
find_package(PkgConfig QUIET)
set(_ard_have_ffmpeg_pc FALSE)
if(PkgConfig_FOUND AND NOT DEFINED ARD_FFMPEG_SWSCALE_LIB
		AND NOT DEFINED ARD_FFMPEG_AVUTIL_LIB
		AND NOT DEFINED ARD_FFMPEG_AVCODEC_LIB)
	pkg_check_modules(ARD_FFMPEG QUIET libavcodec libavutil libswscale)
	if(ARD_FFMPEG_FOUND)
		set(_ard_have_ffmpeg_pc TRUE)
	endif()
endif()

if(_ard_have_ffmpeg_pc)
	message(STATUS "ARD: FFmpeg via pkg-config: avcodec ${ARD_FFMPEG_libavcodec_VERSION}, "
		"swscale ${ARD_FFMPEG_libswscale_VERSION}, avutil ${ARD_FFMPEG_libavutil_VERSION}")
	target_include_directories(remmina-plugin-ard SYSTEM PRIVATE ${ARD_FFMPEG_INCLUDE_DIRS})
	set(_ard_ffmpeg_libs ${ARD_FFMPEG_LINK_LIBRARIES})
else()
	set(_ard_ffmpeg_swscale_inc
		"${CMAKE_CURRENT_SOURCE_DIR}/../../../deps/prefix/usr/include/x86_64-linux-gnu"
		/usr/include/x86_64-linux-gnu)
	foreach(_d ${_ard_ffmpeg_swscale_inc})
		if(EXISTS "${_d}")
			target_include_directories(remmina-plugin-ard SYSTEM PRIVATE "${_d}")
		endif()
	endforeach()
	if(NOT DEFINED ARD_FFMPEG_SWSCALE_LIB)
		set(ARD_FFMPEG_SWSCALE_LIB "-l:libswscale.so.7")
	endif()
	if(NOT DEFINED ARD_FFMPEG_AVUTIL_LIB)
		set(ARD_FFMPEG_AVUTIL_LIB "-l:libavutil.so.58")
	endif()
	if(NOT DEFINED ARD_FFMPEG_AVCODEC_LIB)
		set(ARD_FFMPEG_AVCODEC_LIB "-l:libavcodec.so.60")
	endif()
	set(_ard_ffmpeg_libs "${ARD_FFMPEG_SWSCALE_LIB}" "${ARD_FFMPEG_AVUTIL_LIB}" "${ARD_FFMPEG_AVCODEC_LIB}")
endif()

# ── PulseAudio (remote-audio sink, hard link) ─────────────────────────
# libpulse0 is a hard dependency of Remmina itself (RDP audio) and of
# stock desktop targets, so a plain NEEDED is safe. pkg-config `pulse`.
# Headers: prefix (no system libpulse-dev on noble).
find_package(PkgConfig QUIET)
pkg_check_modules(PULSEAUDIO REQUIRED libpulse)
target_include_directories(remmina-plugin-ard SYSTEM PRIVATE
	${PULSEAUDIO_INCLUDE_DIRS}
)

# ── Prefix headers (no system -dev package on noble) ──────────────────
# The workspace prefix carries runtime-only headers (e.g. pulse/) that
# have no system lib*-dev on noble; add the bare prefix include dir so
# those resolve.  FFmpeg headers (libavcodec/libavutil/libswscale) live
# in the system multilib include dir above.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../../deps/prefix/usr/include")
	target_include_directories(remmina-plugin-ard SYSTEM PRIVATE
		"${CMAKE_CURRENT_SOURCE_DIR}/../../../deps/prefix/usr/include")
endif()

# dl: dlopen()/dlsym()/dlerror()/dlclose() for the OPTIONAL libfdk-aac
# (audio) — resolved at run time, so no -lfdk-aac NEEDED entry.
target_link_libraries(remmina-plugin-ard ${REMMINA_COMMON_LIBRARIES} ${OPENSSL_LIBRARIES}
	${PULSEAUDIO_LIBRARIES}
	${_ard_ffmpeg_libs}
	"${CMAKE_DL_LIBS}")

install(TARGETS remmina-plugin-ard DESTINATION ${REMMINA_PLUGINDIR})

install(FILES
    scalable/emblems/org.remmina.Remmina-ard-ssh-symbolic.svg
    scalable/emblems/org.remmina.Remmina-ard-symbolic.svg
    DESTINATION ${APPICONSCALE_EMBLEMS_DIR})

if(WITH_ICON_CACHE)
    gtk_update_icon_cache("${REMMINA_DATADIR}/icons/hicolor")
endif()
