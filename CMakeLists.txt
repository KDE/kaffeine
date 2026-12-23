cmake_minimum_required(VERSION 3.16)

project(kaffeine)

set(KAFFEINE_MAJOR_VERSION 2)
set(KAFFEINE_MINOR_VERSION 1)
set(KAFFEINE_PATCH_VERSION 0)

# comment/uuncomment below if either the version is a production or a development one
#set(KAFFEINE_EXTRA_VERSION -git)

set(KAFFEINE_VERSION
  ${KAFFEINE_MAJOR_VERSION}.${KAFFEINE_MINOR_VERSION}.${KAFFEINE_PATCH_VERSION}${KAFFEINE_EXTRA_VERSION})

option(BUILD_TOOLS "Build the helper tools" OFF)
option(ENABLE_VLC_BACKEND "Build the libVLC media backend" ON)
option(ENABLE_FFMPEG_BACKEND "Build the FFmpeg media backend (EXPERIMENTAL!)" OFF)

set(HAVE_FFMPEG_BACKEND FALSE)

set(QT_MIN_VERSION "6.6.0")
set(KF6_MIN_VERSION "6.0.0")

find_package(ECM ${KF6_MIN_VERSION} REQUIRED NO_MODULE)
set(CMAKE_MODULE_PATH ${ECM_MODULE_PATH} "${CMAKE_CURRENT_SOURCE_DIR}/cmake/modules")

set(KDE_COMPILERSETTINGS_LEVEL 5.84.0)

include(KDEInstallDirs)
include(KDECMakeSettings)
include(KDECompilerSettings)
include(FeatureSummary)
include(ECMInstallIcons)
include(CheckIncludeFiles)

# Instruct CMake to run moc automatically when needed.
set(CMAKE_AUTOMOC ON)

# Find Qt modules
find_package(Qt6 ${QT_MIN_VERSION} CONFIG COMPONENTS
     Core
     Widgets
     Network
     Sql
)
set_package_properties(Qt6 PROPERTIES
    TYPE REQUIRED
    PURPOSE "Required application components"
)

# Find KDE modules
find_package(KF6 ${KF6_MIN_VERSION} COMPONENTS
    CoreAddons
    I18n
    WidgetsAddons
    WindowSystem
    XmlGui
    KIO
    Solid
    DBusAddons
)
set_package_properties(KF6 PROPERTIES
    TYPE REQUIRED
    PURPOSE "Required application components"
)

find_package(KF6DocTools ${KF6_MIN_VERSION} QUIET)
if (CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
    find_package(Inotify)
    link_directories(/usr/local/lib)
endif()

if(ENABLE_VLC_BACKEND)
  find_package(VLC 3.0 REQUIRED)
  add_feature_info(VLCBackend ENABLE_VLC_BACKEND
    "libVLC media backend for video playback")
endif()

if(ENABLE_FFMPEG_BACKEND)
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(FFMPEG QUIET IMPORTED_TARGET
      libavformat>=61.1
      libavcodec>=61.3
      libavutil>=59.8
      libswscale>=8.1
      libswresample>=5.1
      libavfilter>=9
      libavdevice>=60
      alsa)
  endif()
  if(PkgConfig_FOUND AND FFMPEG_FOUND)
    set(HAVE_FFMPEG_BACKEND TRUE)
  else()
    message(STATUS "FFmpeg backend disabled: required FFmpeg/ALSA development libraries were not found")
  endif()
endif()
add_feature_info(FFmpegBackend HAVE_FFMPEG_BACKEND
  "FFmpeg media backend for video playback")

if(NOT ENABLE_VLC_BACKEND AND NOT HAVE_FFMPEG_BACKEND)
  message(FATAL_ERROR "No usable media backend found. Enable libVLC or install the FFmpeg/ALSA development libraries.")
endif()

feature_summary(WHAT ALL INCLUDE_QUIET_PACKAGES FATAL_ON_MISSING_REQUIRED_PACKAGES)

if(CMAKE_SYSTEM_NAME MATCHES "FreeBSD")
  # FreeBSD has a fully-working v4l, but needs help finding it
  unset(_dvb_headers)
  find_package(Libdvbv5)
  if (Libdvbv5_FOUND)
    find_path(_dvb_headers
      NAMES dmx.h
      PATH_SUFFIXES dvb linux/dvb
    )
    if(_dvb_headers)
      include_directories(${_dvb_headers})
    endif()
  endif()
  if(NOT _dvb_headers)
    include_directories(${CMAKE_CURRENT_SOURCE_DIR}/include)
  endif()
else()
  # Linux (and others) have a weird copy of v4l headers to use
  include_directories(${CMAKE_CURRENT_SOURCE_DIR}/include)
endif()
include_directories(${CMAKE_BINARY_DIR} ${VLC_INCLUDE_DIRS})

check_include_files(${CMAKE_CURRENT_SOURCE_DIR}/include/frontend.h HAVE_DVB)

if(NOT HAVE_DVB)
  MESSAGE(STATUS "Disabled features:\nDVB  Digital television support for Linux\n")
  set(HAVE_DVB 0)
else()
  set(HAVE_DVB 1)
endif(NOT HAVE_DVB)

if(HAVE_DVB)
  find_package(Libdvbv5)
  if(NOT Libdvbv5_FOUND)
    set(HAVE_LIBDVBV5 0)
    set(HAVE_DVB 0)
    message(STATUS "Disabled features:\nDVB  Digital television support for Linux, as libdvbv5 was not found.\n")
  endif(NOT Libdvbv5_FOUND)
endif(HAVE_DVB)

add_subdirectory(deviceactions)
add_subdirectory(icons)
add_subdirectory(src)

ki18n_install(po)

if(TARGET KF6::DocTools)
  add_subdirectory(doc)

  # kdoctools_install(po) creates handbook/manpage targets for every
  # translation under po/, but some translations reference DocBook entity
  # files that the installed kdoctools does not ship (e.g. missing language
  # customization), which makes meinproc6 fail and breaks the whole build.
  # Probe each language with meinproc6 --check and only feed the validated
  # ones into the doc build, so unsupported translations are skipped with a
  # STATUS message instead of failing the build.
  find_program(KAFFEINE_MEINPROC6 meinproc6)
  if(NOT KAFFEINE_MEINPROC6)
    get_target_property(KAFFEINE_MEINPROC6 KF6::meinproc6 IMPORTED_LOCATION)
  endif()

  if(KAFFEINE_MEINPROC6)
    set(_kaffeine_po_filtered "${CMAKE_CURRENT_BINARY_DIR}/po-docs-filtered")
    file(REMOVE_RECURSE "${_kaffeine_po_filtered}")
    file(MAKE_DIRECTORY "${_kaffeine_po_filtered}")

    file(GLOB _kaffeine_lang_dirs RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}/po"
         "${CMAKE_CURRENT_SOURCE_DIR}/po/*")
    foreach(_lang ${_kaffeine_lang_dirs})
      if(NOT IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/po/${_lang}")
        continue()
      endif()

      file(GLOB_RECURSE _lang_docbooks "${CMAKE_CURRENT_SOURCE_DIR}/po/${_lang}/docs/*.docbook")
      if(NOT _lang_docbooks)
        continue()
      endif()

      set(_lang_ok TRUE)
      foreach(_docbook ${_lang_docbooks})
        execute_process(
          COMMAND "${KAFFEINE_MEINPROC6}" --check --stdout "${_docbook}"
          OUTPUT_QUIET
          ERROR_QUIET
          RESULT_VARIABLE _probe_result
        )
        if(NOT _probe_result EQUAL 0)
          set(_lang_ok FALSE)
          break()
        endif()
      endforeach()

      if(_lang_ok)
        # Symlink supported languages into a filtered po dir; CMake 3.16 has
        # no file(CREATE_LINK), but cmake -E create_symlink works everywhere.
        execute_process(COMMAND "${CMAKE_COMMAND}" -E create_symlink
          "${CMAKE_CURRENT_SOURCE_DIR}/po/${_lang}"
          "${_kaffeine_po_filtered}/${_lang}")
      else()
        message(STATUS "Skipping doc translation with unsupported DocBook entities: ${_lang}")
      endif()
    endforeach()

    kdoctools_install("${_kaffeine_po_filtered}")
  else()
    message(WARNING "meinproc6 not found; skipping translated documentation")
  endif()
endif()

if(BUILD_TOOLS)
  add_subdirectory(tools)
endif(BUILD_TOOLS)
