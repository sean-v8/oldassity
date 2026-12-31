set( TARGET mod-cl )

set( SOURCES
      ExportCL.cpp
      CL.cpp
)

set( LIBRARIES
   PRIVATE
      Oldassity
)

if ( USE_LIBID3TAG )
      list ( APPEND LIBRARIES PRIVATE libid3tag::libid3tag)
endif()

oldassity_module( ${TARGET} "${SOURCES}" "${LIBRARIES}" "" "" )
