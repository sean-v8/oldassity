#!/bin/sh

lib="${0%/*}/lib/oldassity"
share="${0%/*}/share/oldassity"

export LD_LIBRARY_PATH="${lib}:${LD_LIBRARY_PATH}"
export OLDASSITY_MODULES_PATH="${OLDASSITY_MODULES_PATH:+${OLDASSITY_MODULES_PATH}:}${AUDACITY_MODULES_PATH:+${AUDACITY_MODULES_PATH}:}${lib}/modules"
export OLDASSITY_PATH="${OLDASSITY_PATH:+${OLDASSITY_PATH}:}${AUDACITY_PATH:+${AUDACITY_PATH}:}${share}"

exec "${0%/*}/bin/oldassity" "$@"
