set( TARGET mod-lof )

set( SOURCES
      ImportLOF.cpp
      LOF.cpp
)

set( LIBRARIES
   PRIVATE
      Oldassity
)

oldassity_module( ${TARGET} "${SOURCES}" "${LIBRARIES}" "" "" )
