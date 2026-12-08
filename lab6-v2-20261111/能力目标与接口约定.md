# lab6 · 能力目标与接口约定（文件系统：块缓存、写前日志与崩溃一致性）

> **增量包版本**：v2（2026-11-11），由课程组统一发放。

> 本实验基于前序自研内核代码构建持久化外部存储子系统：
  第一，接入 VirtIO 磁盘设备，设计并实现受 `LAB6_BUF_SLOTS` 与 `LAB6_REPLACE_POLICY` 约束的块缓存层（Buffer Cache）与睡眠锁；第二，实现写前日志（Write-Ahead Logging，简称 WAL）四步提交协议与六阶段（`Stage 0`–`Stage 5`）受控断电崩溃恢复；第三，完成索引节点（inode）、目录路径解析、文件描述符系统调用，并将 `exec` 加载来源从内核内嵌二进制表切换为磁盘 ELF 可执行文件。

## 1. 能力目标（由你设计并实现）

1. **睡眠锁与块缓存层（`sleeplock.c`、`bio.c`）**：实现跨磁盘 I/O 持有的睡眠锁 `acquiresleep` / `releasesleep`；管理 `LAB6_BUF_SLOTS`（`8..16`）个缓存槽位，实现你的替换策略 `LAB6_REPLACE_POLICY`（`0=LRU`、`1=FIFO`、`2=CLOCK`、`3=LFU`）；确保同一磁盘块在内存中唯一缓存，脏块被选为牺牲槽位淘汰前必须先同步写回磁盘，并提供 `bpin` / `bunpin` 缓存固定接口。
2. **写前日志与缓存槽位协同控制（`log.c`）**：支持容量为 `LAB6_LOG_BLOCKS`（`24..39`）个日志数据块的事务提交协议（写日志数据块 $\to$ 写日志头提交标记 $\to$ 原位安装回写 $\to$ 清零日志头）；同一事务多次修改同一块时原地合并吸收；按 `LOG_PIN_CAP = min(LAB6_BUF_SLOTS - 3, LAB6_LOG_BLOCKS)` 控制并发事务固定块上限，防止 `bpin` 耗尽缓存槽位；在首个进程的 `forkret()` 上下文中调用 `fsinit(ROOTDEV)` 完成启动日志重放恢复 `recover_from_log()`。
3. **受控断电注入与崩溃一致性验证（`crash.c` + `log.c`）**：在 `log.c` 对应位置接入 `crash_should_fire(1..5)`，配合 `crashtest 0..5` 与 `cat crashfile` 验证提交点前断电完整回滚、提交点及之后断电幂等重放恢复。
4. **索引节点、目录路径与 ELF 程序加载（`fs.c`、`file.c`、`sysfile.c`、`proc.c`）**：实现直接块与一级间接块映射 `bmap`、截断回收 `itrunc`、延迟释放 `iput`、目录操作 `dirlookup`/`dirlink`、路径解析 `namex`、系统调用 `sys_open`/`sys_link`/`sys_unlink` 以及从 `fs.img` 动态加载 ELF 程序的 `kexec`（复用 `lab5` 的 `argc`/`argv` 用户栈装配）。

## 2. 接口约定与核心规范

1. **磁盘物理布局与镜像构建规范**：预置宿主机工具 `gifts/mkfs/mkfs.c` 直接包含 `kernel/course_sid.h` 读取 `LAB6_LOG_BLOCKS` 生成 `fs.img`；用户程序经 `$(OBJCOPY) -S` 生成剥离调试符号的精简 ELF 文件打包进根目录（如 `/sh`、`/echo`、`/fsstress`、`/cat`、`/crashtest`）。
2. **受控断电系统调用规范**：新增系统调用 `crash_at(stage)` —— 系统调用号 **SYS_crash_at = 27**（累积 `lab5` 的 `SYS_pmc = 26`，预置 `syscall.h`、`user.h`、`usys.pl` 已更新）：
   - `stage == 0`：在新事务开启前立即触发 QEMU 整机热复位；
   - `stage == 1..5`：武装下一笔文件系统写事务，在 `log.c` 对应阶段触发热复位。
3. **功能回归测试规范**：将程序加载源切换为磁盘 `fs.img` 后，`lab5`（`zerocopy`/`cowpair`/`echo`）、`lab4`（`bench`）、`lab3`（`badaccess`/`memcap`/`vmtest`）及 `lab2` 串口测试集均须正常通过。

## 3. 设计决策（设计笔记必须明确回答；现场验收重点考查）

- 自旋锁 `bcache.lock` 与睡眠锁 `b->lock` 各自的保护边界；为什么等待磁盘中断期间严禁持有自旋锁；你的 `LAB6_REPLACE_POLICY` 在命中与未命中时分别如何维护替换元数据。
- 为什么 `LAB6_BUF_SLOTS < LAB6_LOG_BLOCKS` 时，`begin_op()` 的准入预算必须受 `LOG_PIN_CAP` 约束，且事务未提交前严禁将 `log_write` 登记的脏块写回磁盘原位。
- 写前日志四步协议的原子提交点（Commit Point）位于哪一行代码；对照 `crashmap.md` 推导 `Stage 0`–`Stage 5` 重启后的日志头状态、恢复动作与幂等性根源。
- 为什么 `fsinit(ROOTDEV)` / `recover_from_log()` 必须在首个进程的 `forkret()` 上下文中调用，而不能在 `main()` 关中断阶段直接调用。
- 当一个已被 `open` 打开的文件紧接着被 `unlink` 时，`sys_unlink` 与 `fileclose` $\to$ `iput` 如何配合完成延迟数据块回收；`kexec` 加载 ELF 失败时 `bad:` 分支的资源回滚清单。

## 4. 预置支撑代码与参考脚手架

- `gifts/kernel/{fs.h,spinlock.h,sleeplock.h,virtio.h,elf.h,file.h,syscall.h}`：磁盘格式、锁结构、VirtIO 寄存器、ELF 头与系统调用号定义（只读接口事实）。
- `gifts/kernel/virtio_disk.c` 与 `gifts/virtio-deps.md`：适配双参数 `sleep(chan, lk)` 的 VirtIO MMIO 磁盘驱动及内核接线清单。
- `gifts/mkfs/mkfs.c`、`gifts/Makefile.upgrade`、`gifts/user/{user.h,usys.pl}`：磁盘镜像格式化工具、精简 ELF 构建与 QEMU 挂载片段、用户态系统调用桩。
- `support/crash.c`：六阶段受控断电复位驱动（支持延迟武装机制）。
- `support/scaffold/{sleeplock.c,fs.c,file.c,sysfile.c}`：阶段一与阶段四可选参考脚手架（已内置基础辅助逻辑，核心教学函数留有 `TODO(lab6)` 填空说明；学生亦可从零独立编写）。

## 5. 里程碑自检

1. **阶段一自检**：完成硬件 MMIO/PLIC 接线、`sleeplock.c` 与 `bio.c` 后，编写内核块缓存自测验证缓存命中、满槽脏块淘汰自动写回与替换顺序符合 `LAB6_REPLACE_POLICY`。
2. **阶段二自检**：完成 `log.c` 后，编写内核日志自测验证单事务内同一磁盘块多次调用 `log_write` 原地合并吸收且提交后落盘一致。
3. **阶段三与阶段四联合自检**：完成阶段四从 `/sh` 启动后，运行 `crashtest 0..5` 与 `cat crashfile` 完成六阶段断电恢复矩阵验证；运行 `fsstress` 输出 `T1 PASS: concurrent rw + link/unlink consistent`。
4. **综合与回归测试**：自编综合测试验证跨 12 KB 一级间接块大文件读写与 `unlink` 块回收，并运行 `lab2`–`lab5` 回归测试全部通过。

## 6. 交付测试程序（已随包提供于 `support/tests/`）

- `fsstress.c`：多子进程并发创建、读写校验与 `link`/`unlink` 计数一致性压力测试（打印 `T1 PASS: concurrent rw + link/unlink consistent` 判定通过）；
- `crashtest.c` 与 `cat.c`：六阶段（`0..5`）受控断电触发程序与文件内容查看工具；
- `crashmap.md`：受控断电恢复状态表模板（归入 `doc/lab6/crashmap.md` 提交）。
  使用方法详见 `support/tests/README-tests.md`。
