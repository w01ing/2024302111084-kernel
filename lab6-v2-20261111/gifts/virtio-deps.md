# 预置支撑代码 · virtio_disk 驱动依赖接口定义与硬件接线清单（v2）

> VirtIO 设备硬件协议本身**不属于本课程核心教学目标**；驱动程序作为预置底层支撑发放。学生只需
> 完成下方硬件接线清单，并确保自主设计的缓存层（`buf.h` / `bio.c`）满足以下接口约定即可衔接。

## 1. 驱动暴露的核心函数（请在 `kernel/defs.h` 中声明）

```c
struct buf;
void virtio_disk_init(void);                    // 在 main() 开启内核分页与中断控制器后调用一次
void virtio_disk_rw(struct buf *b, int write);  // write=1 表示写盘，write=0 表示读盘
void virtio_disk_intr(void);                    // 在 trap.c 的 devintr() 捕获 VIRTIO0_IRQ 时调用
```

## 2. 内核页表与外部中断接线清单（阶段一必做）

`lab3` 完成的内核仅映射了串口 `UART0` 与中断控制器 `PLIC`，尚未接入磁盘与复位设备：

1. **内核页表恒等映射（`kernel/vm.c:kvminit()`）**：
   - 映射 VirtIO 磁盘寄存器页 `VIRTIO0`（物理地址 `0x10001000`，长度 `PGSIZE`，权限 `PTE_R | PTE_W`）；
   - 映射 SiFive test 复位设备页 `TEST_DEVICE_PA`（物理地址 `0x100000`，长度 `PGSIZE`，权限 `PTE_R | PTE_W`，供阶段三 `crash_at()` 写复位魔数）。
2. **PLIC 中断使能与分发（`kernel/trap.c`）**：
   - 在 `plicinit()` 中设置 `VIRTIO0_IRQ`（中断号 `1`）的优先级为 `1`：`*(uint32 *)(PLIC + VIRTIO0_IRQ * 4) = 1;`；
   - 在 `plicinithart()` 的 S 态使能位掩码中并入 `(1 << VIRTIO0_IRQ)`；
   - 在 `devintr()` 的外部中断分支中增加 `else if (irq == VIRTIO0_IRQ) { virtio_disk_intr(); }`。

## 3. `struct buf` 需包含的最小字段集（`kernel/buf.h`）

| 字段 | 数据类型 | 语义说明 |
| :--- | :--- | :--- |
| `valid` | `int` | 缓存块数据是否已从磁盘读入（`0`=未读入，`1`=有效） |
| `disk` | `int` | 传输状态标志：驱动发起 DMA 传输时置 `1`，中断完成清 `0` |
| `dirty` | `int` | 脏块标志：内存数据已修改但尚未写回原位磁盘块 |
| `dev` | `uint` | 设备号（根文件系统固定为 `ROOTDEV = 1`） |
| `blockno` | `uint` | 磁盘逻辑块号（驱动换算扇区号 `sector = blockno * (BSIZE / 512)`） |
| `lock` | `struct sleeplock` | 保护本缓存块 `data[]` 读写与有效位的睡眠锁 |
| `refcnt` | `uint` | 当前持有或通过 `bpin` 固定本槽位的引用计数 |
| `data[BSIZE]` | `uchar[BSIZE]` | 存放 1024 字节磁盘块数据的缓冲区 |

此外，请按你的 `LAB6_REPLACE_POLICY` 在 `struct buf` 中补充替换策略所需的元数据字段（如入队序号、最近访问序号、二次机会访问位或访问频次计数）。

## 4. 驱动对内核调用上下文的要求

1. `virtio_disk_rw` 内部在 `b->disk == 1` 期间调用双参数 **`sleep(b, &disk.vdisk_lock)`** 进入休眠——因此调用者必须处于**拥有进程上下文的内核线程**（`myproc() != 0`），且调用前**不得持有任何自旋锁**（仅持有当前缓存块的睡眠锁 `b->lock`）。
2. 磁盘传输完成中断在 `virtio_disk_intr()` 中对通道 **`b`** 执行 **`wakeup(b)`**（并在释放描述符时对 `&disk.free[0]` 执行 `wakeup`），复用你在 `lab4` 实现的 `sleep` / `wakeup` 机制。
3. 文件系统初始化 `fsinit(ROOTDEV)`（含超级块读取与日志恢复 `recover_from_log()`）内部会调用 `bread` 触发磁盘睡眠等待，**严禁在 `main()` 无进程上下文阶段直接调用**，必须在首个用户进程首次被调度进入的 `forkret()` 函数中（释放 `p->lock` 并开启中断后）执行。
