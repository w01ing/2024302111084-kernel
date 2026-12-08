# Lab 6 验收记录

## 构建与启动

- `make clean && make fs.img kernel/kernel`：通过，无编译器告警；链接器报告该工程既有的 RWX `LOAD` 段提示。
- QEMU 从 `fs.img` 启动并进入磁盘 `/sh`：通过。

## 内核可选自测

2026-12-07 使用当前代码重新完整构建并实测：

```sh
make clean
make LAB6_SELFTEST=1 qemu
```

启动阶段自动输出（无需在 `sh>` 输入命令）：

```text
lab6 bio selftest: PASS hit=1 dirty_writeback=1 lru_victim=1901
lab6 log selftest: PASS writes=5 slots=1 final=4
```

前一项验证连续命中只读盘一次、脏牺牲块先写回以及 12 槽 LRU 选择；后一项验证同一事务对同一块连续写 5 次只占 1 个日志槽且最终内容为 4。
看到两条 `PASS` 后使用 `Ctrl+A`、松开、再按 `X` 正常退出；随后以普通参数重新构建，避免后续回归测试重复运行内核自测。

## 用户态验收

```text
fstest PASS: files, links, indirect blocks, directories
T1 PASS: concurrent rw + link/unlink consistent
```

同时通过：`echo hi`、`zerocopy`、`cowpair`、`memcap`、`bench`。其中 `fstest` 覆盖文件读写、硬链接、超过 12 KiB 后进入一级间接块、目录创建/切换和删除回收；`fsstress` 覆盖三个进程并发读写及链接计数一致性。

## 六阶段断电恢复

2026-12-07 使用 `make qemu-crash` 逐项触发并在每次自动重启后执行 `cat crashfile`：

| 阶段 | 重启可见内容 | 启动重放 |
| :---: | :--- | :--- |
| 0 | `OLD-CONTENT` | 无 |
| 1 | `OLD-CONTENT` | 无 |
| 2 | `OLD-CONTENT` | 无 |
| 3 | `STAGE-3-COMMITTED` | 2 blocks |
| 4 | `STAGE-4-COMMITTED` | 2 blocks |
| 5 | `STAGE-5-COMMITTED` | 2 blocks |

结果符合提交头写入前保留旧版本、提交头写入后完整重放新版本的 WAL 原子性要求。具体钩子位置见 [crashmap.md](crashmap.md)。

## 复验命令

```sh
make clean
make fs.img kernel/kernel
make qemu
```

进入 `sh>` 后依次执行：

```text
fstest
fsstress
zerocopy
cowpair
memcap
```

崩溃测试会主动复位。逐项运行 `crashtest 0` 至 `crashtest 5`，每次重启后用 `cat crashfile` 检查内容。

断电测试使用 `make qemu-crash`，检测到受控断电标记后会重新启动 QEMU；普通运行使用 `make qemu`。两者均可按 `Ctrl+A`，松开后按 `X` 直接退出，手动退出不会触发重启。
