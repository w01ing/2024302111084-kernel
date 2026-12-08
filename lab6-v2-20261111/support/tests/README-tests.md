# lab6 课程用户态测试集（课程组提供 · 评分参考）

> 版本：v2（2026-11，随 lab6 增量包 v2 修订：补齐 `cat.c` 与 `crashtest.c` 六阶段断电驱动；统一 `crashmap.md` 与 `support/crash.c` 的 Stage `0..5` 编号及延迟武装机制；修正 `Makefile.upgrade` 的精简 ELF 打包规则与 VirtIO v2 启动参数）。

## 一、构建与接入方式

1. 将 `gifts/kernel/` 下的预置头文件与 `virtio_disk.c` 拷入 `kernel/`，将 `gifts/mkfs/mkfs.c` 拷入 `mkfs/`，用 `gifts/user/{user.h,usys.pl}` 与 `gifts/kernel/syscall.h` 覆盖对应文件（新增 `SYS_crash_at = 27`）；
2. 将 `support/crash.c` 拷入 `kernel/crash.c`，可按需选用 `support/scaffold/` 下的参考脚手架拷入 `kernel/` 并补全 `TODO(lab6)`；
3. 将本目录的 `fsstress.c`、`cat.c`、`crashtest.c` 拷入 `user/`，参照 `gifts/Makefile.upgrade` 将 `UPROGS += fsstress cat crashtest`、`user/_%` 精简 ELF 规则、`mkfs/mkfs` 规则、`fs.img` 规则及 `QEMUOPTS_FS` 并入 `Makefile`。

## 二、前置能力清单

以下能力全部就绪后再运行对应测试：

| 能力模块 | 最小语义要求 | 依赖它的测试 | 缺失时的典型现象 |
| :--- | :--- | :--- | :--- |
| 内核 MMIO 映射与磁盘中断转发 | `kvminit` 恒等映射 `VIRTIO0`（`0x10001000`）与 `TEST_DEVICE_PA`（`0x100000`）；`trap.c` 开启并转发 `VIRTIO0_IRQ`（中断号 `1`）至 `virtio_disk_intr()` | 全部 | 启动首次读写磁盘触发 S 态页异常，或睡眠在 `virtio_disk_rw` 永久挂起 |
| 块缓存与替换策略（`bio.c`） | 管理 `LAB6_BUF_SLOTS` 个槽位，执行 `LAB6_REPLACE_POLICY` 淘汰策略；脏块淘汰前必须先同步写回磁盘；提供 `bpin`/`bunpin` | 全部 | 淘汰后文件内容损坏，或并发读写读到陈旧数据 |
| 写前日志与准入控制（`log.c`） | 四步提交协议（写日志块 $\to$ 写提交头 $\to$ 原位安装 $\to$ 清零日志头）；`log_write` 同事务重复写合并吸收并通过 `bpin` 锁定脏块；`begin_op` 按 `LOG_PIN_CAP = min(LAB6_BUF_SLOTS - 3, LAB6_LOG_BLOCKS)` 控制在途固定块上限 | `fsstress`、`crashtest` | 4 进程并发 `fsstress` 耗尽缓存槽位触发 `panic("bget: no buffers")` |
| 启动恢复与受控断电钩子 | 首进程 `forkret()` 调用 `fsinit(ROOTDEV)` 触发 `recover_from_log()`；在 `log.c` 的 5 个关键点接入 `crash_should_fire(1..5)` | `crashtest`、`cat` | 在 `main()` 关中断阶段调用 `fsinit` 触发 `panic("sched locks")`，或断电重启后文件状态不符合原子性 |
| 目录路径、文件描述符与 ELF `exec` | 实现 `bmap`（含一级间接块）、`itrunc`、`iput`、`dirlookup`/`dirlink`、`namex`、`sys_open`/`link`/`unlink` 及从 `fs.img` 加载 ELF 程序并装配 `argv` 用户栈 | `sh` 启动、`fsstress`、前序回归 | 无法从 `/sh` 启动，或 `fsstress` 报 `T1 FAIL` |

## 三、测试命令与判据

| 测试命令 | 测试覆盖范围 | 通过标准 |
| :--- | :--- | :--- |
| `fsstress` | 3 个并发子进程各自创建、多轮写入与读回校验，叠加 `link` / `unlink` 计数一致性检验 | 打印 `T1 PASS: concurrent rw + link/unlink consistent` |
| `crashtest 0` ～ `crashtest 2` | 提交标记（`write_head`）落盘前的三个阶段模拟断电重启，随后运行 `cat crashfile` | 重启后不重放未提交事务，`cat crashfile` 输出 `OLD-CONTENT` |
| `crashtest 3` ～ `crashtest 5` | 提交标记刚落盘、原位安装半途、原位安装完成未清头三个阶段断电重启，随后运行 `cat crashfile` | 重启后 `recover_from_log` 幂等重放日志，`cat crashfile` 输出 `STAGE-3/4/5-COMMITTED` |
| 自编综合测试（如 `fstest`） | 跨 12 KB 一级间接块大文件（如 16 KB）读写与删除回收、单事务同块多次修改日志吸收、`mkdir`/`chdir` | 大文件逐字节校验一致，删除后重复创建不耗尽磁盘块 |
