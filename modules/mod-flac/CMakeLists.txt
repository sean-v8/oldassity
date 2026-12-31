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
cmake_push_check_state(RESET)

set(CMAKE_REQUIRED_LIBRARIES FLAC::FLAC)
set(CMAKE_TRY_COMPILE_CONFIGURATION Release)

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

if(NOT OLDASSITY_FLAC_VERBATIM_SUPPORTED)
   message(WARNING "Uncompressed FLAC export is unavailable: encoder capability test failed")
endif()

oldassity_module( ${TARGET} "${SOURCES}" "${LIBRARIES}" "" "" )
if(OLDASSITY_FLAC_VERBATIM_SUPPORTED)
   target_compile_definitions(${TARGET} PRIVATE OLDASSITY_FLAC_VERBATIM_SUPPORTED)
endif()
