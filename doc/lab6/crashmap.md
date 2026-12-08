# 课程测试 · lab6-test2：受控断电恢复（崩溃状态表模板 · v2）

> 配套模块：`support/crash.c`（内核断电复位驱动）与 `support/tests/{crashtest.c,cat.c}`。
> 请在动手触发断电实验前，先根据写前日志四步协议填写你预测的恢复动作与可见文件内容；随后逐一运行 `crashtest 0` 至 `crashtest 5` 记录实测结果，并标注你在 `kernel/log.c` 中插入各断电钩子的具体函数与行号。现场验收将对照本表随机抽选至少 2 个阶段重放验证。

> 复验记录：2026-12-07 使用当前普通内核和 `make qemu-crash` 连续实测 Stage 0 至 Stage 5；各阶段的启动重放提示与 `cat crashfile` 输出均与下表一致。

| 断电阶段 | 模拟断电时刻（`log.c` 对应位置） | 重启时日志头 `header.n > 0`？ | `recover_from_log()` 动作 | `cat crashfile` 期望输出 | 你的代码插入位置与实测结果 |
| :---: | :--- | :---: | :--- | :--- | :--- |
| Stage 0 | 新事务开启（`begin_op`）之前 | 否（`n == 0`） | 无未完成提交，不重放 | `OLD-CONTENT` | `sys_crash_at(0)` 立即复位；实测 `OLD-CONTENT` |
| Stage 1 | `write_log()` 向磁盘日志数据区写入途中（仅写完前一半日志块） | 否（`n == 0`） | 放弃未提交日志，不重放 | `OLD-CONTENT` | `write_log()` 第 135--136 行；实测 `OLD-CONTENT` |
| Stage 2 | `write_log()` 日志数据块全部落盘、`write_head()` 提交标记尚未写入 | 否（`n == 0`） | 放弃未提交日志，不重放 | `OLD-CONTENT` | `commit()` 第 146--147 行；实测 `OLD-CONTENT` |
| Stage 3 | `write_head()` 提交标记（`header.n > 0`）刚落盘、`install_trans` 未开始 | 是（`n > 0`） | 执行 `install_trans(1)` 重放至原位并清零日志头 | `STAGE-3-COMMITTED` | `commit()` 第 149--150 行；实测重放 2 块并输出 `STAGE-3-COMMITTED` |
| Stage 4 | `install_trans(0)` 向磁盘原位块回写一半时断电 | 是（`n > 0`） | 重新执行 `install_trans(1)` 覆盖写回全部原位块并清零日志头 | `STAGE-4-COMMITTED` | `install_trans()` 第 74--76 行；实测重放 2 块并输出 `STAGE-4-COMMITTED` |
| Stage 5 | `install_trans(0)` 全部写回原位、日志头尚未清零复位前断电 | 是（`n > 0`） | 幂等重放 `install_trans(1)` 后清零日志头，数据不产生叠加副作用 | `STAGE-5-COMMITTED` | `commit()` 第 152--153 行；实测重放 2 块并输出 `STAGE-5-COMMITTED` |

## 操作步骤（针对 `Stage 0` ～ `Stage 5`）

1. 执行 `make clean && make qemu-crash` 启动进入磁盘加载的 `sh>`；该专用目标只在检测到受控断电标记后自动重启。测试完成后可按 `Ctrl+A`，松开后按 `X` 退出，手动退出不会再次启动。
2. 输入 `crashtest <N>`（`N` 依次取 `0`、`1`、`2`、`3`、`4`、`5`）：
   - 程序先创建并完整提交基线文件 `crashfile`（内容为 `OLD-CONTENT`）；
   - 随后触发或武装第 `N` 阶段断电，系统打印 `[crash] injecting power-off at stage N` 并自动热复位重启。
3. 重启回到 `sh>` 后，观察启动日志是否打印 `recover_from_log` 重放提示，再输入 `cat crashfile` 校验文件内容是否与上表一致。
4. 将六个阶段的实测输出与 `log.c` 钩子行号填入上表，归入 `doc/lab6/crashmap.md` 提交。
