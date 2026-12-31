set( TARGET mod-flac )

set( SOURCES
      ImportFLAC.cpp
      ExportFLAC.cpp
      FLAC.cpp
)

set( LIBRARIES
   PRIVATE
      lib-import-export-interface
      FLAC::FLAC
      FLAC::FLAC++
)

if ( USE_LIBID3TAG )
      list ( APPEND LIBRARIES PRIVATE libid3tag::libid3tag)
endif()

include(CMakePushCheckState)
include(CheckCXXSourceCompiles)
function(oldassity_check_flac_verbatim)
   cmake_push_check_state(RESET)
   set(CMAKE_REQUIRED_LIBRARIES FLAC::FLAC)
   set(CMAKE_TRY_COMPILE_CONFIGURATION Release)
   if(CMAKE_CONFIGURATION_TYPES)
      # CMake exports only the Release dependency targets to the probe.
      # Generating Debug too would reference missing Conan FLAC targets.
      # Limit the nested project without changing the module's configurations.
      set(CMAKE_CONFIGURATION_TYPES Release)
      list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES CMAKE_CONFIGURATION_TYPES)
   endif()

   unset(OLDASSITY_FLAC_VERBATIM_SUPPORTED CACHE)
   check_cxx_source_compiles([=[
   #include <FLAC/stream_encoder.h>

   extern "C" FLAC_API FLAC__bool FLAC__stream_encoder_disable_constant_subframes(
      FLAC__StreamEncoder *, FLAC__bool);
   extern "C" FLAC_API FLAC__bool FLAC__stream_encoder_disable_fixed_subframes(
      FLAC__StreamEncoder *, FLAC__bool);

   int main() {
      auto *encoder = FLAC__stream_encoder_new();
      if (!encoder)
         return 1;
      const bool ok =
         FLAC__stream_encoder_disable_constant_subframes(encoder, true) &&
         FLAC__stream_encoder_disable_fixed_subframes(encoder, true);
      FLAC__stream_encoder_delete(encoder);
      return ok ? 0 : 1;
   }
   ]=] OLDASSITY_FLAC_VERBATIM_SUPPORTED)
   cmake_pop_check_state()
endfunction()

oldassity_check_flac_verbatim()

if(NOT OLDASSITY_FLAC_VERBATIM_SUPPORTED)
   message(WARNING "Uncompressed FLAC export is unavailable: encoder capability test failed")
endif()

oldassity_module( ${TARGET} "${SOURCES}" "${LIBRARIES}" "" "" )
if(OLDASSITY_FLAC_VERBATIM_SUPPORTED)
   target_compile_definitions(${TARGET} PRIVATE OLDASSITY_FLAC_VERBATIM_SUPPORTED)
endif()
