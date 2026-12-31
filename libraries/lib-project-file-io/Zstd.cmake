# Keep native packages self-contained. Neither Xcode nor MSVC provides Zstd.
add_library(oldassity_zstd INTERFACE)
if(APPLE OR WIN32)
   include(FetchContent)
   FetchContent_Declare(oldassity_zstd_src
      URL https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz
      URL_HASH SHA256=eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3
   )
   FetchContent_MakeAvailable(oldassity_zstd_src)
   set(ZSTD_BUILD_PROGRAMS OFF)
   set(ZSTD_BUILD_TESTS OFF)
   set(ZSTD_BUILD_SHARED OFF)
   set(ZSTD_BUILD_STATIC ON)
   add_subdirectory("${oldassity_zstd_src_SOURCE_DIR}/build/cmake"
                    "${oldassity_zstd_src_BINARY_DIR}" EXCLUDE_FROM_ALL)
   # Drop the legacy link interface inherited from Oldassity before Zstd exports its targets.
   set_property(TARGET libzstd_static PROPERTY LINK_INTERFACE_LIBRARIES)
   set_target_properties(libzstd_static PROPERTIES POSITION_INDEPENDENT_CODE ON)
   target_link_libraries(oldassity_zstd INTERFACE libzstd_static)
   if(APPLE)
      set(zstd_license_dir "${_APPDIR}/Resources/licenses")
   else()
      set(zstd_license_dir "licenses")
   endif()
   install(FILES "${oldassity_zstd_src_SOURCE_DIR}/LICENSE"
      DESTINATION "${zstd_license_dir}" RENAME zstd.txt)
else()
   find_path(OLDASSITY_ZSTD_INCLUDE_DIR zstd.h)
   find_library(OLDASSITY_ZSTD_LIBRARY NAMES zstd)
   if(NOT OLDASSITY_ZSTD_INCLUDE_DIR OR NOT OLDASSITY_ZSTD_LIBRARY)
      message(FATAL_ERROR "Zstandard headers and library required. On Ubuntu install libzstd-dev.")
   endif()
   target_include_directories(oldassity_zstd INTERFACE "${OLDASSITY_ZSTD_INCLUDE_DIR}")
   target_link_libraries(oldassity_zstd INTERFACE "${OLDASSITY_ZSTD_LIBRARY}")
endif()
