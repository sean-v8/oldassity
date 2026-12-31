#[[
Provides audio file information via libsndfile
]]

set( SOURCES
   FileFormats.cpp
   FileFormats.h
)
set( LIBRARIES
   PUBLIC
      SndFile::sndfile
      lib-math-interface
)
oldassity_library( lib-file-formats "${SOURCES}" "${LIBRARIES}"
   "" ""
)
