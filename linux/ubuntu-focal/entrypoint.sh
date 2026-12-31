#!/usr/bin/env bash

conan --version

if [ ! -d "oldassity" ]
then
    git clone https://github.com/sean-v8/oldassity
fi

mkdir -p build

cd build

cmake_options=(
    -G "Unix Makefiles"
    -DCMAKE_BUILD_TYPE=Release
    -Doldassity_lib_preference=system # Change the libs default to 'system'
    -Doldassity_obey_system_dependencies=On # And force it!
    -Doldassity_use_wxwidgets=local # wxWidgets 3.1 is not available
    -Doldassity_use_expat=system
    -Doldassity_use_lame=system
    -Doldassity_use_sndfile=system
    -Doldassity_use_soxr=system
    -Doldassity_use_portaudio=local # System portaudio is not yet usable
    -Doldassity_use_sqlite=local # We prefer using the latest version of SQLite
    -Doldassity_use_ffmpeg=loaded
    -Doldassity_use_id3tag=system # This library has bugs, that are fixed in *local* version
    -Doldassity_use_mad=system # This library has bugs, that are fixed in *local* version
    -Doldassity_use_nyquist=local # This library is not available
    -Doldassity_use_vamp=local # The dev package for this library is not available
    -Doldassity_use_ogg=system
    -Doldassity_use_vorbis=system
    -Doldassity_use_flac=system
    -Doldassity_use_lv2=system
    -Doldassity_use_midi=system
    -Doldassity_use_portmixer=local # This library is not available
    -Doldassity_use_portsmf=system
    -Doldassity_use_sbsms=local # We prefer using the latest version of sbsms
    -Doldassity_use_soundtouch=system
    -Doldassity_use_twolame=system
    -Doldassity_has_networking=yes
    -Doldassity_use_curl=system
)

cmake "${cmake_options[@]}" ../oldassity

exit_status=$?

if [ $exit_status -ne 0 ]; then
    exit $exit_status
fi

make -j`nproc`

cd bin/Release
mkdir -p "Portable Settings"

ls -la .
