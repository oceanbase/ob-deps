## What is ob-deps 

Ob-deps is a repository for building dependency packages of [oceanbase](https://github.com/oceanbase/oceanbase).

## Quick start

### Prerequisite

Some tools and dependencies are needed for building these packages. The xxx-build.sh has solved some compilation dependencies. However, considering different build environments, please install the corresponding dependencies on your own build environment according to the prompts.

Oceanbase Efficiency Team provides dockerfile for centos7 & centos8. The xxx-build.dockerfile in /base-images has installed some simple environment dependencies, which may be helpful for you.

### Building

```bash
cd rpm
bash xxx-build.sh
```

### Arrow 20.0.0 static library variants

`rpm/devdeps-apache-arrow-20.0.0.spec` builds both native and ThinLTO
variants in the same RPM. The existing build entry point and `CXX_ABI`
selection are unchanged. Each variant uses a separate build and temporary
installation directory, including its bundled dependencies.

Under `/usr/local/oceanbase/deps/devel`, the package contains:

| Directory | Contents |
| --- | --- |
| `lib64/` | Native static libraries, compiled with `-fno-lto` |
| `lib64/lto/` | ThinLTO static libraries, compiled with `-flto=thin` |
| `include/apache-arrow/` | Shared public headers, installed from the native build |

Consumers should select all three libraries (`libarrow.a`, `libparquet.a`,
and `libarrow_bundled_dependencies.a`) from the same directory. For example,
an OceanBase build can select their directory with:

```cmake
set(ARROW_LIB_DIR "${DEP_DIR}/lib64")
if(ENABLE_THIN_LTO)
  set(ARROW_LIB_DIR "${DEP_DIR}/lib64/lto")
endif()
# Use ${ARROW_LIB_DIR}/libarrow.a, ${ARROW_LIB_DIR}/libparquet.a,
# and ${ARROW_LIB_DIR}/libarrow_bundled_dependencies.a in target_link_libraries.
```

Selecting a library is the consumer's responsibility; the RPM cannot detect
the main program's LTO setting. Existing consumers keep using the native
libraries at their original paths. ThinLTO consumers need an LLVM toolchain
compatible with the bitcode produced by the package's LLVM 17 toolchain.
Building both variants requires two compilations. This layout applies to
the standard Arrow 20.0.0 spec; the older versions and the separate Lakebase
and LoongArch specs retain their existing layouts.

The standard Arrow build entry point accepts `OB_MIRROR_BASE` to override
the OceanBase repository file and toolchain RPM download base. It defaults
to `https://mirrors.aliyun.com/oceanbase`. To use the OceanBase mirror:

```bash
OB_MIRROR_BASE=https://mirrors.oceanbase.com/oceanbase \
  bash rpm/devdeps-apache-arrow-build.sh
```

A trailing slash is optional. This setting controls the `OceanBaseAlinux.repo`
download and the `development-kit/al` and `development-kit/el` URLs; it does
not rewrite repository URLs inside the downloaded file, CentOS system
repositories, or Arrow's upstream source and bundled dependency URLs.

### Others

Pkg 'devdeps-oblogmsg' has been opened source in GitHub https://github.com/oceanbase/oblogmsg ;
The used version in OceanBase 'devdeps-oblogmsg-1.0-52022113019.el7.aarch64.rpm' was complied from this [commit](https://github.com/oceanbase/oblogmsg/commit/20588139cc7774c533450729bb60a2ad33b4e0d4).
