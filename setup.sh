#!/usr/bin/env bash
set -euo pipefail

die() { echo "setup: $*" >&2; exit 1; }

case "${1:-}" in
    --help|-h) echo "Usage: ./setup.sh [--gcc]  (Amazon Linux 2023)"; exit 0 ;;
    ""|--gcc) ;;
    *) die "Usage: ./setup.sh [--gcc]" ;;
esac
(( $# <= 1 )) || die "Usage: ./setup.sh [--gcc]"
[[ -r /etc/os-release ]] || die "Amazon Linux 2023 required"
. /etc/os-release
[[ $ID == amzn && $VERSION_ID == 2023 ]] || die "Amazon Linux 2023 required"
cd -- "$(dirname -- "$0")"

arch=$(uname -m)
case "$arch" in
    x86_64) cmake_sha=630615d8e98ac33eba7fbe472626dff5c899c85af3c024585ae109166a6909d0 ;;
    aarch64) cmake_sha=609735983e3bdf24b6ab379d918458d64196fe72b98226f62dd5e9fe7b2997cc ;;
    *) die "Unsupported architecture: $arch" ;;
esac
cxx=icpx
if [[ $arch == aarch64 || ${1:-} == --gcc ]]; then cxx=gcc14-g++; fi
echo "Amazon Linux 2023 / $arch / $cxx"

dnf_cmd=(dnf -y install)
if (( EUID != 0 )); then dnf_cmd=(sudo "${dnf_cmd[@]}"); fi
"${dnf_cmd[@]}" gcc14 gcc14-c++ make openssl-devel pkgconf-pkg-config \
    ca-certificates tar gzip xz ethtool iproute
command -v curl >/dev/null || "${dnf_cmd[@]}" curl-minimal

flags=()
if [[ $cxx == icpx ]]; then
    if ! command -v icpx >/dev/null && [[ ! -x /opt/intel/oneapi/compiler/latest/bin/icpx ]]; then
        "${dnf_cmd[@]}" --repofrompath=mercurius-intel,https://yum.repos.intel.com/oneapi \
            --setopt=mercurius-intel.gpgcheck=1 --setopt=mercurius-intel.repo_gpgcheck=1 \
            --setopt=mercurius-intel.gpgkey=https://yum.repos.intel.com/intel-gpg-keys/GPG-PUB-KEY-INTEL-SW-PRODUCTS.PUB \
            intel-oneapi-compiler-dpcpp-cpp
    fi
    export PATH="/opt/intel/oneapi/compiler/latest/bin:$PATH"
    # AL2023 also ships GCC 11. Select the GCC 14 headers and runtime explicitly.
    gcc_dir=$(dirname "$(gcc14-g++ -print-file-name=libstdc++.so)")
    flags+=("-DCMAKE_CXX_FLAGS=--gcc-install-dir=$gcc_dir"
            "-DCMAKE_BUILD_RPATH=/opt/intel/oneapi/compiler/latest/lib")
fi
"$cxx" --version

deps=$PWD/build-aws/deps
mkdir -p "$deps"
unpack() {
    local url=$1 sha=$2 name=$3
    if [[ ! -f $deps/$name/.ready ]]; then
        curl -fsSL --retry 3 "$url" -o "$deps/$name.archive"
        echo "$sha  $deps/$name.archive" | sha256sum -c -
        mkdir -p "$deps/$name"
        tar -xf "$deps/$name.archive" --strip-components=1 -C "$deps/$name"
        touch "$deps/$name/.ready"
    fi
}

unpack "https://github.com/Kitware/CMake/releases/download/v3.31.8/cmake-3.31.8-linux-$arch.tar.gz" \
    "$cmake_sha" cmake-3.31.8
export PATH="$deps/cmake-3.31.8/bin:$PATH"
unpack https://github.com/c-ares/c-ares/releases/download/v1.34.9/c-ares-1.34.9.tar.gz \
    9364b70a12eb59a06830fb488d9357f90100dff0d98b23ea3593a183d43e6f2f c-ares-1.34.9
unpack https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz \
    42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa json-3.12.0

unpack https://codeload.github.com/simdjson/simdjson/tar.gz/refs/tags/v3.12.3 \
    d0af071f2f4187d8b26b556e83ef832b634bd5feb4e2f537b9dabbd334d4e334 simdjson-3.12.3

prefix=$deps/local
export PKG_CONFIG_PATH="$prefix/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
export CMAKE_BUILD_PARALLEL_LEVEL=${CMAKE_BUILD_PARALLEL_LEVEL:-2}
cmake -S "$deps/c-ares-1.34.9" -B "$deps/ares-build" -DCMAKE_C_COMPILER=gcc14-gcc \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" -DCMAKE_INSTALL_LIBDIR=lib \
    -DCARES_STATIC=ON -DCARES_STATIC_PIC=ON -DCARES_SHARED=OFF -DCARES_THREADS=ON -DCARES_BUILD_TOOLS=OFF
cmake --build "$deps/ares-build"
cmake --install "$deps/ares-build"
cmake -S "$deps/json-3.12.0" -B "$deps/json-build" -DCMAKE_CXX_COMPILER=gcc14-g++ \
    -DCMAKE_INSTALL_PREFIX="$prefix" -DJSON_BuildTests=OFF -DJSON_Install=ON
cmake --install "$deps/json-build"

cmake -S "$deps/simdjson-3.12.3" -B "$deps/simd-build" -DCMAKE_CXX_COMPILER=gcc14-g++ \
    -DCMAKE_INSTALL_PREFIX="$prefix" -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF
cmake --build "$deps/simd-build"
cmake --install "$deps/simd-build"

build=build-aws/$cxx
cmake -S . -B "$build" -DCMAKE_CXX_COMPILER="$cxx" -DCMAKE_PREFIX_PATH="$prefix" "${flags[@]}"
cmake --build "$build"
ctest --test-dir "$build" --output-on-failure
ln -sfn "$cxx/mercurius" build-aws/mercurius

iface=$(ip -4 route show default | awk '/dev/ {print $5; exit}')
if [[ -n $iface ]]; then
    echo "RX timestamp capabilities on $iface:"
    ethtool -T "$iface" || echo "Unable to query $iface" >&2
fi
echo "Ready. Run from $PWD:"
echo "./build-aws/mercurius --endpoint spot-ws --timestamp kernel --rounds 1"
