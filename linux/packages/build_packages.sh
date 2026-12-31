#!/usr/bin/env bash

set -euxo pipefail

scriptLocation=$(dirname "$(readlink -f "$0")")
oldassityLocation=$(readlink -f "$scriptLocation/../..")
workDir="$scriptLocation/work_dir"

mkdir -p "$workDir"

pushd "$workDir"

../prepare_offline_dependencies.sh

# Use only tracked sources, with the same directory name as the archive.
git -C "$oldassityLocation" archive --format=tar.gz \
    --prefix=oldassity-sources-3.4.2/ HEAD >oldassity-sources-3.4.2.tar.gz

for distro in "$@"
do
    echo "Building $distro"

    imageName="oldassity-packaging-$distro"

    docker build -t $imageName "$scriptLocation/$distro"
    docker run -ti --volume=$workDir:/work_dir --rm --network none $imageName
done

rm oldassity-sources-3.4.2.tar.gz

popd

cp -r $workDir/* ./
rm -R "$workDir"
