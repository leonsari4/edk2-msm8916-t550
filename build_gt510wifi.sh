#!/bin/bash
# based on the instructions from edk2-platforms
rm -rf boot-gt510wifi.img
set -e

# DSDT from source with the CI's iasl.  The build takes
# Msm8916Pkg/AcpiTables/DSDT.AML (AcpiTables.inf [Binaries]), so the
# committed prebuilt is replaced here; the disassembly goes to the CI log.
iasl -p Msm8916Pkg/AcpiTables/DSDT_ci Msm8916Pkg/AcpiTables/Dsdt/Dsdt.asl
cp Msm8916Pkg/AcpiTables/DSDT_ci.aml Msm8916Pkg/AcpiTables/DSDT.AML
cp Msm8916Pkg/AcpiTables/DSDT.AML /tmp/dsdt_check.aml
{ iasl -p /tmp/dsdt_check -d /tmp/dsdt_check.aml > /dev/null && cat /tmp/dsdt_check.dsl; } || true

export PACKAGES_PATH=$PWD/edk2:$PWD/edk2-platforms:$PWD
export WORKSPACE=$PWD/workspace
. edk2/edksetup.sh

# not actually GCC5; it's GCC7 on Ubuntu 18.04.
# anyways, start the build
GCC5_AARCH64_PREFIX=aarch64-linux-gnu- build -s -n 0 -a AARCH64 -t GCC5 -p Msm8916Pkg/Devices/gt510wifi.dsc

# show in the CI log whether the on-screen boot log is visible in this build
find workspace/Build -name AutoGen.h -path '*FrameBufferSerialPortLib*' \
  -exec grep -H '_PCD_VALUE_PcdFrameBufferLogVisible' {} + || true

# post-build packing
gzip -c < "workspace/Build/Msm8916Pkg/DEBUG_GCC5/FV/MSM8916PKG_UEFI.fd" > "boot-gt510wifi.img"||exit 1
cat ImageResources/gt510wifi.dtb >>boot-gt510wifi.img||exit 1