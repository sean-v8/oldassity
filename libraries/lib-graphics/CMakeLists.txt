#[[
A library responsible for custom rendering in Audacity
]]#

set( SOURCES
   FrameStatistics.cpp
   FrameStatistics.h
)
set( LIBRARIES
   PRIVATE
      lib-utility-interface
)
oldassity_library( lib-graphics "${SOURCES}" "${LIBRARIES}"
   "" ""
)
