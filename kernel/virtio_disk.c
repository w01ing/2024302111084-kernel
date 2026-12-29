/* 预置支撑代码（请勿修改） —— QEMU VirtIO MMIO 磁盘设备驱动（lab6 v2）
 *
 * QEMU 启动参数要求（详见 gifts/Makefile.upgrade）：
 *   -global virtio-mmio.force-legacy=false
 *   -drive file=fs.img,if=none,format=raw,id=x0
 *   -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0
 *
 * 与 lab4 标准睡眠唤醒接口衔接：
 *   统一使用双参数 sleep(chan, &disk.vdisk_lock) 与 wakeup(chan)，
 *   数据传输完成中断等待通道为缓存块指针 b。
 */

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "fs.h"
#include "buf.h"
#include "virtio.h"

#define R(r) ((volatile uint32 *)(VIRTIO0 + (r)))

static struct disk {
  // virtqueue 的三块共享内存：描述符表、驱动可用环、设备完成环。
  struct virtq_desc *desc;
  struct virtq_avail *avail;
  struct virtq_used *used;

  char free[NUM];              // 描述符空闲位图（1 表示可分配）
  uint16 used_idx;             // 驱动已经消费到的 used 环下标

  struct {
    struct buf *b;             // 该请求对应的块缓存，用作睡眠通道
    char status;               // 设备写回的单字节完成状态
  } info[NUM];

  struct virtio_blk_req ops[NUM]; // 每条请求链的块设备命令头

  struct spinlock vdisk_lock;
} disk;

// virtio 磁盘驱动初始化。
//
// 该函数在系统启动时被调用一次，负责完成 VirtIO 规范要求的初始化流程：
//   1. 探测 MMIO 区域，确认挂载的是 QEMU 提供的 virtio-blk 设备；
//   2. 按规范顺序复位设备并推进状态位（ACKNOWLEDGE → DRIVER → FEATURES_OK → DRIVER_OK）；
//   3. 与设备协商特性（本驱动只保留最基础的功能）；
//   4. 分配并注册请求队列的三块共享内存：描述符表 desc、可用环 avail、已用环 used；
//   5. 通知设备队列已就绪，驱动正式可以提交 I/O 请求。
//
// 由于本内核使用恒等物理映射（虚拟地址 == 物理地址），
// 可以把内核分配的页地址直接写进 MMIO 寄存器交给设备 DMA 使用。
void
virtio_disk_init(void)
{
  uint32 status = 0;

  // 初始化保护磁盘请求队列的自旋锁。
  // virtio_disk_rw 在提交请求前会持有这把锁，防止多个 CPU 同时操作队列。
  initlock(&disk.vdisk_lock, "virtio_disk");

  // 通过 MMIO 寄存器读取设备标识，确认该地址上确实挂着 virtio-blk。
  //   MAGIC_VALUE  = 0x74726976，即 ASCII "virt" 的小端表示；
  //   VERSION      = 2，表示使用 VirtIO 1.x（现代 MMIO 接口）；
  //   DEVICE_ID    = 2，表示块设备（block device）；
  //   VENDOR_ID    = 0x554d4551，即 ASCII "QEMU" 的小端表示。
  // 任一不匹配说明不是预期的设备，直接 panic。
  if (*R(VIRTIO_MMIO_MAGIC_VALUE) != 0x74726976 ||
      *R(VIRTIO_MMIO_VERSION) != 2 || *R(VIRTIO_MMIO_DEVICE_ID) != 2 ||
      *R(VIRTIO_MMIO_VENDOR_ID) != 0x554d4551) {
    panic("could not find virtio disk");
  }

  // 按 VirtIO 规范顺序复位并确认设备。
  // 向 STATUS 写 0 即"复位"：清空所有状态位，设备回到初始状态。
  *R(VIRTIO_MMIO_STATUS) = status;

  // 告知设备：驱动已经识别到该 VirtIO 设备。
  // ACKNOWLEDGE 是规范要求的第一步，表示"我看到你了"。
  status |= VIRTIO_CONFIG_S_ACKNOWLEDGE;
  *R(VIRTIO_MMIO_STATUS) = status;

  // 告知设备：驱动准备开始特性协商。
  // DRIVER 位表示驱动已经加载，接下来要读设备特性并决定用哪些。
  status |= VIRTIO_CONFIG_S_DRIVER;
  *R(VIRTIO_MMIO_STATUS) = status;

  // 读取设备支持的全部特性位图，然后按位清掉本驱动不打算使用的高级特性。
  // 协商原则：设备支持的特性 ∩ 驱动想用的特性 = 实际启用的特性。
  // 本驱动只使用最小三描述符请求（头 + 数据 + 状态），因此关闭以下可选特性：
  //   VIRTIO_BLK_F_RO          : 只读磁盘（本驱动不实现只读语义）
  //   VIRTIO_BLK_F_SCSI        : SCSI 命令透传
  //   VIRTIO_BLK_F_FLUSH       : 缓存刷新
  //   VIRTIO_BLK_F_CONFIG_WCE  : 配置写回缓存
  //   VIRTIO_BLK_F_MQ          : 多队列
  //   VIRTIO_F_ANY_LAYOUT      : 任意描述符布局
  //   VIRTIO_RING_F_EVENT_IDX  : 事件索引（精细化的中断抑制）
  //   VIRTIO_RING_F_INDIRECT_DESC : 间接描述符
  uint64 features = *R(VIRTIO_MMIO_DEVICE_FEATURES);
  features &= ~(1 << VIRTIO_BLK_F_RO);
  features &= ~(1 << VIRTIO_BLK_F_SCSI);
  features &= ~(1 << VIRTIO_BLK_F_FLUSH);
  features &= ~(1 << VIRTIO_BLK_F_CONFIG_WCE);
  features &= ~(1 << VIRTIO_BLK_F_MQ);
  features &= ~(1 << VIRTIO_F_ANY_LAYOUT);
  features &= ~(1 << VIRTIO_RING_F_EVENT_IDX);
  features &= ~(1 << VIRTIO_RING_F_INDIRECT_DESC);

  // 把协商后的特性子集写回设备。
  // 注意：只能写设备支持的特性位，否则设备可能拒绝。
  *R(VIRTIO_MMIO_DRIVER_FEATURES) = features;

  // 告知设备：特性协商完成，请确认。
  // 设备会把 FEATURES_OK 置位表示"我接受了这组特性"。
  status |= VIRTIO_CONFIG_S_FEATURES_OK;
  *R(VIRTIO_MMIO_STATUS) = status;

  // 回读状态，确认 FEATURES_OK 仍然为 1。
  // 如果设备清掉了这一位，说明它不接受驱动选择的特性组合，必须中止初始化。
  status = *R(VIRTIO_MMIO_STATUS);
  if (!(status & VIRTIO_CONFIG_S_FEATURES_OK))
    panic("virtio disk FEATURES_OK unset");

  // 块设备使用队列 0；队列必须尚未被其他驱动初始化。
  // 通过 QUEUE_SEL 选择队列编号，之后再访问 QUEUE_* 寄存器都作用于该队列。
  *R(VIRTIO_MMIO_QUEUE_SEL) = 0;

  // QUEUE_READY 为 1 表示该队列已被初始化过。
  // 此处应为 0（尚未初始化），否则可能是重复初始化或设备被其他驱动占用。
  if (*R(VIRTIO_MMIO_QUEUE_READY))
    panic("virtio disk should not be ready");

  // 读取设备支持的最大队列长度。
  // 设备有上限，驱动选择的 NUM 必须 ≤ max，否则无法工作。
  uint32 max = *R(VIRTIO_MMIO_QUEUE_NUM_MAX);
  if (max == 0)
    panic("virtio disk has no queue 0");
  if (max < NUM)
    panic("virtio disk max queue too short");

  // 分配请求队列所需的三块页：
  //   disk.desc  : 描述符表（Descriptor Table），每个表项描述一段 DMA 缓冲区
  //   disk.avail : 可用环（Available Ring），驱动把"我提交了哪些描述符"写在这里
  //   disk.used  : 已用环（Used Ring），设备处理完把"我用完了哪些描述符"写在这里
  // 三者都是驱动与设备共享的内存，必须零初始化，避免设备读到脏数据。
  disk.desc = kalloc();
  disk.avail = kalloc();
  disk.used = kalloc();
  if (!disk.desc || !disk.avail || !disk.used)
    panic("virtio disk kalloc");
  memset(disk.desc, 0, PGSIZE);
  memset(disk.avail, 0, PGSIZE);
  memset(disk.used, 0, PGSIZE);

  // 三块页在本内核中使用恒等物理映射，可直接把地址交给设备 DMA。
  // 先告诉设备队列长度（驱动选定的描述符个数，必须 ≤ max）。
  *R(VIRTIO_MMIO_QUEUE_NUM) = NUM;

  // 把三块共享内存的物理地址写入对应寄存器。
  // 由于使用恒等映射，内核虚拟地址就是设备可见的物理地址，
  // 所以可以直接 (uint64)disk.desc 写入，无需 virt_to_phys 转换。
  // 每个地址分两次写：低 32 位写 *_LOW，高 32 位写 *_HIGH。
  //   QUEUE_DESC_*       : 描述符表地址
  //   DRIVER_DESC_*      : 可用环地址（驱动写、设备读）
  //   DEVICE_DESC_*      : 已用环地址（设备写、驱动读）
  *R(VIRTIO_MMIO_QUEUE_DESC_LOW) = (uint64)disk.desc;
  *R(VIRTIO_MMIO_QUEUE_DESC_HIGH) = (uint64)disk.desc >> 32;
  *R(VIRTIO_MMIO_DRIVER_DESC_LOW) = (uint64)disk.avail;
  *R(VIRTIO_MMIO_DRIVER_DESC_HIGH) = (uint64)disk.avail >> 32;
  *R(VIRTIO_MMIO_DEVICE_DESC_LOW) = (uint64)disk.used;
  *R(VIRTIO_MMIO_DEVICE_DESC_HIGH) = (uint64)disk.used >> 32;

  // 置位 QUEUE_READY，告诉设备"队列地址和长度都配好了，可以开始用了"。
  *R(VIRTIO_MMIO_QUEUE_READY) = 0x1;

  // 初始化驱动侧的"空闲描述符"位图。
  // disk.free[i] = 1 表示描述符 i 当前空闲，可被 alloc_desc 分配。
  // 之后 virtio_disk_rw 申请描述符时会从这里找 1，用完置回 1。
  for (int i = 0; i < NUM; i++)
    disk.free[i] = 1;

  // 最后一步：置位 DRIVER_OK，通知设备驱动已就绪，可以开始处理 I/O。
  // 此刻起，virtio_disk_rw 提交的请求设备才会真正处理。
  status |= VIRTIO_CONFIG_S_DRIVER_OK;
  *R(VIRTIO_MMIO_STATUS) = status;
}

static int
alloc_desc(void)
{
  // 调用者持有 disk.vdisk_lock，使描述符分配与释放串行化。
  for (int i = 0; i < NUM; i++) {
    if (disk.free[i]) {
      disk.free[i] = 0;
      return i;
    }
  }
  return -1;
}

static void
free_desc(int i)
{
  if (i >= NUM)
    panic("free_desc 1");
  if (disk.free[i])
    panic("free_desc 2");
  disk.desc[i].addr = 0;
  disk.desc[i].len = 0;
  disk.desc[i].flags = 0;
  disk.desc[i].next = 0;
  disk.free[i] = 1;
  // 唤醒因描述符不足而睡眠的提交者。
  wakeup(&disk.free[0]);
}

static void
free_chain(int i)
{
  // 沿 NEXT 位释放“命令头 -> 数据 -> 状态”整条描述符链。
  while (1) {
    int flag = disk.desc[i].flags;
    int nxt = disk.desc[i].next;
    free_desc(i);
    if (flag & VRING_DESC_F_NEXT)
      i = nxt;
    else
      break;
  }
}

// alloc3_desc：为一次 virtio-blk 请求原子地分配三个描述符。
//
// 背景：virtio-blk 的一次读/写请求固定由三个描述符串成一条链：
//   desc[0]：请求头（读/写方向、起始扇区）
//   desc[1]：数据缓冲区（1KiB 数据）
//   desc[2]：状态字节（设备完成后写回 0/错误码）
// 三者必须一起提交，缺一不可。
//
// 描述符来自 disk.free[] 这个空闲池，alloc_desc 每次取一个并标记为占用。
// 如果只分配了两个就失败，这两个已经占用的描述符必须归还，否则会泄漏——
// 池子里的描述符只减不增，泄漏几次后整个队列就再也分配不出描述符，
// 后续所有 I/O 都会卡死在 virtio_disk_rw 的 sleep 循环里。
//
// 参数：
//   idx : 输出参数，调用者传入 int[3] 数组，成功时填入三个描述符索引。
// 返回值：
//   0  : 三个描述符全部拿到，idx[0..2] 有效；
//  -1  : 中途某个分配失败，已分配的部分已回滚，调用者需要等待后重试。
//
// 调用者必须持有 disk.vdisk_lock（函数名没有 _locked 后缀，但
// 从调用点看它是在 acquire(&disk.vdisk_lock) 之后被调用的）。
static int
alloc3_desc(int *idx)
{
  // 一笔块请求必须原子获得三个描述符；失败时撤销本轮部分分配。
  //
  // "原子"在这里不是指硬件原子指令，而是指"要么三个都拿到，要么
  // 一个都不占"——通过失败时回滚来模拟这个语义。
  // 这里逐次调用 alloc_desc，每次成功就把索引记到 idx[i]。
  for (int i = 0; i < 3; i++) {
    // alloc_desc 从 disk.free[] 里找一个空闲描述符，返回其索引；
    // 如果池子空了（NUM 个描述符全被未完成的请求占着），返回 -1。
    idx[i] = alloc_desc();

    // 分配失败：必须把本轮已经拿到的 i 个描述符还回去。
    // 如果不还，这几个描述符就永远"泄漏"了——disk.free[] 里对应位
    // 已经是 0，但没有对应的请求会去 free_chain 释放它们。
    if (idx[i] < 0) {
      // 回滚：归还 idx[0..i-1] 这 i 个已经成功分配的描述符。
      // 注意循环上界是 j < i，不是 j < 3——只还已经拿到的，
      // 不碰 idx[i]（它是失败的，本来就没拿到）和 idx[i+1..2]（没动过）。
      for (int j = 0; j < i; j++)
        free_desc(idx[j]);

      // 告诉调用者"这次没拿到，需要 sleep 等待后重试"。
      // 调用者（virtio_disk_rw）看到 -1 会 sleep(&disk.free[0], ...)，
      // 等有请求完成、释放描述符后被唤醒，再调一次 alloc3_desc。
      return -1;
    }
  }

  // 三个描述符全部成功拿到，idx[0..2] 都有效，可以填描述符链了。
  return 0;
}

// virtio_disk_rw：向 virtio-blk 设备提交一次块读写请求，并等待完成。
//
// 这是文件系统与虚拟磁盘之间的唯一数据通道。上层（bread/bwrite）拿到一个
// struct buf 后调用它：
//   - write == 0：把磁盘上 b->blockno 块读进 b->data；
//   - write == 1：把 b->data 的内容写回 b->blockno 块。
//
// virtio-blk 的一次请求由三个描述符串成一条链：
//   desc[0]：请求头 virtio_blk_req，告诉设备"读还是写、从哪个扇区开始"；
//   desc[1]：数据缓冲区 b->data，长度 BSIZE，读时设备写、写时设备读；
//   desc[2]：状态字节，设备完成后写 0（成功）或非 0（出错）。
//
// 提交后通过 MMIO 的 QUEUE_NOTIFY 寄存器"敲门"通知设备；
// 然后 sleep 等待设备处理完并发中断，由中断处理程序 wakeup(b) 唤醒。
void
virtio_disk_rw(struct buf *b, int write)
{
  // 文件系统块为 1024B，VirtIO sector 为 512B，因此块号乘以 2。
  //
  // 文件系统层以 BSIZE（1024 字节）为单位读写，但 virtio-blk 协议以
  // 512 字节的"扇区"为寻址单位。所以第 blockno 个文件系统块对应
  // 磁盘上的第 blockno*2 个扇区。BSIZE/512 通常是 2。
  uint64 sector = b->blockno * (BSIZE / 512);

  // 获取磁盘驱动的全局自旋锁。
  // 这把锁保护：请求队列（avail/used 环）、描述符分配状态（disk.free）、
  // 以及每个请求的 disk.info 元数据。同一时刻只允许一个 CPU 提交请求。
  acquire(&disk.vdisk_lock);

  // idx[0..2] 用来存放本次请求分配到的三个描述符索引。
  int idx[3];

  // 申请三个空闲描述符。NUM 个描述符是循环复用的：
  //   - 如果当前有空闲链，alloc3_desc 返回 0 并填好 idx；
  //   - 如果没有，说明队列里所有描述符都被未完成的请求占着，
  //     必须在 &disk.free[0] 这个等待通道上 sleep，等有描述符被释放。
  //
  // sleep 会释放 disk.vdisk_lock，因此等待期间其他进程可以继续提交或
  // 完成请求；被唤醒后重新持有锁，继续循环尝试分配。
  while (1) {
    if (alloc3_desc(idx) == 0) {
      break;
    }
    sleep(&disk.free[0], &disk.vdisk_lock);
  }

  // 描述符 0：设备只读的请求头，说明读/写方向与起始扇区。
  //
  // disk.ops 是每个描述符对应的"业务数据区"（请求头 + 状态字节），
  // 和 disk.desc（描述符表本身）分开存，避免设备改写描述符表。
  // 每个 idx 对应一个固定的 ops 槽位，后续靠 idx[0] 定位它。
  struct virtio_blk_req *buf0 = &disk.ops[idx[0]];

  // 设置请求类型：OUT = 写（数据从内存到磁盘），IN = 读（数据从磁盘到内存）。
  if (write)
    buf0->type = VIRTIO_BLK_T_OUT;
  else
    buf0->type = VIRTIO_BLK_T_IN;

  // reserved 字段协议要求填 0。
  buf0->reserved = 0;

  // 起始扇区号（512 字节为单位）。
  buf0->sector = sector;

  // 填充描述符 0 本身：指向请求头，长度 sizeof(struct virtio_blk_req)。
  // flags 里的 VRING_DESC_F_NEXT 表示"后面还有一个描述符"，
  // next 字段指出下一个描述符是 idx[1]。
  disk.desc[idx[0]].addr = (uint64)buf0;
  disk.desc[idx[0]].len = sizeof(struct virtio_blk_req);
  disk.desc[idx[0]].flags = VRING_DESC_F_NEXT;
  disk.desc[idx[0]].next = idx[1];

  // 描述符 1：实际 1KiB 数据。磁盘读时允许设备写入内存。
  //
  // addr 指向 b->data（文件系统块缓冲区），len = BSIZE（1024）。
  // flags 的方向位决定 DMA 方向：
  //   - 写请求（write=1）：数据从内存到设备，flags 不置 WRITE；
  //   - 读请求（write=0）：数据从设备到内存，必须置 VRING_DESC_F_WRITE，
  //     否则设备会拒绝往这块内存写（安全性）。
  // 无论读写，都要继续串链，所以再或上 VRING_DESC_F_NEXT。
  disk.desc[idx[1]].addr = (uint64)b->data;
  disk.desc[idx[1]].len = BSIZE;
  if (write)
    disk.desc[idx[1]].flags = 0;                          // 设备读内存
  else
    disk.desc[idx[1]].flags = VRING_DESC_F_WRITE;         // 设备写内存
  disk.desc[idx[1]].flags |= VRING_DESC_F_NEXT;
  disk.desc[idx[1]].next = idx[2];

  // 描述符 2：设备完成后写回状态字节，0 表示成功。
  //
  // 先预置 status = 0xff（一个"尚未完成"的哨兵值）。
  // 设备处理完链后会把 0（OK）或 VIRTIO_BLK_S_IOERR 等写进这个字节。
  // 描述符本身是"设备写"，所以置 VRING_DESC_F_WRITE；
  // 它是链尾，不再有 NEXT，next = 0。
  disk.info[idx[0]].status = 0xff;
  disk.desc[idx[2]].addr = (uint64)&disk.info[idx[0]].status;
  disk.desc[idx[2]].len = 1;
  disk.desc[idx[2]].flags = VRING_DESC_F_WRITE;
  disk.desc[idx[2]].next = 0;

  // 在驱动侧标记"这个 buf 正在被磁盘处理"。
  // 中断处理程序 virtio_disk_intr 完成请求时会把它清 0 并 wakeup(b)。
  // 这里同时把 b 挂到 disk.info[idx[0]].b，便于中断时找回是哪个 buf。
  b->disk = 1;
  disk.info[idx[0]].b = b;

  // 把链头描述符的索引写进 avail 环，正式"告诉设备我要提交这个请求"。
  //
  // avail->ring 是一个环形数组，idx 是累计提交数（不是模 NUM 的下标），
  // 所以写入位置是 idx % NUM。设备读取时用同样的取模方式。
  disk.avail->ring[disk.avail->idx % NUM] = idx[0];

  // 屏障保证描述符内容先于 avail.idx 对设备可见。
  //
  // 关键顺序问题：设备看到 avail->idx 增加后就会去读 ring 和 desc，
  // 如果 CPU/编译器把 idx 的写重排到 desc 的写之前，设备可能读到
  // 一个"指向半初始化描述符"的索引，导致 DMA 到错误地址。
  // io_fence 阻止这种重排。
  io_fence();
  disk.avail->idx += 1;
  io_fence();

  // 敲门通知设备处理队列 0。
  // 写 MMIO 寄存器触发 QEMU 侧 virtio-blk 设备模型开始处理：
  // 它会按 avail 环取出 idx[0]，顺着 desc 链做 DMA，完成后写 used 环
  // 并产生中断。
  *R(VIRTIO_MMIO_QUEUE_NOTIFY) = 0;

  // sleep 会释放磁盘自旋锁；中断处理完成后以 b 为通道唤醒。
  //
  // 等待期间 vdisk_lock 被释放，其他 CPU 可以继续提交请求。
  // 中断处理程序 virtio_disk_intr 扫描 used 环，找到本请求，
  // 检查 desc[2] 的状态字节，把 b->disk 置 0，然后 wakeup(b)。
  // 这里醒来后循环条件 b->disk == 1 为假，跳出循环。
  while (b->disk == 1) {
    sleep(b, &disk.vdisk_lock);
  }

  // 请求完成，解除 b 与本次请求的关联。
  disk.info[idx[0]].b = 0;

  // 释放本次使用的三个描述符，把它们归还到 disk.free 空闲链。
  // 归还后其他被 sleep 在 &disk.free[0] 上的进程可以被唤醒
  // （free_chain 内部或后续逻辑负责 wakeup）。
  free_chain(idx[0]);

  // 释放磁盘驱动全局锁，本次 I/O 结束。
  release(&disk.vdisk_lock);
}


// virtio_disk_intr：virtio-blk 设备的中断处理函数。
//
// 当设备处理完一个（或多个）请求后，会产生中断。中断处理的核心工作只有两件：
//   1. 确认中断（写 INTERRUPT_ACK），防止重复触发；
//   2. 扫描 used 环，把每个"已完成"的请求对应的 buf 标记为完成，
//      并 wakeup 等待它的进程。
//
// 设计原则：中断上下文里只做"登记完成 + 唤醒"，不做任何长路径操作。
// 真正的"检查状态、释放描述符、返回用户"由被唤醒的 virtio_disk_rw 在
// 进程上下文中完成。这样中断处理尽可能短，减少关中断时间。
//
// 重入保证：函数全程持 disk.vdisk_lock，因此即使多个 CPU 同时收到中断，
// 也只有一个在执行扫描，另一个会等锁。used_idx 的推进是串行的。
void
virtio_disk_intr(void)
{
  // 获取磁盘驱动的全局自旋锁。
  // 保护 used 环的扫描、disk.used_idx 的推进、以及 disk.info[] 的读取。
  // virtio_disk_rw 提交请求和清理时也持这把锁，二者互斥。
  acquire(&disk.vdisk_lock);

  // 读中断状态寄存器，把"当前挂起的中断原因"回写给 ACK 寄存器，确认中断。
  //
  // VirtIO MMIO 的 INTERRUPT_STATUS 是一个位图：
  //   bit 0 = used 环更新（有请求完成）；
  //   bit 1 = 配置变化（本驱动不关心）。
  // 写 INTERRUPT_ACK 的对应位即"我已处理"，设备会清除对应挂起位；
  // 不清的话中断线会一直拉高，导致中断风暴。
  // & 0x3 表示"把两位都确认掉"——即使本次只处理了 used 更新，
  // 也顺手清掉配置变化位，避免它残留。
  *R(VIRTIO_MMIO_INTERRUPT_ACK) = *R(VIRTIO_MMIO_INTERRUPT_STATUS) & 0x3;

  // 屏障保证 ACK 写操作对设备可见，防止编译器/CPU 把它重排到后面的读之前。
  // 这保证"确认中断"一定发生在"读取 used 环"之前，时序清晰。
  io_fence();

  // 一次中断可能合并多个完成项，因此消费到设备的最新 used.idx。
  //
  // used 环的语义：
  //   - disk.used->idx 是"设备已完成的累计数量"（由设备递增）；
  //   - disk.used_idx   是"驱动已消费到的累计数量"（由驱动递增）；
  //   两者之差就是"已完成为被驱动处理"的请求数。
  // 设备可能一次中断通知多个完成（批量），所以这里用 while 而不是 if，
  // 循环消费直到追上设备的最新值。
  while (disk.used_idx != disk.used->idx) {
    // 屏障：保证先读到设备更新后的 used->ring 内容，再读 id。
    // 防止 CPU 乱序导致读到"idx 已更新但 ring 项还没写完"的中间状态。
    io_fence();

    // 从 used 环取出一个已完成请求的"链头描述符索引"。
    // ring 是环形数组，下标用累计计数对 NUM 取模。
    // 注意：这里取出的 id 是链头（desc[0] 的索引），不是三个描述符的索引，
    // 因为设备靠 desc 链的 next 就能找到后两个。
    int id = disk.used->ring[disk.used_idx % NUM].id;

    // 检查设备写回的状态字节。
    // 0 = 成功；非 0 表示设备报告 I/O 错误（如 VIRTIO_BLK_S_IOERR）。
    // 在中断上下文里直接 panic 是 xv6 的简化处理——真实 OS 会把错误
    // 传给上层（如 bread 返回失败、文件系统标记只读等），但 xv6 假设
    // 磁盘不会出错，出错就是不可恢复的严重问题。
    if (disk.info[id].status != 0)
      panic("virtio_disk_intr status");

    // 找回提交这个请求时登记的 buf 指针。
    // virtio_disk_rw 在提交前把 b 存进 disk.info[idx[0]].b，
    // 中断这里取出来，通过 b 通知等待者"你的请求完成了"。
    struct buf *b = disk.info[id].b;

    // 清除"正在被磁盘处理"标志。
    // virtio_disk_rw 里的 while (b->disk == 1) sleep(b, ...) 就是等这个位变 0。
    // 由于中断处理持 vdisk_lock，而 sleep 醒来后会重新拿这把锁，
    // 这里的写和 virtio_disk_rw 里的读是串行化的，不需要额外原子操作。
    b->disk = 0;

    // 唤醒等待这个 buf 的进程（virtio_disk_rw 里 sleep(b, ...) 的那个）。
    // 只登记完成并唤醒，不在中断上下文执行长路径。
    //
    // 为什么不在中断里直接 free_chain、清 disk.info[id].b、返回结果？
    //   - 中断上下文不能睡眠，也不能做复杂操作；
    //   - 释放描述符、更新 b 的状态需要和 virtio_disk_rw 的清理逻辑配合，
    //     放在进程上下文里做更清晰；
    //   - 中断应该尽快返回，减少关中断时间，唤醒让后续工作在进程上下文完成。
    // 所以这里只做"通知"，不做"清理"。
    wakeup(b);

    // 推进驱动侧的消费计数，表示这个完成项已处理。
    // 下一次循环会检查是否还有新的完成项（disk.used_idx != disk.used->idx）。
    disk.used_idx += 1;
  }

  // 释放磁盘驱动全局锁，中断处理结束。
  // 被唤醒的 virtio_disk_rw 会重新竞争这把锁，完成清理工作。
  release(&disk.vdisk_lock);
}
