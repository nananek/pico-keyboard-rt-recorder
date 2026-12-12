#!/bin/sh
# ファームウェアをビルドして dist/ に UF2 を置く。
#   sh tools/build-firmware.sh
#
# 手元の arm-none-eabi-gcc + pico-sdk でビルドする。ホストを汚さないよう、
# ビルドは bwrap の中（/ は読み取り専用、リポジトリだけ書き込み可、HOME は
# tmpfs）で行う。bwrap が無い / toolchain が無いときだけ docker に落ちる。
set -eu
cd "$(dirname "$0")/.."
REPO=$(pwd)
SDK="${PICO_SDK_PATH:-$HOME/repos/pico-sdk}"

run_build() {
    cmake -S "$REPO/pico" -B "$REPO/pico/build" -G Ninja \
        -DPICO_BOARD=pico2 -DCMAKE_BUILD_TYPE=Release -DPICO_SDK_PATH="$SDK"
    cmake --build "$REPO/pico/build" --target pico_keyboard_hid
}

if command -v arm-none-eabi-gcc >/dev/null 2>&1 && [ -f "$SDK/pico_sdk_init.cmake" ]; then
    mkdir -p dist pico/build
    if command -v bwrap >/dev/null 2>&1; then
        echo "bwrap サンドボックスでビルド: SDK=$SDK"
        bwrap \
            --ro-bind / / \
            --bind "$REPO" "$REPO" \
            --bind "$SDK" "$SDK" \
            --dev /dev --proc /proc --tmpfs /tmp \
            --dir /tmp/home --setenv HOME /tmp/home \
            --unshare-pid --die-with-parent \
            --chdir "$REPO" \
            cmake -S "$REPO/pico" -B "$REPO/pico/build" -G Ninja \
                -DPICO_BOARD=pico2 -DCMAKE_BUILD_TYPE=Release -DPICO_SDK_PATH="$SDK"
        bwrap \
            --ro-bind / / \
            --bind "$REPO" "$REPO" \
            --bind "$SDK" "$SDK" \
            --dev /dev --proc /proc --tmpfs /tmp \
            --dir /tmp/home --setenv HOME /tmp/home \
            --unshare-pid --die-with-parent \
            --chdir "$REPO" \
            cmake --build "$REPO/pico/build" --target pico_keyboard_hid
    else
        echo "ビルド（bwrap なし）: SDK=$SDK"
        run_build
    fi
    cp pico/build/pico_keyboard_hid.uf2 dist/pico_keyboard_hid.uf2
else
    if ! command -v arm-none-eabi-gcc >/dev/null 2>&1; then
        echo "arm-none-eabi-gcc がありません: sudo pacman -S --needed arm-none-eabi-gcc arm-none-eabi-newlib cmake ninja" >&2
    fi
    if [ ! -f "$SDK/pico_sdk_init.cmake" ]; then
        echo "pico-sdk がありません: git clone --depth 1 https://github.com/raspberrypi/pico-sdk $SDK && git -C $SDK submodule update --init --depth 1" >&2
    fi
    if ! docker info >/dev/null 2>&1; then
        echo "docker デーモンも停止しています: sudo systemctl start docker" >&2
        exit 1
    fi
    echo "docker ビルド"
    docker build --target verify --tag pico-keyboard-verify .
    mkdir -p dist
    cid=$(docker create pico-keyboard-verify)
    docker cp "$cid:/pico_keyboard_hid.uf2" dist/pico_keyboard_hid.uf2
    docker rm "$cid" >/dev/null
fi

ls -l dist/pico_keyboard_hid.uf2
