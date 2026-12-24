#!/bin/bash

CUR_DIR=$(dirname $(readlink -f "$0"))
ROOT_DIR=$CUR_DIR/../
PROJECT_DIR=${1:-"$CUR_DIR"}
PROJECT_NAME=${2:-"obdevtools-cmake"}
VERSION=${3:-"4.2.7"}
RELEASE=${4:-"1"}

# Configure custom source file directory
[ -n "$SOURCE_DIR" ] && mv $SOURCE_DIR/* $ROOT_DIR

# check source code
if [[ -z `find $ROOT_DIR -maxdepth 1 -regex ".*/cmake-$VERSION.*[tar|gz|bz2|xz|zip]$"` ]]; then
    echo "Download source code"
    wget https://github.com/Kitware/CMake/releases/download/v$VERSION/cmake-$VERSION.tar.gz -P $ROOT_DIR
fi

prefix=/usr/local/oceanbase/deps/devel
arch=$(uname -m)
case "$(rpm --eval '%{?dist}')" in
    .el7*) repo=el/7; release=22023100710.el7 ;;
    .el8*|.el9*) repo=el/8; release=22023100710.el8 ;;
    .al8*) repo=al/8; release=132024092718.al8 ;;
    *) repo= ;;
esac
if [[ -z "$OPENSSL_ROOT_DIR" && ! -f "$prefix/lib/libssl.a" ]] &&
   [[ -n "$repo" && "$arch" =~ ^(x86_64|aarch64)$ ]]; then
    package="devdeps-openssl-static-1.1.1u-$release.$arch.rpm"
    stage=$(mktemp -d) || exit 1
    trap 'rm -rf -- "$stage"' EXIT
    archive="$ROOT_DIR/$package"
    if [[ ! -f "$archive" ]]; then
        mirror=${OB_MIRROR_BASE:-https://mirrors.oceanbase.com}
        archive="$stage/$package"
        wget -O "$archive" "${mirror%/}/development-kit/$repo/$arch/$package" || exit 1
    fi
    (set -o pipefail; cd "$stage" && rpm2cpio "$archive" | cpio -di --quiet --no-absolute-filenames) || exit 1
    prefix="$stage$prefix"
fi
export OPENSSL_ROOT_DIR=${OPENSSL_ROOT_DIR:-$prefix}
export PKG_CONFIG_PATH="$OPENSSL_ROOT_DIR/lib/pkgconfig:$OPENSSL_ROOT_DIR/lib64/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"

cd $CUR_DIR
bash $CUR_DIR/rpmbuild.sh $PROJECT_DIR $PROJECT_NAME-$VERSION $VERSION $RELEASE
