# conan_package_options variable can be used to pass additional options to the conan install command.
if( NOT CMAKE_SYSTEM_NAME MATCHES "Windows|Darwin" )
   if( NOT libjpeg_turbo_probed )
      message(STATUS "Probing for libjpeg-turbo 3")
      find_package(libjpeg-turbo 3 QUIET)
      set(libjpeg_turbo_probed True CACHE INTERNAL "")
      mark_as_advanced(libjpeg_turbo_probed)

      if(TARGET libjpeg-turbo::jpeg AND NOT ${_OPT}force_local_jpeg)
         message(STATUS "Found libjpeg-turbo 3")
         message(STATUS "Forcing system version of libjpeg-turbo 3")
         set( ${_OPT}use_jpeg "system" CACHE STRING "Use system libjpeg-turbo" FORCE )
      endif()
   endif()
endif()

oldassity_find_package(ZLIB REQUIRED)
oldassity_find_package(PNG QUIET CONAN_PACKAGE_NAME libpng)
oldassity_find_package(JPEG QUIET CONAN_PACKAGE_NAME libjpeg-turbo)

oldassity_find_package(EXPAT REQUIRED)

oldassity_find_package(wxWidgets REQUIRED FIND_PACKAGE_OPTIONS COMPONENTS adv base core html qa xml net)

oldassity_find_package(libmp3lame REQUIRED)

oldassity_find_package(mpg123 OPTION_NAME libmpg123)

oldassity_find_package(libid3tag)

oldassity_find_package(WavPack)
oldassity_find_package(Ogg OPTION_NAME libogg)
oldassity_find_package(FLAC OPTION_NAME libflac)
oldassity_find_package(Opus OPTION_NAME libopus)
oldassity_find_package(opusfile OPTION_NAME opusfile)
oldassity_find_package(Vorbis OPTION_NAME libvorbis)
oldassity_find_package(SndFile CONAN_PACKAGE_NAME libsndfile OPTION_NAME libsndfile)

# Allow building with ASIO for windows users
cmake_dependent_option(
   ${_OPT}has_asio_support
   "Build Oldassity with ASIO support"
   False
   "WIN32 AND IS_64BIT"
   False
)

# Conan expects Python boolean, CMake will convert values to
# ON/OFF

if( ${_OPT}has_asio_support )
   list(APPEND conan_package_options "use_asio=True")
endif()

if(UNIX AND NOT APPLE)
   find_package(JACK QUIET)

   if( JACK_FOUND )
      list(APPEND conan_package_options  "use_jack=True")
   endif()
endif()

oldassity_find_package(PortAudio REQUIRED)

if( ${_OPT}has_networking )
   oldassity_find_package(ThreadPool REQUIRED)
   oldassity_find_package(CURL REQUIRED CONAN_PACKAGE_NAME libcurl)
endif()

oldassity_find_package(RapidJSON REQUIRED)

# The bundled PortMidi r234 recipe fails under the C23 compiler default.
# Prefer the distribution library on Linux when available. Respect explicit
# choices (including off) and retain Conan as a fallback on other systems.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT DEFINED oldassity_use_midi)
   find_path(portmidi_INCLUDE_DIR portmidi.h)
   find_library(portmidi_LIBRARIES NAMES portmidi)
   if(portmidi_INCLUDE_DIR AND portmidi_LIBRARIES)
      set(oldassity_use_midi system CACHE STRING "Use system PortMidi")
   endif()
endif()

if("${oldassity_use_midi}" STREQUAL "system")
   oldassity_find_package(PortMidi OPTION_NAME midi FIND_PACKAGE_OPTIONS MODULE)
else()
   oldassity_find_package(PortMidi OPTION_NAME midi)
endif()

if(${_OPT}has_crashreports)
   oldassity_find_package(breakpad REQUIRED)
   if(${_OPT}crashreport_backend STREQUAL crashpad)
      oldassity_find_package(crashpad REQUIRED)
   endif()
endif()

if(${_OPT}has_vst3)
   oldassity_find_package(vst3sdk REQUIRED)
endif()

if( ${_OPT}has_tests )
   oldassity_find_package(Catch2 REQUIRED)
endif()

if(NOT CMAKE_SYSTEM_NAME MATCHES "Darwin|Windows")
   find_package(libuuid REQUIRED)
endif()
