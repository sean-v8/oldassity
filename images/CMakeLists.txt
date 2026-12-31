
set( TARGET images )
set( TARGET_ROOT ${topdir}/images )

message( STATUS "========== Configuring ${TARGET} ==========" )

def_vars()

# This isn't really a target...

list( APPEND PIXMAPS
   ${_SRCDIR}/gnome-mime-application-x-audacity-project.xpm
   ${_SRCDIR}/icons/16x16/oldassity16.xpm
   ${_SRCDIR}/icons/32x32/oldassity32.xpm
   ${_SRCDIR}/icons/48x48/oldassity.xpm
)

if( NOT CMAKE_SYSTEM_NAME MATCHES "Darwin" )
   if( NOT "${CMAKE_GENERATOR}" MATCHES "Visual Studio*")
      install( FILES "${_SRCDIR}/oldassity.svg"
               DESTINATION "${_DATADIR}/icons/hicolor/scalable/apps" )
      if( CMAKE_SYSTEM_NAME STREQUAL "Linux" )
         foreach( size 16 22 24 32 48 )
            install( FILES "${_SRCDIR}/icons/${size}x${size}/oldassity.png"
                     DESTINATION "${_DATADIR}/icons/hicolor/${size}x${size}/apps" )
         endforeach()
      else()
         install( DIRECTORY "${_SRCDIR}/icons/"
                  DESTINATION "${_DATADIR}/icons/hicolor"
                  FILES_MATCHING PATTERN "*.png" )
         install( FILES ${PIXMAPS}
                  DESTINATION "${_DATADIR}/pixmaps" )
      endif()
   endif()
endif()

