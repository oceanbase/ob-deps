#!/bin/bash
set -euo pipefail

rpm_dir=$(cd "$(dirname "$0")" && pwd)
bridge_dir="$rpm_dir/../lindera-bridge"
project_dir=$(cd "${1:-$rpm_dir/..}" && pwd)
project_name=${2:-devdeps-lindera}
lindera_version=7.3.0
export VERSION=${3:-$lindera_version}
export RELEASE=${4:-1}

if [[ "$VERSION" != "$lindera_version" ]]; then
    echo "This bridge and its dictionary checksums require Lindera $lindera_version" >&2
    exit 1
fi
build_dir=$(mktemp -d "$project_dir/.lindera-rpm.XXXXXXXX")
trap 'rm -rf -- "$build_dir"' EXIT
mkdir -p "$build_dir"/{BUILD,BUILDROOT,RPMS,SOURCES,SRPMS,lindera-bridge}
source_dir="$build_dir/lindera-bridge"
cp -a "$bridge_dir"/{.cargo,Cargo.toml,Cargo.lock,include,resources,src,tests} "$source_dir/"

download_dictionary() {
    local archive="lindera-$1-$VERSION.zip"
    local sha256="$2"
    local url="https://github.com/lindera/lindera/releases/download/v$VERSION/$archive"
    wget -O "$build_dir/SOURCES/$archive" "$url"
    (cd "$build_dir/SOURCES" && printf '%s  %s\n' "$sha256" "$archive" | sha256sum -c -)
}

download_dictionary ipadic fdf5e04c40be2d49d98610d875ac575fac21ffc67463a8bf808ec717d72d6451
download_dictionary ko-dic 93754b27603e016207265232c92399357d7ed37315204968b8f9df40cc55b810

# Vendor in the source snapshot so a build never changes the checkout's vendor directory.
(cd "$source_dir" && cargo vendor --locked vendor > /dev/null)
tar -czf "$build_dir/SOURCES/lindera-bridge.tar.gz" -C "$build_dir" lindera-bridge

rpmbuild -bb --define "_topdir $build_dir" "$rpm_dir/$project_name.spec"
mv -- "$build_dir"/RPMS/*/*.rpm "$rpm_dir/"
