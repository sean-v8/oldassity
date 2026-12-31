set( TARGET mod-aup )

set( SOURCES
      ImportAUP.cpp
      AUP.cpp
)

set( LIBRARIES
   PRIVATE
      Oldassity
)

oldassity_module( ${TARGET} "${SOURCES}" "${LIBRARIES}" "" "" )
