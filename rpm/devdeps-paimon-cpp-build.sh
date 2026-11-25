#!/bin/bash
set -uo pipefail

CUR_DIR=$(dirname "$(readlink -f "$0")")
ROOT_DIR=$(readlink -f "$CUR_DIR/..")
PROJECT_DIR=${1:-"$ROOT_DIR"}
PROJECT_NAME=${2:-"devdeps-paimon-cpp"}
# 第 3、4 个参数用于平台 RPM 包版本和发布号，通过环境变量传给 spec。
# 例如发布 devdeps-paimon-cpp-0.1.5-12026090821…rpm，内部仍使用 SDK 0.3.0。
export OB_PAIMON_PLUGIN_VERSION=${3:-"0.3.0"}
export OB_PAIMON_PLUGIN_RELEASE=${4:-"2"}

# SDK 源码版本独立固定；升级时需同步更新下方源码校验值。
readonly PAIMON_SDK_VERSION="0.3.0"

# 将 SOURCE_DIR 中的离线输入移入仓库根目录。
if [[ -n "${SOURCE_DIR:-}" ]]; then
  for source_file in "$SOURCE_DIR"/*; do
    if [[ -e "$source_file" ]]; then
      mv "$source_file" "$ROOT_DIR/"
    fi
  done
fi

# 在独立目录中解包、打补丁并打包 SDK 源码。
export PAIMON_BUILD_ROOT
PAIMON_BUILD_ROOT=$(mktemp -d "$PROJECT_DIR/paimon-build-${OB_PAIMON_PLUGIN_VERSION}-${OB_PAIMON_PLUGIN_RELEASE}.XXXXXX")
exec > >(tee "$PAIMON_BUILD_ROOT/build.log") 2>&1

# 下载 SDK 前准备并显示工具链版本；仅准备源码时跳过。
export TOOLS_DIR=${TOOLS_DIR:-/usr/local/oceanbase/devtools}
if [[ "${PAIMON_PREPARE_ONLY:-0}" != 1 ]]; then
  # 默认路径安装平台工具链；自定义 TOOLS_DIR 使用调用方提供的工具链。
  if [[ "$TOOLS_DIR" == /usr/local/oceanbase/devtools ]]; then
    ID=$(grep -Po '(?<=^ID=).*' /etc/os-release | tr -d '"')
    if [[ "$ID" == alinux ]]; then
      wget http://mirrors.aliyun.com/oceanbase/OceanBaseAlinux.repo -P /etc/yum.repos.d/
      yum install -y obdevtools-gcc9-9.3.0
      yum install -y obdevtools-cmake-3.30.3
      yum install -y obdevtools-binutils-2.30
    else
      os_release=$(grep -Po '(?<=release )\d' /etc/redhat-release)
      arch=$(uname -p)
      dep_pkgs=(obdevtools-gcc9-9.3.0-52022092914.el obdevtools-cmake-3.30.3-62025060510.el obdevtools-binutils-2.30-12022100413.el)
      pkg_dir="$PROJECT_DIR/deps/3rd/pkg"
      mkdir -p "$pkg_dir"
      for dep_pkg in "${dep_pkgs[@]}"; do
        pkg="${dep_pkg}${os_release}.${arch}.rpm"
        download_base_url="https://mirrors.aliyun.com/oceanbase/development-kit/el"
        deps_url="$download_base_url/$os_release/$arch"
        pkg_tmp=$(mktemp "$pkg_dir/.XXXXXX")
        wget "$deps_url/$pkg" -O "$pkg_tmp"
        mv -f "$pkg_tmp" "$pkg_dir/$pkg"
        (cd / && rpm2cpio "$pkg_dir/$pkg" | cpio -di -u --quiet)
      done
    fi
  fi
  export PATH="$TOOLS_DIR/bin:$PATH"
  export LD_LIBRARY_PATH="$TOOLS_DIR/lib:$TOOLS_DIR/lib64:${LD_LIBRARY_PATH:-}"
  export CC="$TOOLS_DIR/bin/gcc"
  export CXX="$TOOLS_DIR/bin/g++"
  "$CC" --version
  "$CXX" --version
  "$TOOLS_DIR/bin/cmake" --version
  "$TOOLS_DIR/bin/ld" --version
fi

# 将离线依赖包复制到构建目录，供 spec 使用。
if [[ -f "$ROOT_DIR/third_party.tar.gz" ]]; then
  cp "$ROOT_DIR/third_party.tar.gz" "$PAIMON_BUILD_ROOT/third_party.tar.gz"
fi
# 源码下载使用 SDK 版本，打包目录和 RPM 名称使用插件包版本。
SOURCE_NAME="apache-paimon-cpp-${PAIMON_SDK_VERSION}-src.tgz"
SOURCE_URL="https://downloads.apache.org/paimon/paimon-cpp-${PAIMON_SDK_VERSION}"
SOURCE_SHA512=a23dde387b8d5b62a669060fb0c142a1ca50607c216ab4eb8623a837ed7f2364db0eb16c8e3ee07840cbaa97a625f8aaa5adec50137bcd83f7b1703e0612b843
# SOURCE_DIR 中提供的 ASF 源码包同样经过 SHA512 和 GPG 检查。
if [[ -z "${PAIMON_SOURCE_DIR:-}" && -f "$ROOT_DIR/$SOURCE_NAME" ]]; then
  PAIMON_SOURCE_DIR="$ROOT_DIR"
fi
mkdir "$PAIMON_BUILD_ROOT/source"
for name in "$SOURCE_NAME" "$SOURCE_NAME.asc"; do
  if [[ -n "${PAIMON_SOURCE_DIR:-}" ]]; then
    cp "$PAIMON_SOURCE_DIR/$name" "$PAIMON_BUILD_ROOT/source/$name"
  else
    curl -fL --retry 3 "$SOURCE_URL/$name" -o "$PAIMON_BUILD_ROOT/source/$name"
  fi
done
if [[ -n "${PAIMON_SOURCE_DIR:-}" ]]; then
  cp "$PAIMON_SOURCE_DIR/KEYS" "$PAIMON_BUILD_ROOT/source/KEYS"
else
  curl -fL --retry 3 https://downloads.apache.org/paimon/KEYS -o "$PAIMON_BUILD_ROOT/source/KEYS"
fi
cd "$PAIMON_BUILD_ROOT/source"
echo "$SOURCE_SHA512  $SOURCE_NAME" | sha512sum -c -
mkdir -m 700 gnupg
# GPG 可能不支持 KEYS 中的部分公钥；导入失败时记录告警并继续验签。
if ! gpg --homedir "$PWD/gnupg" --batch --import KEYS; then
  echo "警告：ASF KEYS 未全部导入，继续验证源码签名。" >&2
fi
gpg --homedir "$PWD/gnupg" --batch --status-fd 1 --verify "$SOURCE_NAME.asc" "$SOURCE_NAME"

# 解压上游源码，去掉压缩包最外层目录。
cd "$PAIMON_BUILD_ROOT"
mkdir -p "staging/paimon-cpp-${OB_PAIMON_PLUGIN_VERSION}"
staging="$PAIMON_BUILD_ROOT/staging/paimon-cpp-${OB_PAIMON_PLUGIN_VERSION}"
tar -xf "source/$SOURCE_NAME" --strip-components=1 -C "$staging"
cd "$staging"

# 应用兼容补丁并反向检查；限制 Git 向上查找，避免命中外层仓库。
# string-type-mapping 保留 VARCHAR(n)/CHAR(n) 精度（各自独立的 metadata 通道），供 OB 插件的长度映射使用。
for patch_name in orc-timezone identifier-core download-mirror mempool-oom-test raw-convertible string-type-mapping ob-file-url; do
  patch_file="$ROOT_DIR/patch/paimon/patches/paimon-cpp-$patch_name.patch"
  # 补丁打不上必须立刻失败，禁止静默跳过产出缺陷包。
  if ! GIT_CEILING_DIRECTORIES="$PAIMON_BUILD_ROOT" git apply --whitespace=nowarn "$patch_file"; then
    echo "错误：补丁 $patch_name 应用失败。" >&2
    exit 1
  fi
  GIT_CEILING_DIRECTORIES="$PAIMON_BUILD_ROOT" git apply --reverse --check "$patch_file"
done

# 集成 OB 插件源码，并将对外接口头文件放入 include/paimon。
mkdir -p src/paimon/ob_plugin
cp "$ROOT_DIR"/patch/paimon/ob_plugin/* src/paimon/ob_plugin/
for header in ob_external_table_plugin.h ob_external_table_protocol.h ob_ext_host_api.h; do
  cp "$ROOT_DIR/patch/paimon/ob_plugin/$header" "include/paimon/$header"
done

# 将插件加入构建目标，并导出 OB 动态加载入口。
cp "$ROOT_DIR/patch/paimon/CMakeLists.txt" src/paimon/CMakeLists.txt
sed -i 's/^    local:/        ob_ext_table_plugin_get_api;\n\n    local:/' src/paimon/symbols.map

# 生成供 RPM 构建使用的集成源码包，文件名使用插件包版本。
tar -czf "$PAIMON_BUILD_ROOT/paimon-cpp-${OB_PAIMON_PLUGIN_VERSION}.tar.gz" -C "$PAIMON_BUILD_ROOT/staging" "paimon-cpp-${OB_PAIMON_PLUGIN_VERSION}"
echo "Prepared build root: $PAIMON_BUILD_ROOT"
# 仅准备源码时到此结束。
[[ "${PAIMON_PREPARE_ONLY:-0}" == 1 ]] && exit 0

export PAIMON_THIRDPARTY_MIRROR_URL=https://gh-proxy.org/
# 通过统一入口初始化 ABI 环境、构建 RPM，并将成品收集到仓库 rpm/ 目录。
# -e 使 rpmbuild 的失败立即返回，避免后续收集文件的命令掩盖失败。
cd "$CUR_DIR"
bash -e "$CUR_DIR/rpmbuild.sh" "$PROJECT_DIR" "$PROJECT_NAME" \
  "$OB_PAIMON_PLUGIN_VERSION" "$OB_PAIMON_PLUGIN_RELEASE"
