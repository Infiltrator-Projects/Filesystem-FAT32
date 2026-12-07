# SPDX-License-Identifier: GPL-2.0
#
# Makefile for the Linux fat filesystem support.
#

obj-$(CONFIG_FAT_FS) += fat.o
obj-$(CONFIG_VFAT_FS) += vfat.o
obj-$(CONFIG_MSDOS_FS) += msdos.o

fat-y := fat32_linux_cache.o fat32_linux_dir.o fat32_linux_fatent.o fat32_linux_file.o fat32_linux_inode.o fat32_linux_misc.o fat32_linux_nfs.o
vfat-y := fat32_linux_namei_vfat.o
msdos-y := fat32_linux_namei_msdos.o

obj-$(CONFIG_FAT_KUNIT_TEST) += fat32_linux_fat_test.o
