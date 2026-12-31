#!/bin/bash
set -euo pipefail
export DEVELOPER_DIR=/Applications/Xcode_15.3.app/Contents/Developer
LTO="${LTO:-0}"
LINKARCHIVES="$(cat /Users/mac/cmi/ios27/linkarchives.txt)"
exec make -C /Users/mac/cmi/ios27/xnu-12377.121.6 build \
  SDKROOT=iphoneos ARCH_CONFIGS=ARM64 MACHINE_CONFIGS=BCM2837 KERNEL_CONFIGS=DEVELOPMENT \
  ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG=arm64 \
  LARGE_MEMORY_DEFINE="-UARM_LARGE_MEMORY -UARM_LARGE_MEMORY_KERNONLY" \
  ARM64_LINK_ADDR=0xfffffff007004000 ARM64_PLKSEG_ADDR=0xfffffff004004000 \
  DEPLOYMENT_TARGET_FLAGS="-miphoneos-version-min=17.4 -DXNU_TARGET_OS_IOS" \
  LD_KERNEL_ARCHIVES="$LINKARCHIVES" \
  RC_DARWIN_KERNEL_VERSION=25.5.0 RC_ProjectSourceVersion=12377.121.6 \
  BUILD_LTO="$LTO" BOUND_CHECKS=0 BUILD_WERROR=0 MAKEJOBS=-j8 \
  OBJROOT=/Users/mac/cmi/ios27/obj \
  SYMROOT=/Users/mac/cmi/ios27/obj \
  DSTROOT=/Users/mac/cmi/ios27/dst
