QEMU := qemu-system-riscv32
CC := clang
OBJCOPY := llvm-objcopy

CFLAGS := -std=c11 -O2 -g3 -Wall -Wextra --target=riscv32-unknown-elf -fuse-ld=lld -fno-stack-protector -ffreestanding -nostdlib

QEMUFLAGS := -machine virt -bios default -nographic -serial mon:stdio --no-reboot -d unimp,guest_errors,int,cpu_reset -D qemu.log -drive id=drive0,file=disk.img,format=raw,if=none -device virtio-blk-device,drive=drive0,bus=virtio-mmio-bus.0

.PHONY: all run clean

all: kernel.elf

shell.elf: shell.c lib.c os.h user.ld
	$(CC) $(CFLAGS) -Wl,-Tuser.ld -Wl,-Map=shell.map -o $@ shell.c lib.c

shell.bin: shell.elf
	$(OBJCOPY) --set-section-flags .bss=alloc,contents -O binary $< $@

shell.bin.o: shell.bin
	$(OBJCOPY) -Ibinary -Oelf32-littleriscv $< $@

disk.img:
	dd if=/dev/zero of=$@ bs=512 count=24

kernel.elf: kernel.c lib.c os.h shell.bin.o kernel.ld
	$(CC) $(CFLAGS) -Wl,-Tkernel.ld -Wl,-Map=kernel.map -o $@ kernel.c lib.c shell.bin.o

run: kernel.elf disk.img
	$(QEMU) $(QEMUFLAGS) -kernel kernel.elf

clean:
	rm -f *.map *.img *.o *.elf *.bin *.log
