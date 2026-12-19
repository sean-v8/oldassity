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
set(CMAKE_REQUIRED_LIBRARIES FLAC::FLAC FLAC::FLAC++)
check_cxx_source_compiles([=[
   #include <FLAC++/encoder.h>
   extern "C" FLAC_API FLAC__bool FLAC__stream_encoder_disable_constant_subframes(
      FLAC__StreamEncoder *, FLAC__bool);
   extern "C" FLAC_API FLAC__bool FLAC__stream_encoder_disable_fixed_subframes(
      FLAC__StreamEncoder *, FLAC__bool);
   struct Encoder : FLAC::Encoder::File {
      bool Configure() {
         return FLAC__stream_encoder_disable_constant_subframes(encoder_, true) &&
            FLAC__stream_encoder_disable_fixed_subframes(encoder_, true);
      }
   };
   int main() { Encoder encoder; return encoder.Configure() ? 0 : 1; }
]=] OLDASSITY_FLAC_VERBATIM_SUPPORTED)
cmake_pop_check_state()

audacity_module( ${TARGET} "${SOURCES}" "${LIBRARIES}" "" "" )
if(OLDASSITY_FLAC_VERBATIM_SUPPORTED)
   target_compile_definitions(${TARGET} PRIVATE OLDASSITY_FLAC_VERBATIM_SUPPORTED)
endif()
