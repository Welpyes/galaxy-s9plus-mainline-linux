#!/bin/bash
# Fetch the pinned Linux stable tree into $BUILD/src/mainline. The port's
# drivers and in-tree edits are applied by build71.sh.
set -euo pipefail
. "$(dirname "${BASH_SOURCE[0]}")/env.sh"
mount_build || exit 1
mkdir -p "$BUILD/src"
cd "$BUILD/src"

if [ ! -e mainline/.git ]; then
	git clone --depth 1 --single-branch --branch "$kernel_tag" \
	    https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git mainline
fi

check_kernel_base mainline
cd mainline
git log -1 --format='%H %s'
make kernelversion
ls arch/arm64/boot/dts/exynos/ | grep 9810
# WSL can shut the distro down between invocations, and anything still
# dirty in the loop image's page cache is lost with it.
sync
echo MAINLINE_READY
