# A monthly build may run in another time zone or finish next month.
# Use the workflow tag verbatim, even for build-only artifacts.
if( DEFINED OLDASSITY_RELEASE_TAG )
   set( OLDASSITY_MONTH "${OLDASSITY_RELEASE_TAG}" )
   set( OLDASSITY_DISPLAY_VERSION "${OLDASSITY_MONTH}" )
else()
   # Use the same configure date as the module compatibility stamp.
   string( SUBSTRING "${__TDATE__}" 2 2 OLDASSITY_YEAR )
   string( SUBSTRING "${__TDATE__}" 4 2 OLDASSITY_MONTH_NUMBER )
   set( OLDASSITY_MONTH "${OLDASSITY_YEAR}.${OLDASSITY_MONTH_NUMBER}" )
   set( OLDASSITY_DISPLAY_VERSION "${OLDASSITY_MONTH}-dev-${__TDATE__}" )
endif()

if( NOT OLDASSITY_MONTH MATCHES "^([0-9][0-9])[.](0[1-9]|1[0-2])$" )
   message( FATAL_ERROR "Expected an Oldassity release tag in YY.MM format (01 through 12)" )
endif()
# Native version resources require decimal numbers, including in August/September.
set( OLDASSITY_YEAR "${CMAKE_MATCH_1}" )
set( OLDASSITY_MONTH_NUMBER "${CMAKE_MATCH_2}" )
string( REGEX REPLACE "^0" "" OLDASSITY_YEAR "${OLDASSITY_YEAR}" )
string( REGEX REPLACE "^0" "" OLDASSITY_MONTH_NUMBER "${OLDASSITY_MONTH_NUMBER}" )
set( OLDASSITY_INFO_VERSION "${OLDASSITY_YEAR}.${OLDASSITY_MONTH_NUMBER}.0" )
message( STATUS "Oldassity ${OLDASSITY_DISPLAY_VERSION}" )
