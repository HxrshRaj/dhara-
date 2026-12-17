#!/usr/bin/env bash
# Set up a minimal Zephyr workspace for building embedded/zephyr:
# Zephyr (pinned tag, shallow), only the CMSIS module, and the Zephyr SDK
# with just the arm-zephyr-eabi toolchain. QEMU comes from the distro.
#
#   scripts/zephyr_setup.sh [WORKSPACE]      (default: ~/zephyrproject)
#
# Afterwards:  source WORKSPACE/.venv/bin/activate
#              export ZEPHYR_BASE=WORKSPACE/zephyr
set -euo pipefail

ZEPHYR_VERSION=${ZEPHYR_VERSION:-v4.1.0}
SDK_VERSION=${SDK_VERSION:-0.17.0}
WS=${1:-$HOME/zephyrproject}

# Ubuntu/Debian host packages (skip with SKIP_APT=1)
if [ "${SKIP_APT:-0}" != 1 ]; then
	SUDO=; [ "$(id -u)" = 0 ] || SUDO=sudo
	$SUDO apt-get update -qq
	$SUDO apt-get install -y -qq --no-install-recommends \
		git cmake ninja-build gperf device-tree-compiler python3-venv \
		python3-pip xz-utils wget file qemu-system-arm
fi

mkdir -p "$WS"
cd "$WS"
[ -d .venv ] || python3 -m venv .venv
# shellcheck disable=SC1091
source .venv/bin/activate
pip install -q west

if [ ! -d .west ]; then
	west init -m https://github.com/zephyrproject-rtos/zephyr \
		--mr "$ZEPHYR_VERSION" -o=--depth=1 .
fi
# Only what a Cortex-M QEMU build needs.
west update --narrow -o=--depth=1 cmsis cmsis_6 2>/dev/null ||
	west update --narrow -o=--depth=1 cmsis
pip install -q -r zephyr/scripts/requirements-base.txt \
	-r zephyr/scripts/requirements-run-test.txt \
	-r zephyr/scripts/requirements-build-test.txt

SDK=$WS/zephyr-sdk-$SDK_VERSION
if [ ! -d "$SDK/arm-zephyr-eabi" ]; then
	wget -q "https://github.com/zephyrproject-rtos/sdk-ng/releases/download/v$SDK_VERSION/zephyr-sdk-${SDK_VERSION}_linux-x86_64_minimal.tar.xz"
	tar xf "zephyr-sdk-${SDK_VERSION}_linux-x86_64_minimal.tar.xz"
	rm "zephyr-sdk-${SDK_VERSION}_linux-x86_64_minimal.tar.xz"
	(cd "$SDK" && ./setup.sh -t arm-zephyr-eabi -c)
fi
echo "Zephyr $ZEPHYR_VERSION + SDK $SDK_VERSION ready in $WS"
