## @file
#  ArmVirtQemu with the physical timer instead of the virtual one.
#
#  For machines that start at EL2 under Hypervisor.framework of macOS, where
#  the EL1 virtual timer never expires for code that runs at EL2.
#
#  SPDX-License-Identifier: BSD-2-Clause-Patent
##

[Defines]
  PLATFORM_NAME                  = ArmVirtQemu
  PLATFORM_GUID                  = 1d8b4d8e-5c1b-4f0a-9b7c-3d0f6a2e7c51
  PLATFORM_VERSION               = 0.1
  DSC_SPECIFICATION              = 0x00010005
  OUTPUT_DIRECTORY               = Build/ArmVirtQemu-AArch64
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = DEBUG|RELEASE|NOOPT
  SKUID_IDENTIFIER               = DEFAULT
  FLASH_DEFINITION               = ArmVirtPkg/ArmVirtQemu.fdf

!include ArmVirtPkg/ArmVirtQemu.dsc

[LibraryClasses.common]
  ArmGenericTimerCounterLib|ArmPkg/Library/ArmGenericTimerPhyCounterLib/ArmGenericTimerPhyCounterLib.inf
