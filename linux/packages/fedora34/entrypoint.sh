#!/usr/bin/env bash

set -euo pipefail

mkdir -p rpmbuild/SOURCES
cp /work_dir/*.tar.gz ./rpmbuild/SOURCES/

sources=$(ls ./rpmbuild/SOURCES/oldassity-sources-*)
tar_dirname=$(basename ${sources} .tar.gz)
version=$(echo ${tar_dirname} | sed -e 's/oldassity-sources-//g' -e 's/.tar.gz//g' -e 's/-/./g' -e 's/\.[0-9]\++/.r/g')

echo "Oldassity version: ${version}"

buildLevel=2

if [[ "${tar_dirname}" == *alpha* ]]; then
    buildLevel=0
elif [[ "${tar_dirname}" == *beta* ]]; then
    buildLevel=1
fi

echo "Oldassity build level: ${buildLevel}"

#deps=$(ls ./rpmbuild/SOURCES/oldassity-dependencies-*)

sed -i -e "s|TMPL_OLDASSITY_VERSION|${version}|g" oldassity.spec
sed -i -e "s|TMPL_OLDASSITY_SOURCES|${sources}|g" oldassity.spec
sed -i -e "s|TMPL_OLDASSITY_TAR_DIRNAME|${tar_dirname}|g" oldassity.spec
#sed -i -e "s|TMPL_OLDASSITY_DEPENDENCIES|${deps}|g" oldassity.spec

rpmbuild -ba --rpmfcdebug oldassity.spec

cp -rv ./rpmbuild/RPMS /work_dir
cp -rv ./rpmbuild/SRPMS /work_dir
