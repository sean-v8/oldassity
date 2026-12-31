# Run with cmake -P tests/OldassityVersion.cmake from the source root.
function( check_version date display numeric )
   set( __TDATE__ "${date}" )
   if( ARGC GREATER 3 )
      set( OLDASSITY_RELEASE_TAG "${ARGV3}" )
   endif()
   include( "${CMAKE_CURRENT_LIST_DIR}/../cmake-proxies/cmake-modules/OldassityVersion.cmake" )
   if( NOT OLDASSITY_DISPLAY_VERSION STREQUAL display OR
       NOT OLDASSITY_INFO_VERSION STREQUAL numeric )
      message( FATAL_ERROR "Expected ${display} (${numeric}), got ${OLDASSITY_DISPLAY_VERSION} (${OLDASSITY_INFO_VERSION})" )
   endif()
endfunction()

check_version( 20261231 "26.12-dev-20261231" "26.12.0" )
check_version( 20270101 "27.01-dev-20270101" "27.1.0" )
# A build that finishes next month still belongs to its original run.
check_version( 20270201 "27.01" "27.1.0" "27.01" )
check_version( 20270905 "27.09" "27.9.0" "27.09" )
