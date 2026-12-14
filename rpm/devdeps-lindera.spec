Name: devdeps-lindera
Version: %(echo "$VERSION")
Release: %(echo "$RELEASE")%{?dist}
Summary: Lindera tokenizer C bridge for OceanBase
License: Multiple (see bundled license files)
URL: https://github.com/lindera/lindera
Source0: lindera-bridge.tar.gz
Source1: lindera-ipadic-%{version}.zip
Source2: lindera-ko-dic-%{version}.zip
BuildRequires: unzip

%define _prefix /usr/local/oceanbase/deps/devel
%define dictdir %{_prefix}/share/lindera/%{version}
%define debug_package %{nil}
%define __strip /bin/true

%description
Static Rust library, C header and IPADIC and ko-dic dictionaries for Japanese and Korean text analysis with Lindera.

%prep
%setup -q -n lindera-bridge
unzip -q "%{SOURCE1}"
unzip -q "%{SOURCE2}"

%build
cargo build --release --locked --offline --target-dir target

%install
install -Dm644 target/release/libob_lindera_bridge.a "%{buildroot}%{_prefix}/lib/libob_lindera_bridge.a"
install -Dm644 include/ob_lindera.h "%{buildroot}%{_prefix}/include/ob_lindera.h"
mkdir -p "%{buildroot}%{dictdir}"
cp -a lindera-ipadic "%{buildroot}%{dictdir}/ipadic"
cp -a lindera-ko-dic "%{buildroot}%{dictdir}/ko-dic"
license_dir="%{buildroot}%{_prefix}/share/licenses/%{name}"
mkdir -p "$license_dir"
install -Dm644 resources/LICENSE "$license_dir/resources/LICENSE"
install -m644 resources/NOTICE "$license_dir/resources/NOTICE"
install -m644 resources/NOTICE.vendor "$license_dir/NOTICE.vendor"
find vendor -type f \( -iname 'license*' -o -iname 'copying*' -o -iname 'notice*' \) \
    -exec cp --parents -t "$license_dir" -- {} +

%files
%{_prefix}/lib/libob_lindera_bridge.a
%{_prefix}/include/ob_lindera.h
%{_prefix}/share/licenses/%{name}
%dir %{_prefix}/share/lindera
%{dictdir}
