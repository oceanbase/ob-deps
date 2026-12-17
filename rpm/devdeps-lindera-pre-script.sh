#!/bin/sh
set -eu

RUST_VERSION=1.89.0
CRATES_MIRROR="${CRATES_MIRROR-sparse+https://rsproxy.cn/index/}"
preferred_base=""

if ! command -v unzip >/dev/null 2>&1; then
    yum install -y unzip
fi
if ! command -v xz >/dev/null 2>&1; then
    yum install -y xz
fi

if command -v yum >/dev/null 2>&1; then
    yum install -y ca-certificates >/dev/null 2>&1 || true
fi
if command -v update-ca-trust >/dev/null 2>&1; then
    update-ca-trust >/dev/null 2>&1 || true
fi

rust_ready() {
    command -v rustc >/dev/null 2>&1 || return 1
    command -v cargo >/dev/null 2>&1 || return 1
    rustc --version | awk '
        {
            split($2, v, ".")
            if (v[1] + 0 > 1 || (v[1] + 0 == 1 && v[2] + 0 >= 89)) {
                exit 0
            }
            exit 1
        }
    '
}

install_component() {
    comp="$1"
    sha256="$2"
    pkg="${comp}-${RUST_VERSION}-${target}"
    archive="${pkg}.tar.xz"
    mirrors="${RUST_DIST_MIRRORS-https://mirrors.ustc.edu.cn/rust-static/dist https://static.rust-lang.org/dist}"
    if [ -n "$preferred_base" ]; then
        mirrors="$preferred_base $mirrors"
    fi
    downloaded=0
    for base in $mirrors; do
        rm -f "$tmp_dir/$archive"
        if wget -c --user-agent="ob-deps-builder/1.0" --no-check-certificate \
            --progress=dot:mega --tries=5 --timeout=30 -O "$tmp_dir/$archive" "$base/$archive" \
            && (cd "$tmp_dir" && printf '%s  %s\n' "$sha256" "$archive" | sha256sum -c -); then
            preferred_base="$base"
            downloaded=1
            break
        fi
    done
    if [ "$downloaded" -ne 1 ]; then
        echo "Failed to download and verify $archive" >&2
        exit 1
    fi
    tar -xJf "$tmp_dir/$archive" -C "$tmp_dir"
    sh "$tmp_dir/$pkg/install.sh" --prefix=/usr/local
    rm -rf -- "$tmp_dir/$archive" "$tmp_dir/$pkg"
}

if ! rust_ready; then
    arch=$(uname -m)
    case "$arch" in
        x86_64)
            target=x86_64-unknown-linux-gnu
            rustc_sha256=b42c254e1349df86bd40bc28fdf386172a1a46f2eeabe3c7a08a75cf1fb60e27
            cargo_sha256=99fc10be2aeedf2c23a484f217bfa76458494495a0eee33e280d3616bb08282d
            std_sha256=2719470dcd78b3f97d78b978c8f85a1a58d84ff11b62558294621c01bca34d49
            ;;
        aarch64)
            target=aarch64-unknown-linux-gnu
            rustc_sha256=16ed8d8c7628a481c8501e7cd1022a123269b297bdedbb7f211f37a15e937e0e
            cargo_sha256=f9df3ee6d55a2387459b843477743fa386c3c0f126bd0be01691ee49309681b8
            std_sha256=abea0955dded88c68d731524ab9d29b162fae23bf5805b9f1dec063cba37c2aa
            ;;
        *)
            echo "Unsupported architecture: $arch" >&2
            exit 1
            ;;
    esac

    tmp_dir=$(mktemp -d /tmp/rust-install.XXXXXXXX)
    trap 'rm -rf -- "$tmp_dir"' EXIT

    install_component rustc "$rustc_sha256"
    install_component cargo "$cargo_sha256"
    install_component rust-std "$std_sha256"
fi

rustc --version
cargo --version

if [ -n "$CRATES_MIRROR" ] && [ -n "${HOME:-}" ]; then
    cargo_cfg="$HOME/.cargo/config.toml"
    if [ ! -f "$cargo_cfg" ]; then
        mkdir -p "$HOME/.cargo"
        cat > "$cargo_cfg" <<EOF_CARGO
[source.crates-io]
replace-with = "mirror"

[source.mirror]
registry = "$CRATES_MIRROR"
EOF_CARGO
    fi
fi
