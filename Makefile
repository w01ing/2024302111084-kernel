# Lab1 骨架 Makefile（课程提供；新增源文件时把它加入 OBJS）。
CC   = riscv64-unknown-elf-gcc
LD   = riscv64-unknown-elf-ld
OBJCOPY ?= riscv64-unknown-elf-objcopy
CFLAGS = -Wall -Werror -O -std=gnu99 -mcmodel=medany -ffreestanding \
         -nostdlib -fno-common -ggdb -march=rv64gc -fno-stack-protector -fno-pie
ifeq ($(LAB6_SELFTEST),1)
# Lab 6 可选内核自测只在显式传入变量时编译，普通验收镜像不受影响。
CFLAGS += -DLAB6_SELFTEST
endif
QEMU = qemu-system-riscv64

# User binaries share temporary user-flat objects in the inherited build rule.
.NOTPARALLEL:

# LAB2-STAGE4：三个链接基址为 0 的内嵌用户程序。
UPROGS = sh hi spin badaccess memcap guardtest crosscopy
UPROGS += bench lottery_test stride_test
UPROGS += alt lottery_observe lottery_reticket lottery_dynamic
UPROGS += zerocopy cowpair echo cowtest
# Lab 6 文件系统与崩溃恢复测试程序，最终作为独立 ELF 写入 fs.img。
UPROGS += fsstress cat crashtest fstest
# 三个调度观测程序只用于内嵌模式，排除后其余用户 ELF 均进入磁盘根目录。
FSPROGS = $(filter-out lottery_observe lottery_reticket lottery_dynamic,$(UPROGS))

# LAB2-STAGE4：用户程序使用与内核一致的 freestanding RISC-V 选项，
# 额外的 -I. 让 user/*.c 能找到根目录下的 kernel/*.h。
UFLAGS = -Wall -Werror -O -std=gnu99 -mcmodel=medany -ffreestanding \
         -nostdlib -fno-common -ggdb -march=rv64gc \
         -fno-stack-protector -fno-pie -I.

# LAB2-STAGE1：
# trap.o 包含用户态 trap 路径的 C 语言部分；赠送的 trampoline 对象
# 包含汇编部分，必须一起链接进内核镜像。
# LAB2-STAGE2：
# syscall.o 负责按照 ABI 解析系统调用参数并进行分发。
# LAB6：exec.o 负责进程管理，并从 fs.img 读取 ELF、旁路构造新地址空间。
# LAB3：vm.o 提供页表/物理页管理；kernel/trampoline.o 提供用户 trap
# 的汇编跳板，替换 Lab2 中仅用于固定地址空间的赠送 trampoline 对象。
OBJS = kernel/entry.o kernel/start.o kernel/console.o kernel/printf.o \
       kernel/main.o kernel/trap.o kernel/syscall.o kernel/exec.o \
       kernel/vm.o kernel/spinlock.o kernel/trampoline.o \
       kernel/swtch.o kernel/string.o kernel/sleeplock.o kernel/bio.o \
       kernel/log.o kernel/fs.o kernel/file.o kernel/sysfile.o \
       kernel/virtio_disk.o kernel/crash.o

kernel/kernel: $(OBJS) kernel/kernel.ld
	$(LD) -T kernel/kernel.ld -o $@ $(OBJS)

%.o: %.c kernel/riscv.h kernel/course_sid.h
	$(CC) $(CFLAGS) -Ikernel -c -o $@ $<

%.o: %.S
	$(CC) $(CFLAGS) -Ikernel -c -o $@ $<

# LAB2-STAGE4：由赠送的 usys.pl 生成用户态系统调用桩。
user/usys.S: user/usys.pl
	perl user/usys.pl > user/usys.S

# LAB2-STAGE4：用户 C 源码 -> ELF(基址 0) -> 平铺二进制。
user-flat/%.bin: user/%.c user/user.h user/ulib.c user/printf.c user/usys.S
	mkdir -p user-flat
	$(CC) $(UFLAGS) -Iuser -c user/ulib.c   -o user-flat/ulib.o
	$(CC) $(UFLAGS) -Iuser -c user/printf.c -o user-flat/printf.o
	$(CC) $(UFLAGS) -Iuser -c user/usys.S   -o user-flat/usys.o
	$(CC) $(UFLAGS) -Iuser -c $<            -o user-flat/$*.o
	@if [ -f user/common.c ]; then \
	  $(CC) $(UFLAGS) -Iuser -c user/common.c -o user-flat/common.o; \
	  EXTRA_OBJS=user-flat/common.o; \
	else EXTRA_OBJS=; fi; \
	$(LD) -T user/user.ld -o user-flat/$*.elf \
	    user-flat/$*.o $$EXTRA_OBJS user-flat/ulib.o user-flat/printf.o user-flat/usys.o
	$(OBJCOPY) -O binary --set-section-flags .bss=alloc,load,contents user-flat/$*.elf $@

# LAB2-STAGE4：生成内嵌程序表。每项是 start/end/name，程序二进制
# 紧跟在该项后面；内核侧按 end 向上对齐到 8 字节遍历下一项。
kernel/userimg.S: Makefile $(addprefix user-flat/,$(UPROGS:=.bin))
	printf '.section .rodata\n .global _uprog_table\n_uprog_table:\n' > $@.tmp
	for p in $(UPROGS); do \
	  printf ' .quad _uprog_%s_start\n .quad _uprog_%s_end\n .asciz "%s"\n .balign 8\n' \
	    $$p $$p $$p >> $@.tmp; \
	  printf ' .global _uprog_%s_start\n_uprog_%s_start:\n .incbin "user-flat/%s.bin"\n .global _uprog_%s_end\n_uprog_%s_end:\n .balign 8\n' \
	    $$p $$p $$p $$p $$p >> $@.tmp; \
	done
	printf ' .quad 0\n .quad 0\n' >> $@.tmp
	mv $@.tmp $@

HOSTCC ?= cc

# 把宿主机生成的 fs.img 作为 VirtIO 块设备挂入 QEMU。
QEMUOPTS_FS = -global virtio-mmio.force-legacy=false \
              -drive file=fs.img,if=none,format=raw,id=x0 \
              -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0

.PRECIOUS: user-flat/%.bin user-flat/%.elf

# mkfs 需要的是剥离调试信息后的 ELF，而不是早期实验使用的平铺 bin。
user/_%: user-flat/%.bin
	$(OBJCOPY) -S user-flat/$*.elf $@

mkfs/mkfs: mkfs/mkfs.c kernel/fs.h kernel/param.h kernel/types.h kernel/stat.h kernel/course_sid.h
	mkdir -p mkfs
	$(HOSTCC) -Wall -Werror -I. -o $@ mkfs/mkfs.c

# 将用户程序写入磁盘根目录，并按个性化日志容量生成超级块布局。
fs.img: mkfs/mkfs $(patsubst %,user/_%,$(FSPROGS))
	./mkfs/mkfs fs.img $(patsubst %,user/_%,$(FSPROGS))

fsimg: fs.img

# 断电恢复测试专用：只有 crash_at() 打印断电标记后才重新启动。
# 手动 Ctrl-A X 不产生该标记，因此可以正常退出测试循环。
qemu-crash: kernel/kernel fs.img
	@log=$$(mktemp /tmp/xv6-qemu-crash.XXXXXX); \
	trap 'rm -f "$$log"' 0 1 2 15; \
	while :; do \
	  : > "$$log"; \
	  $(QEMU) -machine virt -bios none -kernel kernel/kernel -nographic \
	    -action reboot=shutdown $(QEMUOPTS_FS) 2>&1 | tee "$$log"; \
	  if tr -d '.' < "$$log" | \
	      grep -q '\[crash\] injecting power-off'; then \
	    continue; \
	  fi; \
	  break; \
	done

# 验收环境固定(排雷环节禁止改动本行以下内容)
qemu: kernel/kernel fs.img
	$(QEMU) -machine virt -bios none -kernel kernel/kernel -nographic $(QEMUOPTS_FS)

clean:
	rm -f kernel/*.o kernel/kernel kernel/userimg.S user/usys.S
	rm -rf user-flat user/_* mkfs/mkfs fs.img
