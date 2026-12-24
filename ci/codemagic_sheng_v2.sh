#!/usr/bin/env bash
# This job never creates an installation seed or handles on-device identifiers.
set -euo pipefail
cd "$CM_BUILD_DIR"
top="$CM_BUILD_DIR/.unixnu-build"
sources="$CM_BUILD_DIR/build-sources/v2"
export GIT_TERMINAL_PROMPT=0
export PYTHONDONTWRITEBYTECODE=1

check_runner() {
    test "$(uname -m)" = arm64
    sw_vers
    xcodebuild -version
    xcrun --sdk iphoneos --show-sdk-version
    xcrun --sdk macosx --show-sdk-version
    df -h "$CM_BUILD_DIR"
    python3 -c 'import hashlib, tomllib; assert hasattr(hashlib, "file_digest")'
    printf '%s\n' 'int unixnu_sdk_probe;' | xcrun --sdk iphoneos clang \
        -target arm64e-apple-ios27.0 -isysroot "$(xcrun --sdk iphoneos --show-sdk-path)" \
        -x c -c -o /dev/null -
}

checkout() {
    local name="$1" repo="$2" revision
    revision=$(python3 -c 'import sys,json; print(json.load(open(sys.argv[1]))["base_pins"][sys.argv[2]])' \
        "$sources/manifest.json" "$name")
    git init -q "$top/$name"
    git -C "$top/$name" remote add origin "https://github.com/$repo.git"
    git -C "$top/$name" fetch --no-tags --depth=1 origin "$revision"
    git -C "$top/$name" checkout -q --detach FETCH_HEAD
    if [[ "$name" == UniXNU || "$name" == device ]]; then
        git -C "$top/$name" submodule update --init --recursive --depth=1 --jobs 4
    fi
}

prepare() {
    mkdir -p "$top"
    checkout UniXNU UniXNU/UniXNU
    checkout device UniXNU/UniXNU-sheng
    checkout UniXNU-sm8550-common UniXNU/UniXNU-sm8550-common
    checkout uefi-sheng UniXNU/uefi-sheng
    checkout NativeMetal UniXNU/NativeMetal
    python3 ci/materialize.py --top "$top" --sources "$sources"
    python3 ci/sheng_v2.py --top "$top" --check
    python3 "$top/device/drivers/ShengHidInput/test_touch_send.py"
    python3 "$top/device/drivers/ShengHidInput/test_touch_timer.py"
    python3 -m unittest discover -s "$top/UniXNU/kits/XnuPrelink" -p 'test_*.py'
}

build() {
    local tools="$top/tools" archive llvm name status rustup_bin
    brew install dtc llvm lld cmake mtools ninja bison pkgconf rustup unifdef zstd openssl@3 glslang
    mkdir -p "$tools" "$top/uefi-toolchain"
    archive="$tools/ipsw_3.1.745_macOS_arm64_extras.tar.gz"
    curl --fail --silent --show-error --location --retry 3 --output "$archive" \
        https://github.com/blacktop/ipsw/releases/download/v3.1.745/ipsw_3.1.745_macOS_arm64_extras.tar.gz
    printf '%s  %s\n' dbc517ec63a1f9e0f77dcbd2638525d049ee99f3a936278c9176b4c87dcc1c45 "$archive" \
        | shasum -a 256 -c -
    tar -xzf "$archive" -C "$tools" ipsw

    # Leave Xcode clang on PATH. UEFI selects its cross-tools with CLANG_BIN.
    llvm="$(brew --prefix llvm)/bin"
    export CLANG_BIN="$top/uefi-toolchain/"
    for name in clang llvm-lib llvm-rc llvm-nm llvm-objcopy; do
        test -x "$llvm/$name"
        ln -sf "$llvm/$name" "$CLANG_BIN$name"
    done
    ln -sf "$(brew --prefix lld)/bin/lld-link" "$CLANG_BIN/lld-link"
    test -x "$CLANG_BIN/lld-link"
    rustup_bin="$(brew --prefix rustup)/bin"
    export PATH="$tools:$rustup_bin:$HOME/.cargo/bin:$(brew --prefix bison)/bin:$PATH"
    ipsw version
    export UNIXNU_RUST_TOOLCHAIN=1.98.0
    rustup toolchain install "$UNIXNU_RUST_TOOLCHAIN" --profile minimal --component rust-src
    cargo "+$UNIXNU_RUST_TOOLCHAIN" --version
    JOBS=$(sysctl -n hw.logicalcpu)
    export JOBS
    export CARGO_BUILD_JOBS="$JOBS"
    export CMAKE_BUILD_PARALLEL_LEVEL="$JOBS"
    echo "Native build parallelism: $JOBS logical CPUs"
    if python3 ci/sheng_v2.py --top "$top"; then
        (cd "$top/os27-ram8-handoff" && zip -0 -q -r "$CM_BUILD_DIR/os27-ram8-sheng-v2-handoff.zip" .)
    else
        status=$?
        python3 ci/report_build_failure.py "$top" || true
        exit "$status"
    fi
}

case "$1" in
    runner) check_runner ;;
    prepare) prepare ;;
    build) build ;;
    *) exit 2 ;;
esac
