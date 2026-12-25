# This Makefile compiles everything under $(SRC_DIR)/kernel and links everything (compiled objects + libc)
# and eventually builds the final ISO
# This Makefile also fills /bin in disk_image.img with every program under $(SRC_DIR)/programs
# Compilation of files under $(SRC_DIR)/kernel could theoretically be delegated to a dedicated sub Makefile,
# but then CLion wouldn't parse correctly the project structure :/

RED=\033[0;31m
GREEN=\033[0;32m
YELLOW=\033[0;33m
BLUE=\033[0;34m
MAGENTA=\033[0;35m
CYAN=\033[0;36m
WHITE=\033[0;37m
RESET=\033[0m

export BREBOS=$(CURDIR)
export TOOLCHAIN_DIR := $(BREBOS)/toolchain
export SYSROOT_DIR := $(BREBOS)/sysroot

export PATH := $(TOOLCHAIN_DIR)/usr/bin:$(PATH)

export LD_LIBRARY_PATH := \
	$(TOOLCHAIN_DIR)/usr/lib:$(TOOLCHAIN_DIR)/usr/x86_64-pc-linux-gnu/i686-brebos/lib:$(LD_LIBRARY_PATH)

BUILD_DIR=build
SRC_DIR=src
LIBC_BUILD_DIR=$(SRC_DIR)/libc/build
LIBK_BUILD_DIR=$(SRC_DIR)/libk/build
GCC_BUILD_DIR=$(SRC_DIR)/gcc/build
KERNEL_BUILD_DIR=$(SRC_DIR)/kernel/build
PROGRAMS_BUILD_DIR=$(SRC_DIR)/programs/build
BOOTLOADER_BUILD_DIR=./bootloader/build
BOOTLOADER_BIN=$(BOOTLOADER_BUILD_DIR)/bootloader.bin
BOOTLOADER2_BIN=$(BOOTLOADER_BUILD_DIR)/bootloader2.bin
BUSYBOX_DIR=busybox
BUSYBOX_PROGRAMS_LIST=src/busybox_config/programs.list
BUSYBOX_BASELINE_CONFIG=src/busybox_config/.config
BUSYBOX_LIB=$(BUSYBOX_DIR)/0_lib/libbusybox.so.1.36.1

# QEMU tries accelerators in order: KVM if available, TCG (emulation) otherwise.
# -cpu max exposes host features under KVM and all emulated features under TCG (-cpu host would fail under TCG).
# Force emulation with `make run QEMU_ACCEL="-accel tcg"` (e.g. to debug early boot or user programs)
QEMU_ACCEL ?= -accel kvm -accel tcg -cpu max

# Networking: `make run` uses QEMU's user networking (no root needed), `make run-tap` a TAP interface with NAT and DHCP
NETDEV = user
run-tap: NETDEV = tap,ifname=tap0,script=no,downscript=no

# Guest RAM of `make run`, read by utils/hostlink.py --run
RUN_RAM = /dev/shm/brebos-run.ram

SRC=$(shell cd $(SRC_DIR)/kernel; find . -name '*.cpp' -o -name '*.s' | sed 's|^\./||')
OBJECTS = $(patsubst %.cpp, $(KERNEL_BUILD_DIR)/%.o, $(filter %.cpp, $(SRC))) \
          $(patsubst %.s, $(KERNEL_BUILD_DIR)/%.o, $(filter %.s, $(SRC)))
DEPS=$(OBJECTS:.o=.d)
.DEFAULT_GOAL := all
-include $(DEPS)

CC = i686-brebos-gcc
CFLAGS = -m32 -nostdlib -fno-builtin -fno-stack-protector -nostartfiles -nodefaultlibs -Wall -Wextra -Werror \
-c -fno-exceptions -fno-rtti -MMD -MP
AS = nasm
ASFLAGS = -f elf -F dwarf
LDFLAGS = -T link.ld -melf_i386
ifdef RELEASE
CFLAGS += -O3
ASFLAGS += -O3
else
CFLAGS += -O0 -g
ASFLAGS += -O0 -g
LDFLAGS += -g
endif
ifdef PROFILING
	CFLAGS += -finstrument-functions -DPROFILING
endif
KERNEL_LIBSTDCXX_DIR=$(CURDIR)/toolchain/kernel/usr
CXXFLAGS = -std=c++20 -nostdinc++ \
-I$(KERNEL_LIBSTDCXX_DIR)/include/c++/15.1.0 \
-I$(KERNEL_LIBSTDCXX_DIR)/include/c++/15.1.0/i686-brebos

CC_PATH=$(TOOLCHAIN_DIR)/usr/bin/$(CC)
libgcc=$(shell $(CC_PATH) $(CFLAGS) -print-libgcc-file-name)
libstdcpp=$(KERNEL_LIBSTDCXX_DIR)/lib/libstdc++.a
libsupcpp=$(KERNEL_LIBSTDCXX_DIR)/lib/libsupc++.a
CRTI_OBJ=$(GCC_BUILD_DIR)/crti.o
CRTBEGIN_OBJ:=$(shell $(CC_PATH) $(CFLAGS) -print-file-name=crtbegin.o)
CRTEND_OBJ:=$(shell $(CC_PATH) $(CFLAGS) -print-file-name=crtend.o)
CRTN_OBJ=$(GCC_BUILD_DIR)/crtn.o
OBJ_LIST=$(CRTI_OBJ) $(CRTBEGIN_OBJ) $(OBJECTS) $(CRTEND_OBJ) $(CRTN_OBJ)
INTERNAL_OBJS=$(CRTI_OBJ) $(OBJECTS) $(CRTN_OBJ)
programs=$(PROGRAMS_BUILD_DIR)
CPPFLAGS=-I$(SRC_DIR)/libc
libc=$(LIBC_BUILD_DIR)/libc.a
libk=$(LIBK_BUILD_DIR)/libk.a
MLIBC_STAMP := $(SYSROOT_DIR)/.mlibc.stamp

programs_sources=$(shell find $(SRC_DIR)/programs -type f -name '*.cpp') $(SRC_DIR)/programs/start_program.s
busybox_programs=$(shell sed 's/#.*//' $(BUSYBOX_PROGRAMS_LIST) | tr -s ' \t\n' '\n' | grep -v '^$$')
libc_sources=$(shell find $(SRC_DIR)/libc -type f -name '*.cpp')
libk_sources=$(shell find $(SRC_DIR)/libk -type f -name '*.cpp')

LD=ld

OUT_NAME=kernel
OUT_BIN=$(OUT_NAME).elf
OS_NAME=os
OS_ISO=$(OS_NAME).iso

GRUB_TIMEOUT=0

FONT_FILE=Lat15-VGA16.psf
FONT_OBJ= $(BUILD_DIR)/$(FONT_FILE:%.psf=%.o)

.PHONY: libc libk programs run run-tap

all: init $(OS_ISO) compilation_ended

init:
	@echo "$(CYAN)Compiling$(WHITE)"

compilation_ended:
	@echo "$(CYAN)Compilation ended$(WHITE)"

$(CRTI_OBJ):
	+$(MAKE) -C src/gcc
$(CRTN_OBJ):
	+$(MAKE) -C src/gcc

$(BUILD_DIR)/.dir_timestamp:
	@mkdir -p $(BUILD_DIR)
	@touch $(BUILD_DIR)/.dir_timestamp
	@mkdir -p $(KERNEL_BUILD_DIR)

$(libc): $(libc_sources)
	+$(MAKE) -C $(SRC_DIR)/libc

$(libk): $(libk_sources)
	+$(MAKE) -C $(SRC_DIR)/libk

$(MLIBC_STAMP): $(shell find mlibc/options -type f) $(shell find -L mlibc/sysdeps/brebos -type f) $(shell find mlibc -maxdepth 1 -type f)
	cd $(BREBOS)/mlibc && \
	DESTDIR=$(SYSROOT_DIR) ninja -C build install
	touch $@

$(programs): $(programs_sources) $(libk) $(MLIBC_STAMP)
	+$(MAKE) -C $(SRC_DIR)/programs

$(KERNEL_BUILD_DIR)/%.o: $(SRC_DIR)/kernel/%.cpp
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(CXXFLAGS) $< -o $@
$(KERNEL_BUILD_DIR)/%.o: $(SRC_DIR)/kernel/%.s
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) $< -o $@
gcc:
	+$(MAKE) -C $(SRC_DIR)/gcc

$(FONT_OBJ): $(FONT_FILE)
	objcopy -I binary -O elf32-i386 -B i386 $(FONT_FILE) $(FONT_OBJ)

$(BUILD_DIR)/kernel.elf: $(BUILD_DIR)/.dir_timestamp $(FONT_OBJ) $(INTERNAL_OBJS) $(libc) $(gcc)
	i686-brebos-ld $(LDFLAGS) $(OBJ_LIST) $(libc) $(FONT_OBJ) -o $(BUILD_DIR)/kernel.elf $(libstdcpp) $(libsupcpp) $(libgcc)

$(OS_ISO): $(BUILD_DIR)/kernel.elf $(programs) $(BOOTLOADER_BIN) $(BOOTLOADER2_BIN) $(BUSYBOX_LIB)
	@#Create directories
	@mkdir -p isodir
	@mkdir -p isodir/boot
	@mkdir -p isodir/boot/grub
	@mkdir -p isodir/modules

	@echo "$(CYAN)Creating disks$(WHITE)"
	@#qemu-img create -f raw disk_image.img 1M
	@dd if=/dev/zero of=disk_image.img bs=1M count=50 # Can't go a lot lower than 35, otherwise drive would be interpreted as FAT16
	@#Install FAT32 on it
	@mkfs.vfat -F 32 -v disk_image.img -s 1 # FAT 32, one sector per cluster (as the driver only supports that for now)

	@qemu-img create -f raw usb_disk.img 64M

	@echo "set timeout=$(GRUB_TIMEOUT)" > grub.cfg
	@echo "set default=0" >> grub.cfg
	@# uncomment the following lines to enable serial debugging. use it with -serial file:serial.log in qemu
	@#echo "set debug=all" >> grub.cfg
	@#echo "serial --unit=0 --speed=115200 --word=8 --parity=no --stop=1" >> grub.cfg
	@#echo "terminal_output serial" >> grub.cfg
	#@echo "set gfxmode=1024x768x32\nset gfxpayload=keep\ninsmod gfxterm\ninsmod vbe\nterminal_output gfxterm" >> grub.cfg
	@echo menuentry \"$(OUT_NAME)\" { >> grub.cfg
	@echo "	multiboot2 /boot/$(OUT_BIN)" >> grub.cfg
	@#echo "	module /modules/shell" >> grub.cfg
	@#echo "	module /modules/program2" >> grub.cfg
	@#echo "	module /modules/libkapi.so" >> grub.cfg
	@echo } >> grub.cfg

	@cp $(BUILD_DIR)/$(OUT_BIN) isodir/boot/$(OUT_BIN)
	@cp grub.cfg isodir/boot/grub/grub.cfg

	@echo "$(CYAN)"Building ISO..."$(WHITE)"
	dd if=/dev/zero of=disk_image2.img bs=512 count=2880
    # write boot sector at offset 0
	dd if=$(BOOTLOADER_BUILD_DIR)/bootloader.bin of=disk_image2.img bs=512 count=1 conv=notrunc status=none
    # write kernel right after boot sector (seek=1 = sector 2 when BIOS counts sectors from 1 in CHS)
	dd if=$(BOOTLOADER_BUILD_DIR)/bootloader2.bin of=disk_image2.img bs=512 seek=1 count=21 conv=notrunc status=none
	dd if=build/kernel.elf of=disk_image2.img bs=512 seek=22 conv=notrunc status=none
	@grub-mkrescue -d /usr/lib/grub/i386-pc/ -o $(OS_ISO) isodir

	ISO_SIZE=$$(stat -c%s os.iso); \
	ISO_SECTORS=$$(( (ISO_SIZE + 511) / 512 )); \
	ALIGN=2048; \
	ISO_SECTORS_ALIGNED=$$(( ( (ISO_SECTORS + ALIGN - 1) / ALIGN ) * ALIGN )); \
	truncate -s $$(( ISO_SECTORS_ALIGNED * 512 )) os.iso; \
	echo "$(CYAN)Creating USB disk$(WHITE)"; \
	mkfs.vfat -F 32 -v usb_disk.img -s 1 -h $$ISO_SECTORS_ALIGNED; \
	echo "$(CYAN)Populating USB disk$(WHITE)"; \
	mmd -i usb_disk.img ::/fold; \
	mmd -i usb_disk.img ::/fold2; \
	mmd -i usb_disk.img ::/bin; \
	mmd -i usb_disk.img ::/downloads; \
	mmd -i usb_disk.img ::/usr; \
	mmd -i usb_disk.img ::/usr/lib; \
	mmd -i usb_disk.img ::/dev; \
	mmd -i usb_disk.img ::/mnt; \
	mmd -i usb_disk.img ::/mnt/1; \
	mcopy -i usb_disk.img ./sysroot/usr/lib/ld.so ::/usr/lib; \
	mcopy -i usb_disk.img ./sysroot/usr/lib/libc.so ::/usr/lib; \
	mcopy -i usb_disk.img ./sysroot/usr/lib/libm.so ::/usr/lib; \
	mcopy -i usb_disk.img ./toolchain/usr/i686-brebos/lib/libgcc_s.so.1 ::/usr/lib; \
	mcopy -i usb_disk.img ./toolchain/usr/i686-brebos/lib/libstdc++.so.6 ::/usr/lib; \
	mcopy -i usb_disk.img ./src/libk/build/libk.so ::/usr/lib; \
	mcopy -i usb_disk.img $(LIBK_BUILD_DIR)/libk.so ::/bin; \
	echo "this is a text file :D" | mcopy -i usb_disk.img - ::/"text-file.txt"; \
	for prog in $(shell find $(SRC_DIR)/programs/build -type f ! -name "*.*"); do \
		mcopy -i usb_disk.img $$prog ::/bin; \
	done; \
	for prog in $(busybox_programs); do \
		mcopy -i usb_disk.img ./busybox/0_lib/$$prog ::/bin; \
	done; \
	mcopy -i usb_disk.img ./busybox/0_lib/libbusybox.so.1.36.1 ::/usr/lib; \
	cat os.iso usb_disk.img > stick.img; \
	echo "$${ISO_SECTORS_ALIGNED},,0c" | sfdisk --append stick.img 2>&1 | grep -v "recommended to wipe"

BOOTLOADER_SRC=$(shell find bootloader -maxdepth 1 -type f \( -name '*.cpp' -o -name '*.s' -o -name '*.h' \)) bootloader/link.ld bootloader/Makefile

$(BOOTLOADER_BIN) $(BOOTLOADER2_BIN) &: $(BOOTLOADER_SRC)
	+$(MAKE) -C bootloader

$(BUSYBOX_DIR)/.config: $(BUSYBOX_PROGRAMS_LIST) $(BUSYBOX_BASELINE_CONFIG) utils/gen_busybox_config.sh
	+./utils/gen_busybox_config.sh

$(BUSYBOX_LIB): $(BUSYBOX_DIR)/.config
	+$(MAKE) -C busybox ARCH=i386 CROSS_COMPILE=i686-brebos- CC=i686-brebos-gcc

run run-tap: $(OS_ISO)
	@#	bochs -f bochsrc.txt -q
	@mdeltree -i usb_disk.img ::/downloads/ # make sure downloads folder is cleanup up
	@mmd -i usb_disk.img ::/downloads # Recreate it
	@if [ $@ = run-tap ]; then \
		echo "$(CYAN)Initializing NAT$(WHITE)"; \
		sudo ./utils/net_setup.sh; \
	fi
	#qemu-system-i386 \
#      -device isa-debug-exit \
#      -drive if=none,id=bootdisk,file=disk_image2.img,format=raw \
#      -drive file=disk_image.img,format=raw,if=ide \
#      -netdev tap,id=net0,ifname=tap0,script=no,downscript=no \
#      -device e1000,netdev=net0 \
#      -object filter-dump,id=dump0,netdev=net0,file=vm_traffic.pcap \
#      -m 512M \
#      -device qemu-xhci,id=xhci,p3=0 \
#      -device usb-storage,bus=xhci.0,drive=bootdisk,bootindex=0 \
#	  -drive if=none,id=usbstick,file=usb_disk.img,format=raw \
#	  -device usb-storage,bus=xhci.0,drive=usbstick \
#	  -trace "usb_xhci_*" -D qemu_trace.log \
#      || true
	@rm -f $(RUN_RAM)
	qemu-system-i386 $(QEMU_ACCEL) \
      -device isa-debug-exit \
      -drive file=disk_image.img,format=raw,if=ide \
      -netdev $(NETDEV),id=net0 \
      -device e1000,netdev=net0 \
      -object filter-dump,id=dump0,netdev=net0,file=vm_traffic.pcap \
      -m 512M \
      -object memory-backend-file,id=ram,size=512M,mem-path=$(RUN_RAM),share=on \
      -machine memory-backend=ram \
      -device qemu-xhci,id=xhci,p3=0 \
      -drive if=none,id=usbstick,file=stick.img,format=raw \
      -device usb-storage,bus=xhci.0,drive=usbstick,bootindex=1 \
      -trace "usb_xhci_*" -D qemu_trace.log \
	   || true
	@if [ $@ = run-tap ]; then \
		echo "$(CYAN)Restoring default network configuration...$(WHITE)"; \
		sudo ./utils/net_cleanup.sh; \
	fi
	@echo "$(CYAN)Done$(WHITE)"
ifdef PROFILING
	@bash ./utils/run_prof.sh
endif

clean:
	rm -rf *.o $(OUT_BIN) $(OS_ISO) isodir $(BUILD_DIR) $(KERNEL_BUILD_DIR) grub.cfg
	$(MAKE) -C $(SRC_DIR)/libc clean
	$(MAKE) -C $(SRC_DIR)/libk clean
	$(MAKE) -C $(SRC_DIR)/gcc/ clean
	$(MAKE) -C $(SRC_DIR)/programs/ clean
	$(MAKE) -C bootloader clean
