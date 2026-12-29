/*
 * LAB3：虚拟内存和物理页管理实现。
 *
 * Lab2 使用 satp=0 的裸地址模式，用户地址基本等同于物理地址；
 * Lab3 改为 Sv39 三级页表后，所有用户代码、数据、栈和页表页都必须
 * 从物理页分配器取得，再通过 PTE 建立 VA -> PA 的映射。
 */
#include "types.h"
#include "riscv.h"
#include "memlayout.h"
#include "course_sid.h"
#include "proc.h"
#include "spinlock.h"
#include "trap.h"
#include "vm.h"

extern char kernel_end[];
extern void printf(const char *, ...);

#define KERNEL_MAP_2M (1UL << 21)
#define TOTAL_PAGES ((PHYSTOP - KERNBASE) / PGSIZE)

/* LAB3：空闲物理页链表节点。节点本身放在空闲页的起始位置。 */
struct run { struct run *next; };
/*
 * LAB5_REFCNT_SCHEME=1：按物理页号索引全局引用计数数组。
 * freelist、refcnt 和三个统计量必须在同一把 kmem.lock 下改变，避免
 * “页面已重新分配但旧引用仍在递减”之类的竞态。
 */
static struct {
  struct spinlock lock;
  struct run *freelist;
  /* refcnt[i] 等于指向第 i 个可分配物理页的有效拥有者/映射数量。 */
  uint16 refcnt[TOTAL_PAGES];
  /* 空闲页数，用于分配器守恒自测。 */
  uint64 free_pages;
  /* refcnt > 1 的物理页数量，而不是所有额外引用的数量。 */
  uint64 shared_pages;
  /* 只统计真正发生“分配新页 + 复制 4 KiB”的 COW 分离。 */
  uint64 cow_copies;
} kmem;
/*
 * 串行化完整 COW 分离事务：检查 PTE/refcnt、复制或原地恢复、替换 PTE、
 * 递减旧引用。它与 kmem.lock 分工，后者只保护分配器的短临界区。
 */
static struct spinlock cow_lock;
static uint64 alloc_lo, alloc_hi;
/* 内核根页表放在静态数组中，避免建立内核页表时依赖自身的映射。 */
static uint64 kernel_pt_store[512] __attribute__((aligned(PGSIZE)));
/* copyin/copyout 使用的当前用户页表；单进程简化运行时只需要一个。 */
static pagetable_t active_user_pt;

/* LAB3：新分配页必须清零，避免新用户页看到旧数据。 */
static void zero_page(void *p) {
  uint64 *w = p;
  for (int i = 0; i < PGSIZE / 8; i++) w[i] = 0;
}

/* LAB3：释放页填充固定字节，帮助发现释放后继续使用等错误。 */
static void junk_page(void *p) {
  uint8 *b = p;
  for (uint64 i = 0; i < PGSIZE; i++) b[i] = 0x5a;
}

static uint64
page_index(uint64 pa)
{
  return (pa - KERNBASE) / PGSIZE;
}

static int
valid_alloc_page(uint64 pa)
{
  return pa >= alloc_lo && pa < alloc_hi &&
         (pa & (PGSIZE - 1)) == 0;
}

/* 调用者必须持有 kmem.lock。 */
static void free_push_locked(uint64 p) {
  struct run *r = (struct run *)p;
  r->next = kmem.freelist;
  kmem.freelist = r;
  kmem.free_pages++;
}

/*
 * LAB3：初始化物理页分配器。
 * 可用区间从内核镜像结束处开始，到按课程要求扣除保留页后的 PHYSTOP
 * 结束。LAB3_ALLOC_ORDER 只改变分配顺序，不改变可用物理页集合。
 */
void kinit(void) {
  uint64 p, npages, i;
  initlock(&kmem.lock, "kmem");
  initlock(&cow_lock, "cow");//保护完整的 COW 分离过程
  //计算可分配物理页的范围
  alloc_lo = PGROUNDUP((uint64)kernel_end);//kernel_end 是链接脚本导出的符号，表示内核镜像结束位置。
  alloc_hi = PHYSTOP - (uint64)LAB3_MEMCAP_DELTA * PGSIZE;//PHYSTOP 是 QEMU RAM 的结束位置：
  kmem.freelist = 0;
  kmem.free_pages = 0;

  kmem.shared_pages = 0;//启动时没有引用计数大于 1 的共享物理页。
  kmem.cow_copies = 0;//启动时还没有发生实际 COW 页面复制。
  for (i = 0; i < TOTAL_PAGES; i++)
    kmem.refcnt[i] = 0;//所有可管理物理页一开始都没有被分配和引用。
  if (alloc_hi <= alloc_lo) return;
  npages = (alloc_hi - alloc_lo) / PGSIZE;

  /*
   * 链表采用头插法，因此初始化时要反向遍历，才能得到配置要求的
   * 首次分配顺序。每个页先填充 junk，后续 kalloc 会清零它。
   */
  if (LAB3_ALLOC_ORDER == 0) {//升序分配
    /* Prepending high-to-low makes the lowest page the first allocation. */
    for (p = alloc_hi; p != alloc_lo;) {
      p -= PGSIZE;
      junk_page((void *)p);
      free_push_locked(p);
    }
  } else if (LAB3_ALLOC_ORDER == 2) {//从中点附近开始交替分配
    /* midpoint, midpoint-1, midpoint+1, midpoint-2, ... */
    uint64 center = (npages - 1) / 2;
    for (i = npages; i != 0; i--) {
      uint64 k = i - 1;
      uint64 index = (k & 1) ? center + (k + 1) / 2 : center - k / 2;
      p = alloc_lo + index * PGSIZE;
      junk_page((void *)p);
      free_push_locked(p);
    }
  } else {//降序分配
    /* Prepending low-to-high makes the highest page the first allocation. */
    for (p = alloc_lo; p < alloc_hi; p += PGSIZE) {
      junk_page((void *)p);
      free_push_locked(p);
    }
  }//kinit把所有可用物理页串成一个单向空闲链表
}

/* LAB3/LAB5：取出空闲页，建立唯一引用(refcnt=1)，再清零页面。 */
void *kalloc(void) {
  /* 取出一个空闲页；清零动作既初始化新页，也隔离上一个拥有者的数据。 */
  acquire(&kmem.lock);
  struct run *r = kmem.freelist;
  if (r) {
    kmem.freelist = r->next;
    kmem.free_pages--;
    kmem.refcnt[page_index((uint64)r)] = 1;
  }
  release(&kmem.lock);
  if (r)
    zero_page(r);
  return r;
}

/*
 * LAB5：kfree 在 COW 下表示“释放一个引用”，不一定真的释放物理页。
 * 计数从 2 降到 1 时，该页不再共享；从 1 降到 0 时才毒化并归还。
 */
void kfree(void *pa) {
  uint64 p = (uint64)pa;
  if (!valid_alloc_page(p))
    return;

  acquire(&kmem.lock);
  uint64 idx = page_index(p);
  if (kmem.refcnt[idx] < 1)
    panic("kfree: refcnt underflow");
  kmem.refcnt[idx]--;
  if (kmem.refcnt[idx] == 1)
    kmem.shared_pages--;
  if (kmem.refcnt[idx] == 0) {
    junk_page(pa);
    free_push_locked(p);
  }
  release(&kmem.lock);
}

void
kref_inc(uint64 pa)
{
  // 校验物理页地址 pa 是否是一个合法的已分配页；非法则直接 panic
  if (!valid_alloc_page(pa))
    panic("kref_inc: invalid pa");

  // 获取内核内存管理器的全局锁，保证引用计数的并发修改是原子的
  acquire(&kmem.lock);

  // 将物理地址 pa 转换为页帧数组下标 idx
  uint64 idx = page_index(pa);

  // 引用计数小于 1 说明该页当前是空闲页，不应该被增加引用
  if (kmem.refcnt[idx] < 1)
    panic("kref_inc: free page");

  // 引用计数已经达到 uint16 的最大值，继续增加会溢出
  if (kmem.refcnt[idx] == (uint16)-1)
    panic("kref_inc: overflow");

  /*
   * 引用计数从 1 变成 2 时，表示该物理页第一次进入“共享集合”。
   * 此时只增加一次 shared_pages 统计；后续再从 2 变成 3 等不再增加。
   */
  if (kmem.refcnt[idx] == 1)
    kmem.shared_pages++;

  // 增加该物理页的引用计数
  kmem.refcnt[idx]++;

  // 释放内核内存管理器全局锁
  release(&kmem.lock);
}

uint16
kref_get(uint64 pa)
{
  // 校验物理页地址 pa 是否合法；不合法则直接返回 0，表示引用计数无效
  if (!valid_alloc_page(pa))
    return 0;

  // 获取内核内存管理器的全局锁，保证读取引用计数时不会与并发修改产生竞争
  acquire(&kmem.lock);

  // 将物理地址 pa 转换为页帧数组下标，读取该物理页当前的引用计数
  uint16 count = kmem.refcnt[page_index(pa)];

  // 释放内核内存管理器全局锁
  release(&kmem.lock);

  // 返回读取到的引用计数
  return count;
}

uint64
kshared_count(void)
{
  /* 返回快照；调用者不能用该值代替锁内的引用计数决策。 */
  acquire(&kmem.lock);
  uint64 count = kmem.shared_pages;
  release(&kmem.lock);
  return count;
}

uint64
kcow_copy_count(void)
{
  /* pmc(0) 读取系统级累计值，进程退出后也不会清零。 */
  acquire(&kmem.lock);
  uint64 count = kmem.cow_copies;
  release(&kmem.lock);
  return count;
}

uint64
kfree_count(void)
{
  acquire(&kmem.lock);
  uint64 count = kmem.free_pages;
  release(&kmem.lock);
  return count;
}

uint64
vm_free_count(void)
{
  return kfree_count();
}

void
kref_selftest(void)
{
  /*
   * 启动时自检：构造引用计数 1 -> 3 -> 2 -> 1 -> 0 的完整生命周期，验证：
   * 1. 非最后一次 kfree 不会破坏页面内容（内容保持 0xa5）；
   * 2. shared_pages 只在跨越 refcnt=1 边界时增减（1->2 增加，2->1 减少）；
   * 3. 最后一次 kfree 才把页面填充为 0x5a，且空闲页总数恢复。
   */

  // 记录测试开始前的空闲页数量与共享页数量，作为基准值
  uint64 free0 = kfree_count();
  uint64 shared0 = kshared_count();

  // 分配一页物理内存，并检查其初始引用计数必须为 1
  uint8 *p = kalloc();
  if (!p || kref_get((uint64)p) != 1)
    panic("kref selftest: alloc");

  // 用 0xa5 填充整页，作为“非最后一个 kfree 不破坏内容”的检测标记
  for (uint64 i = 0; i < PGSIZE; i++)
    p[i] = 0xa5;

  // 两次增加引用计数，使计数由 1 变为 3（模拟该页被共享）
  kref_inc((uint64)p);
  kref_inc((uint64)p);

  // 校验：引用计数应为 3，且共享页数量相比基准只增加 1（1->2 时增加）
  if (kref_get((uint64)p) != 3 || kshared_count() != shared0 + 1)
    panic("kref selftest: share");

  // 第一次释放：引用计数 3 -> 2，页面内容应保持不变（仍为 0xa5）
  kfree(p);
  if (kref_get((uint64)p) != 2 || p[0] != 0xa5 ||
      p[PGSIZE - 1] != 0xa5)
    panic("kref selftest: release 2");

  // 第二次释放：引用计数 2 -> 1，页面内容仍应保持不变（仍为 0xa5）
  kfree(p);
  if (kref_get((uint64)p) != 1 || p[0] != 0xa5 ||
      p[PGSIZE - 1] != 0xa5)
    panic("kref selftest: release 1");

  // 第三次释放（最后一次）：引用计数 1 -> 0，页面真正被回收
  // 校验：引用计数归 0；页面尾部被填充为 0x5a（表示已释放标记）；
  // 空闲页总数、共享页数量恢复到测试前基准，且 COW 复制次数仍为 0
  kfree(p);
  if (kref_get((uint64)p) != 0 || p[PGSIZE - 1] != 0x5a ||
      kfree_count() != free0 ||
      kshared_count() != shared0 || kcow_copy_count() != 0)
    panic("kref selftest: restore");

  // 所有断言均通过，打印自检成功信息（包含基准空闲页数、共享页数、COW 复制次数）
  printf("lab5 kref selftest: pass free=%ld shared=%ld copies=%ld\n",
         (long)free0, (long)shared0, (long)kcow_copy_count());
}

/*
 * LAB3：沿 Sv39 的 L2 -> L1 -> L0 三级索引查找最终 PTE。
 * 中间项没有 R/W/X 时表示页表指针；alloc 非零时，缺失的中间页表
 * 由 kalloc() 创建。最终返回的是 PTE 的地址，而不是物理页地址。
 */
/**
 * walk: 遍历页表，找到指定虚拟地址对应的最低级（叶子层）页表项指针
 *
 * @param pt    当前页表基址（第一次调用时是 L2 根页表的基址）
 * @param va    要查找的虚拟地址
 * @param alloc 是否允许在遍历过程中自动分配缺失的中间级页表页
 * @return      成功返回指向 L0 页表项的指针；失败返回 0
 */
pte_t *walk(pagetable_t pt, uint64 va, int alloc) {
  /*
   * Sv39 架构要求虚拟地址必须有效。
   * MAXVA 通常是 1 << 38（即 0x4000000000），超过此范围的地址无法被映射。
   */
  if (va >= MAXVA) return 0;

  /*
   * Sv39 采用三级页表结构：L2（根） -> L1（中间） -> L0（叶子）。
   * PX(level, va) 宏负责从 va 中提取对应级别的 9 位索引（0~511）。
   * 循环从 L2 开始，走到 L1 结束，目的是把 pt 更新到 L0 页表的基址。
   */
  for (int level = 2; level > 0; level--) {
    // 获取当前级别的页表项（PTE）指针
    pte_t *p = &pt[PX(level, va)];

    if (*p & PTE_V) {
      /*
       * 当前 PTE 是有效的（Valid）。
       * 安全检查：如果这个 PTE 居然带有 R/W/X 权限，说明它是一个叶子节点（指向实际数据），
       * 而不是指向下一级页表的节点，这在遍历中间层时是非法的，直接返回 0。
       */
      if (PTE_FLAGS(*p) & (PTE_R | PTE_W | PTE_X)) return 0;

      /*
       * 将 PTE 中的物理页号 (PPN) 转换为物理地址 (PA)，
       * 因为内核通常直接映射物理内存，所以物理地址可以直接当作指针使用，
       * 更新 pt 指针，准备进入下一级循环。
       */
      pt = (pagetable_t)PTE2PA(*p);
    } else {
      /*
       * 当前 PTE 无效（不存在），说明下一级页表还没有被创建。
       */
      if (!alloc) return 0; // 如果 alloc 为 0（如仅查询），直接失败返回

      /*
       * 如果 alloc 为 1，则分配一个新的物理页作为下一级页表。
       * kalloc() 返回的是物理页的起始虚拟地址（因为是直接映射）。
       */
      pagetable_t child = kalloc();
      if (!child) return 0; // 物理内存耗尽，分配失败

      /*
       * 将新分配的页表页地址（转回物理地址 PPN），加上有效位 PTE_V，
       * 写入当前 PTE 中。注意：这里没有设置 R/W/X，说明它只是中间页表。
       */
      *p = PA2PTE(child) | PTE_V;

      // 进入新分配的下一级页表
      pt = child;
    }
  }

  /*
   * 循环结束后，pt 指向的是 L0 页表（叶子页表）的基址。
   * 返回 va 对应的 L0 页表项的指针。
   * 注意：此时返回的 PTE 可能有效也可能无效，需要调用者自行检查 *pte & PTE_V。
   */
  return &pt[PX(0, va)];
}

/* LAB3：建立一个 4 KiB 叶子映射，不负责释放调用者拥有的物理页。 */
static int map_one(pagetable_t pt, uint64 va, uint64 pa, uint64 perm) {
  /* map_one 只填写叶子 PTE，不拥有 pa，因此失败时不能替调用者释放 pa。 */
  pte_t *p = walk(pt, va, 1);
  if (!p || (*p & PTE_V)) return -1;
  *p = PA2PTE(pa) | perm | PTE_V | PTE_A;
  if (perm & PTE_W) *p |= PTE_D;
  return 0;
}

/* LAB3：判断中间页表是否已经没有有效子项。 */
static int table_empty(pagetable_t pt) {
  for (int i = 0; i < 512; i++)
    if (pt[i] & PTE_V) return 0;
  return 1;
}

/* LAB3：解除映射后向上回收已经空的中间页表。 */
static void prune_path(pagetable_t pt, uint64 va, int level) {
  /* 递归返回时检查子表是否为空；只有空表才能安全回收。 */
  pte_t *p = &pt[PX(level, va)];
  if (!(*p & PTE_V) || (PTE_FLAGS(*p) & (PTE_R | PTE_W | PTE_X))) return;
  pagetable_t child = (pagetable_t)PTE2PA(*p);
  if (level > 0) prune_path(child, va, level - 1);
  if (level > 0 && table_empty(child)) {
    *p = 0;
    kfree(child);
  }
}

/*
 * LAB3：批量建立连续虚拟区间的映射。
 * 先预检查重叠，再逐页建立映射；中途分配中间页表失败时，清除本次
 * 已写入的 PTE 并回收空中间页表，保证失败不会留下半成品页表。
 */
/**
 * mappages: 将一段连续的物理地址空间映射到指定的虚拟地址范围
 *
 * @param pt    目标页表（通常为当前进程的用户页表）
 * @param va    起始虚拟地址
 * @param size  要映射的内存大小（字节）
 * @param pa    起始物理地址
 * @param perm  页面权限（如 PTE_R | PTE_W | PTE_X | PTE_U）
 * @return      成功返回 0，失败返回 -1
 */
int mappages(pagetable_t pt, uint64 va, uint64 size, uint64 pa, uint64 perm) {
  // 1. 边界与合法性检查
  // size == 0 无意义；
  // va + size < va 说明发生了无符号整数溢出；
  // va + size > MAXVA 说明超出了允许的最大虚拟地址空间
  if (size == 0 || va + size < va || va + size > MAXVA) return -1;

  // 2. 计算需要映射的首页和末页的页对齐基地址
  // PGROUNDDOWN 将地址向下按页大小（如 4KB）对齐
  // (va + size - 1) 是为了正确处理恰好页对齐的情况（例如 va=0, size=4096，最后一页应该是 0 而不是 4096）
  uint64 a = PGROUNDDOWN(va), last = PGROUNDDOWN(va + size - 1);

  /*
   * 3. 预检查阶段（防重叠检查）
   * 先遍历整个目标虚拟地址范围，检查是否已经存在有效的叶子映射。
   * 这样做的好处是：如果发生冲突，直接返回失败，此时还没有建立任何新映射，
   * 不需要执行复杂的回滚逻辑，也不会误删调用前已经存在的映射。
   */
  for (uint64 check = a;; check += PGSIZE) {
    // 查找该虚拟地址对应的叶子页表项 (PTE)
    pte_t *p = walk(pt, check, 0); // 0 表示只查找，不分配中间页表页

    // 如果 PTE 存在且有效 (PTE_V)，并且具有 R/W/X 权限（说明它是一个叶子映射）
    // 则说明该地址已经被映射过了，直接报错
    if (p && (*p & PTE_V) && (PTE_FLAGS(*p) & (PTE_R | PTE_W | PTE_X)))
      return -1;

    if (check == last) break; // 检查完毕
  }

  // 4. 实际映射阶段（逐页建立映射）
  for (;;) {
    // 计算当前页对应的物理地址：
    // pa + (a - PGROUNDDOWN(va)) 保证物理地址的页内偏移与虚拟地址的页内偏移保持一致。
    // map_one 负责在页表中创建/修改 PTE，指向该物理页。
    if (map_one(pt, a, pa + (a - PGROUNDDOWN(va)), perm) < 0) {
      /*
       * 5. 失败回滚逻辑
       * 如果 map_one 失败（例如内存耗尽，无法分配中间页表页），
       * 需要撤销本次调用已经建立的所有映射。
       * 注意：叶子物理页（pa）仍归调用者所有，这里绝不释放物理页本身，
       * 只负责清理 PTE 项和因映射而动态分配的空的中间页表页。
       */

      // 回滚 [PGROUNDDOWN(va), a) 范围内已经成功建立的映射
      for (uint64 rollback = PGROUNDDOWN(va); rollback < a; rollback += PGSIZE) {
        pte_t *p = walk(pt, rollback, 0);
        if (p) *p = 0; // 清除叶子 PTE，解除映射

        // 清理因为刚才的映射而分配的、现在已变空的中间级页表页
        // 这里的 2 代表清理该虚拟地址路径上的层级（具体取决于你的页表级数实现）
        prune_path(pt, rollback, 2);
      }

      // 对于当前失败的页 a，虽然映射没成功，但 map_one 可能已经分配了中间页表页
      // 所以也需要清理它的中间路径
      prune_path(pt, a, 2);
      return -1;
    }

    // 如果已经处理到了最后一页，映射完成，退出循环
    if (a == last) break;
    a += PGSIZE; // 继续映射下一页
  }

  return 0;
}

/* LAB3：对外提供的映射接口，统一转到带回滚保证的 mappages。 */
int vm_map(pagetable_t pt, uint64 va, uint64 size, uint64 pa, uint64 perm) {
  int r = mappages(pt, va, size, pa, perm);
  if (r == 0)
    sfence_vma();
  return r;
}

/*
 * LAB3：解除一段叶子映射。do_free 为真时同时释放叶子物理页；
 * trampoline/trapframe 等共享页只解除当前页表中的映射，不释放物理页。
 */
int vm_unmap(pagetable_t pt, uint64 va, uint64 npages, int do_free) {
  int changed = 0;
  for (uint64 i = 0; i < npages; i++) {
    pte_t *p = walk(pt, va + i * PGSIZE, 0);
    if (!p || !(*p & PTE_V) || !(PTE_FLAGS(*p) & (PTE_R|PTE_W|PTE_X))) continue;
    uint64 pa = PTE2PA(*p); *p = 0; if (do_free) kfree((void *)pa);
    prune_path(pt, va + i * PGSIZE, 2);
    changed = 1;
  }
  if (changed)
    sfence_vma();
  return 0;
}

/*
 * LAB3：构造内核页表。
 * RAM 使用 2 MiB 叶子映射；UART、PLIC、trampoline 和 trapframe 使用
 * 4 KiB 映射。内核页表必须覆盖内核运行代码和所有内核直接访问的 MMIO。
 */
static int map_kernel(void) {
  /*
   * 内核 RAM 使用 2 MiB L1 叶子映射，减少内核页表页数量；设备和高地址
   * 共享页则通过 vm_map 使用普通 4 KiB 叶子映射。
   */
  for (uint64 pa = KERNBASE; pa < PHYSTOP; pa += KERNEL_MAP_2M) {//KERNBASE=0x80000000L
    uint64 va = pa;//直接映射：虚拟地址 VA = 物理地址 PA
    uint64 l2 = PX(2, va), l1 = PX(1, va);//取 VPN[2]，作为 L2 索引；取 VPN[1]，作为 L1 索引
    if (!(kernel_pt_store[l2] & PTE_V)) {//如果L2项还没有建立(kernel_pt_store[l2] 是根页表（L2）的 PTE，指向下一级 L1 页表。)
      pagetable_t p = kalloc();
      if (!p)
        return -1;
      kernel_pt_store[l2] = PA2PTE(p) | PTE_V;//PA2PTE(p)：把 L1 页表物理地址转换成 PTE 中的 PPN；
    }
    pagetable_t l1pt = (pagetable_t)PTE2PA(kernel_pt_store[l2]);
    l1pt[l1] = PA2PTE(pa) | PTE_R | PTE_W | PTE_X | PTE_V | PTE_A | PTE_D;//直接在 L1 写叶子 PTE
  }
  if (vm_map(kernel_pt_store, UART0, PGSIZE, UART0, PTE_R|PTE_W) < 0)
    return -1;
  // Lab 6 VirtIO 队列通知、状态和中断确认均通过该 MMIO 页访问。
  if (vm_map(kernel_pt_store, VIRTIO0, PGSIZE, VIRTIO0, PTE_R|PTE_W) < 0)
    return -1;
  // SiFive test 设备供 crash_at 写入复位魔数，模拟断电后从 fs.img 重启。
  if (vm_map(kernel_pt_store, 0x100000UL, PGSIZE, 0x100000UL,
             PTE_R|PTE_W) < 0)
    return -1;
  for (uint64 pa = PLIC; pa < PLIC + 0x204000; pa += PGSIZE)
    if (vm_map(kernel_pt_store, pa, PGSIZE, pa, PTE_R|PTE_W) < 0)
      return -1;
  extern char trampoline[];
  if (vm_map(kernel_pt_store, TRAMPOLINE, PGSIZE,
            PGROUNDDOWN((uint64)trampoline), PTE_R|PTE_X) < 0)
    return -1;
  if (vm_map(kernel_pt_store, TRAPFRAME, PGSIZE,
            PGROUNDDOWN((uint64)&stage1_tf), PTE_R|PTE_W) < 0)
    return -1;
  return 0;
}

/* LAB3：返回当前内核页表根，供 satp 和用户 trap 返回路径使用。 */
pagetable_t kernel_pagetable(void) { return kernel_pt_store; }
pagetable_t user_pagetable(void) { return active_user_pt; }
void vm_set_user_pagetable(pagetable_t pt) { active_user_pt = pt; }

/*
 * LAB3：新建用户页表根，并预先映射两个公共高地址页面：
 * TRAMPOLINE 供用户 trap 入口/返回使用，TRAPFRAME 供 trampoline 保存现场。
 * 用户代码、数据和栈由 exec/install 或 sbrk 后续加入。
 */
pagetable_t vm_new_user(struct trapframe *trapframe) {
  /* 用户页表根本身也是一个物理页，先申请根，再建立两个高地址共享页。 */
  pagetable_t pt = kalloc();
  if (!pt) return 0;
  extern char trampoline[];
  if (!trapframe ||
      vm_map(pt, TRAMPOLINE, PGSIZE, PGROUNDDOWN((uint64)trampoline), PTE_R|PTE_X) < 0 ||
      vm_map(pt, TRAPFRAME, PGSIZE, PGROUNDDOWN((uint64)trapframe), PTE_R|PTE_W) < 0) {
    /* vm_free_user also releases intermediate tables allocated by vm_map. */
    vm_free_user(pt, 0);
    return 0;
  }
  return pt;
}

/* LAB3：销毁用户页表、用户叶子页以及所有空的中间页表。 */
void vm_free_user(pagetable_t pt, uint64 sz) {
  if (!pt) return;
  /* 先释放低地址用户页，再释放固定栈页，最后解除两个共享高地址页。 */
  vm_unmap(pt, 0, PGROUNDUP(sz)/PGSIZE, 1);
  vm_unmap(pt, 0x40000, 1, 1);
  vm_unmap(pt, TRAMPOLINE, 1, 0); vm_unmap(pt, TRAPFRAME, 1, 0);
  kfree(pt);
}

// 让 dst 与 src 在虚拟地址 va 处共享同一个物理页（写时复制的基础操作）。
// 具体做三件事：
//   1. 若 src 该页原本可写，把它降级成"只读 + COW"，并标记 *parent_changed=1；
//   2. 在 dst 的页表里建立指向同一物理页的映射，继承相同的权限；
//   3. 对该物理页的引用计数 +1（现在两个页表都引用它了）。
// 返回值：0 表示成功（含"该页不存在、跳过"的情况），-1 表示建立映射失败。
static int
share_user_page(pagetable_t dst, pagetable_t src, uint64 va,
                int *parent_changed)
{
  /* guard page 或尚未分配的稀疏页没有有效 PTE，fork 时直接跳过。 */
  // walk(..., 0) 表示只查找、不创建页表项。
  // 若 sp 为空（页表层级都没建）或 PTE 无效（PTE_V 未置位），说明该页
  // 本来就没有映射，无需共享，直接返回 0（不算失败）。
  pte_t *sp = walk(src, va, 0);
  if (!sp || !(*sp & PTE_V))
    return 0;

  // 从 src 的 PTE 里取出物理地址和权限标志（PTE_FLAGS 去掉 PPN 只留低位的权限位）。
  uint64 pa = PTE2PA(*sp);
  uint64 flags = PTE_FLAGS(*sp);
  /*
   * 只有原本可写的页才标记 COW。代码/只读数据页保持真正只读，后续
   * 对它们写入时 cow_alloc 会拒绝，而不是错误地把代码页变成可写页。
   */
  // 若该页原本可写：去掉 W（可写）位、加上 COW 位，写回父进程的 PTE。
  // 这一步改动的是父进程的页表，所以置 *parent_changed=1，
  // 调用方（vm_copy）据此决定最后是否需要 sfence_vma 刷新 TLB。
  // 只读页不做改动：共享后仍是只读，任何写入都应作为非法访问被拒绝，
  // 而不能误触发 COW 把只读页复制成可写页。
  if (flags & PTE_W) {
    flags = (flags & ~PTE_W) | PTE_COW;
    *sp = PA2PTE(pa) | flags;
    *parent_changed = 1;
  }

  /*
   * 先建立子映射，成功后再增加引用。这样映射失败时无需撤销本页计数；
   * 已成功的更早映射由 vm_free_user -> kfree 统一回滚。
   */
  // mappages 的最后一个参数传 flags & ~PTE_V：即"权限位原样继承，
  // 但 V 位交给 mappages 自己置位"（避免传参语义与内部实现冲突）。
  // 顺序很关键：先 mappages 成功，再 kref_inc。
  //   若先加引用而 mappages 失败，这一页的计数就多了一个无处释放的引用；
  //   先映射成功后加引用，则失败时本页无需任何回滚动作，
  //   而此前已成功共享的那些页，其引用计数会由 vm_copy 的 bad 路径
  //   里 vm_free_user -> kfree 逐一递减、统一回滚。
  if (mappages(dst, va, PGSIZE, pa, flags & ~PTE_V) < 0)
    return -1;
  kref_inc(pa);   // 该物理页多了一个引用者（dst），引用计数 +1
  return 0;
}

/*
 * LAB5：fork 复制页表映射而不复制物理页。低地址程序/堆和固定用户栈
 * 都需要共享；TRAMPOLINE/TRAPFRAME 已由 vm_new_user 单独建立，不在此复制。
 */
// 写时复制（COW）版的地址空间复制：
// 不真正复制物理页，而是让子进程 dst 与父进程 src 共享每一页的用户内存，
// 并把双方的 PTE 都标记为 COW（只读），等任一方写入时再触发缺页、真正复制。
// 返回 0 表示成功，-1 表示失败（失败时回滚 dst 已建立的映射）。
int
vm_copy(pagetable_t dst, pagetable_t src, uint64 sz)
{
  // 标记父进程（src）的 PTE 是否被修改过：
  // 只要有一页从可写（W）改成了 COW（只读），最后就必须刷新 TLB。
  int parent_changed = 0;

  // 逐页遍历 src 的用户地址空间 [0, 向上对齐到 sz)
  // 对每一页调用 share_user_page：让 dst 与 src 指向同一物理页，
  // 并把两侧 PTE 都设为 COW（只读）。
  for (uint64 va = 0; va < PGROUNDUP(sz); va += PGSIZE) {
    if (share_user_page(dst, src, va, &parent_changed) < 0)
      goto bad;   // 任意一页共享失败，跳转到错误处理
  }

  // 额外共享 0x40000（256KB）处的一页：
  // 该地址有特殊用途，不在普通 sz 范围内，需单独处理。
  if (share_user_page(dst, src, 0x40000UL, &parent_changed) < 0)
    goto bad;

  /* 父 PTE 已从 W 改为 COW，只改内存中的 PTE 不足以淘汰旧的可写 TLB。 */
  // 如果父进程的 PTE 被改动过，必须刷新 TLB；
  // 否则 CPU 可能仍使用旧的“可写”TLB 表项直接写共享页，
  // 从而绕过写时复制机制，破坏父子进程的内存隔离。
  if (parent_changed)
    sfence_vma();
  return 0;   // 成功

bad:
  // 出错回滚：释放 dst 中已经建立的所有用户页映射
  vm_free_user(dst, sz);
  // 父进程的 PTE 此时可能已被改成 COW，同样要刷新 TLB 让改动生效，
  // 否则 TLB 中的旧可写项会与页表不一致。
  if (parent_changed)
    sfence_vma();
  return -1;  // 失败
}

/*
 * LAB5：分离一个 COW 页。cow_lock 保护从检查旧页引用数到递减旧页
 * 引用数的完整事务，避免双核同时把 refcnt==2 的页面复制两次。
 */
int
cow_alloc(pagetable_t pt, uint64 va)
{
  // 1. 地址合法性检查：如果虚拟地址超出最大允许范围，直接拒绝
  if (va >= MAXVA)
    return -1;

  // 缺页异常可能发生在页内的任意偏移处，但页表是按页管理的，
  // 所以需要将地址向下对齐到页首（PGROUNDDOWN），以便查找对应的 PTE。
  va = PGROUNDDOWN(va);

  // 用于个性化预算告警的临时变量（下文用到）
  int warn_budget = 0;
  int warn_pid = 0;
  uint64 warn_copies = 0;

  // 2. 获取 COW 全局锁
  // 【关键并发控制】：如果不加锁，父进程和子进程同时在双核上写同一个共享页，
  // 两个 CPU 同时查到 refs==2，就会各自分配一块新页并复制，导致内存浪费。
  acquire(&cow_lock);

  /* 缺页地址可能位于页内，实际处理对应的页首 PTE。 */
  pte_t *pte = walk(pt, va, 0); // 0 表示只查找不分配中间页表

  // 3. 基础合法性校验：PTE 必须存在、有效（PTE_V）且是用户页（PTE_U）
  if (!pte || !(*pte & PTE_V) || !(*pte & PTE_U)) {
    release(&cow_lock);
    return -1;
  }

  /* 其他 CPU/内核路径可能已完成分离；可写页无需再次处理。 */
  // 4. 如果发现 PTE_W 已经被置位，说明已经被别的线程/CPU处理过了
  // （比如在我们等锁的间隙），直接返回 0（重试原指令即可）。
  if (*pte & PTE_W) {
    release(&cow_lock);
    return 0;
  }

  /* 只读代码页、guard page 等没有 COW 标记，必须作为非法写拒绝。 */
  // 5. 严格的 COW 校验：没有 PTE_COW 标志的页，说明它是真正的只读页
  // （如代码段）或者非法地址，不能分配新页，直接返回 -1（上层会杀死进程）。
  if (!(*pte & PTE_COW)) {
    release(&cow_lock);
    return -1;
  }

  // 6. 提取旧物理页地址和权限标志
  uint64 old_pa = PTE2PA(*pte);
  uint64 flags = PTE_FLAGS(*pte);

  // 获取该旧物理页当前的引用计数（也就是有几个页表指向它）
  uint16 refs = kref_get(old_pa);
  if (refs < 1) { // 异常情况：引用计数为0说明页已经被释放，直接报错
    release(&cow_lock);
    return -1;
  }

  /*
   * 其他共享者已经退出时只剩当前映射，直接把 COW 改回 W 即可。
   * 这里没有新物理页和数据复制，因此不能增加 pmc(0)/cow_copies。
   */
  // 7. 如果引用计数 refs == 1，说明只有当前进程在用这个页面
  // 没必要再分配新内存拷贝了，直接“就地”修改 PTE 权限即可。
  if (refs == 1) {
    // 清除 PTE_COW 标志，加上 PTE_W（可写）标志
    *pte = PA2PTE(old_pa) | ((flags & ~PTE_COW) | PTE_W);
    sfence_vma(); // 刷新 TLB，让 CPU 知道这个页现在可以写了
    release(&cow_lock);
    return 0;
  }

  /* refs > 1：当前进程必须取得私有副本，不能直接写共享物理页。 */
  // 8. 真正的复制阶段（引用计数 > 1 时）
  uint8 *new_page = kalloc(); // 分配一个新的物理页
  if (!new_page) { // 内存耗尽
    release(&cow_lock);
    return -1;
  }

  // 9. 将旧页的数据逐字节复制到新页
  uint8 *old_page = (uint8 *)old_pa;
  for (uint64 i = 0; i < PGSIZE; i++)
    new_page[i] = old_page[i];

  /* 新页由 kalloc 建立 refcnt=1；当前 PTE 改指向它并恢复写权限。 */
  // 10. 更新页表项：让 PTE 指向新分配的页，去掉 COW 标记，加上可写标记
  *pte = PA2PTE(new_page) | ((flags & ~PTE_COW) | PTE_W);

  // 更新全局的 COW 复制计数器（供实验打分脚本 pmc(0) 检查使用）
  acquire(&kmem.lock);
  kmem.cow_copies++;
  release(&kmem.lock);

  /* 全局计数供 pmc(0)，进程计数只用于个性化预算与一次性告警。 */
  // 11. 个性化实验要求：统计每个进程的 COW 复制次数，超过预算时告警
  struct proc *p = myproc();
  if (p) {
    p->cow_copies++;
    if (!p->cow_budget_warned && p->cow_copies == LAB5_COW_BUDGET) {
      p->cow_budget_warned = 1; // 确保只警告一次
      warn_budget = 1;
      warn_pid = p->pid;
      warn_copies = p->cow_copies;
    }
  }

  /* 当前 PTE 已脱离旧页，因此现在释放旧页的一条引用。 */
  // 12. 关键收尾：当前进程已经成功脱钩了，调用 kfree 把旧页的引用计数减 1。
  // 如果旧页引用数降为 0（比如父子进程都写过了），kfree 会顺便把旧物理页真正还给系统。
  kfree((void *)old_pa);

  // 13. 刷新 TLB，让当前进程的 CPU 丢弃旧的映射缓存，重新加载新的 PTE
  sfence_vma();
  release(&cow_lock);

  // 14. 如果触发了预算告警，打印信息
  if (warn_budget)
    printf("[cow] pid=%d reached LAB5_COW_BUDGET=%d at copies=%ld; continuing\n",
           warn_pid, LAB5_COW_BUDGET, (long)warn_copies);
  return 0;
}

/*
 * 检查用户页表 pt 中，从虚拟地址 va 开始、长度为 len 的区间，
 * 是否完全具备 want_perm 所要求的权限（例如 PTE_W 或 PTE_R）。
 *
 * 之所以要检查整个区间，是因为像 copyout 这样的内核函数经常跨越多个页面。
 * 如果只检查首地址，用户可能利用跨页操作绕过权限检查。
 */
int
uvm_check_range(pagetable_t pt, uint64 va, uint64 len, uint64 want_perm)
{
  // 长度为 0 没有任何访问操作，视为合法
  if (len == 0)
    return 0;

  // 检查地址合法性：
  // 1. 起始地址超出最大虚拟地址空间 (MAXVA)
  // 2. 长度加法发生无符号整数溢出 (越加越小)
  // 3. 结束地址超出最大虚拟地址空间
  if (va >= MAXVA || va + len < va || va + len > MAXVA)
    return -1;

  /* 按页检查整个用户区间，不能只验证首地址，否则跨页 copyout 会越权。 */
  // 计算起始页首地址
  uint64 page = PGROUNDDOWN(va);
  // 计算结束页首地址。注意这里用的是 va + len - 1，
  // 防止当 va+len 恰好是页对齐（如 0x2000）时，多算了一页。
  uint64 last = PGROUNDDOWN(va + len - 1);

  // 逐页遍历检查
  for (;;) {
    // 查找当前页的 PTE，传入 0 表示只查找、不分配新页表
    pte_t *pte = walk(pt, page, 0);

    // 基础校验：
    // 1. pte 为空（页表不存在）
    // 2. PTE_V 未置位（页无效/未映射）
    // 3. PTE_U 未置位（不是用户页，可能是内核页，用户态无权访问）
    // 满足以上任意一条，直接判定为非法访问
    if (!pte || !(*pte & PTE_V) || !(*pte & PTE_U))
      return -1;

    /* 内核代用户写 read/wait 缓冲区时，也必须遵守与用户 store 相同的 COW。 */
    // 【核心逻辑】：如果内核期望的是写权限（want_perm 包含 PTE_W），
    // 但发现当前页是只读的（没有 PTE_W）。
    if ((want_perm & PTE_W) && !(*pte & PTE_W)) {

      // 检查这个只读页是不是 COW 页（PTE_COW）。
      // 如果不是 COW 页，说明它是真正的只读页（如代码段），内核也不能写，报错。
      // 如果是 COW 页，立刻调用 cow_alloc 进行物理页的复制和权限分离。
      if (!(*pte & PTE_COW) || cow_alloc(pt, page) < 0)
        return -1;

      // 【关键点】：cow_alloc 内部修改了页表项，让 PTE 指向了新的物理页。
      // 因此，必须重新调用 walk 获取最新的 PTE 指针，否则后面的权限检查会读到旧数据。
      pte = walk(pt, page, 0);
    }

    // 最终权限确认：
    // 使用按位与操作，确保 pte 中确实包含了所有要求的权限位。
    // 例如 want_perm 要求 (PTE_R | PTE_W)，则这两者都必须为 1。
    if (!pte || ((*pte & want_perm) != want_perm))
      return -1;

    // 如果检查到了最后一页，结束循环
    if (page == last)
      break;

    // 移动到下一页继续检查
    page += PGSIZE;
  }

  // 所有区间全部检查通过
  return 0;
}

/*
 * LAB3：把用户虚拟地址转换成可访问的物理地址，并检查 PTE_U 及读写权限。
 * copyin/copyout 只能通过这个函数访问用户指针，不能直接解引用用户 VA。
 */
uint64 walkaddr(pagetable_t pt, uint64 va, int write) {
  pte_t *p = walk(pt, va, 0);
  if (!p || !(*p & PTE_V) || !(*p & PTE_U) ||
      (!write && !(*p & PTE_R)) || (write && !(*p & PTE_W)))
    return 0;
  /* PTE2PA 得到页首物理地址，再加上用户 VA 的页内偏移。 */
  return PTE2PA(*p) + (va & (PGSIZE-1));
}

/* LAB3：按页边界把用户地址空间数据复制到内核缓冲区。 */
int copyin(void *dst, uint64 srcva, uint64 len) {
  /* 每次只处理当前页剩余部分，跨页后重新检查下一页的 PTE 权限。 */
  uint8 *d=dst; while (len) { uint64 pa=walkaddr(active_user_pt,srcva,0); if(!pa)return -1; uint64 n=PGSIZE-(srcva&(PGSIZE-1)); if(n>len)n=len; for(uint64 i=0;i<n;i++)d[i]=((uint8*)pa)[i]; d+=n;srcva+=n;len-=n; } return 0;
}
/*
 * LAB3/LAB5：按页边界把内核数据复制到指定用户地址空间。
 * 指定 pt 的版本供 exec 构造尚未安装的新地址空间；普通 copyout 则使用
 * 当前进程页表。两者写入前都通过 uvm_check_range 处理 COW。
 */
int copyout_pt(pagetable_t pt, uint64 dstva, const void *src, uint64 len) {
  /* 内核写入用户页前也必须触发 COW，避免 read/wait 等调用误报只读。 */
  // 【关键步骤 1】：权限与COW预检。
  // 比如在 exec 压栈、或者 read 系统调用把数据拷贝给用户时，
  // 目标地址对应的用户页可能是个 COW 页（PTE_W=0）。
  // uvm_check_range 内部如果发现是 COW 页，会调用 cow_alloc 提前完成物理页复制，
  // 并把 PTE 权限恢复为可写。只有确保这一段虚拟地址 [dstva, dstva+len)
  // 全部可写，才继续往下走，否则直接返回 -1。
  if (uvm_check_range(pt, dstva, len, PTE_W) < 0)
    return -1;

  const uint8 *s = src; // 指向内核源数据的指针

  // 循环按页拷贝，因为物理内存是离散的，虚拟地址连续不代表物理地址连续
  while (len) {
    // 【关键步骤 2】：地址翻译。
    // 将用户虚拟地址 dstva 翻译为对应的物理地址 pa。
    // 第三个参数传 1 通常表示允许分配/或带有某种权限标志（具体取决于该内核实现，
    // 但在此处意味着确保底层的物理页是存在的并且可访问的）。
    uint64 pa = walkaddr(pt, dstva, 1);
    if (!pa)
      return -1; // 翻译失败（比如该地址未映射），直接报错

    // 【关键步骤 3】：计算当前页还能写多少字节。
    // (dstva & (PGSIZE - 1)) 计算的是虚拟地址在页内的偏移量。
    // PGSIZE 减去偏移量，就是当前这一页剩下的可写空间 n。
    // 如果剩下的空间超过了 len，说明剩下的数据在本页内就能拷完，只拷贝 len 即可。
    uint64 n = PGSIZE - (dstva & (PGSIZE - 1));
    if (n > len)
      n = len;

    // 【关键步骤 4】：逐字节把数据从内核源缓冲区 s 拷贝到用户物理页 pa 中。
    // 因为在前面已经做了 uvm_check_range，所以此时这里的物理内存是真正私有且可写的。
    for (uint64 i = 0; i < n; i++)
      ((uint8 *)pa)[i] = s[i];

    // 指针后移，准备拷贝下一页的数据
    s += n;
    dstva += n;
    len -= n;
  }
  return 0; // 全部数据拷贝成功
}
/* 向当前进程地址空间复制的兼容入口。 */
int copyout(uint64 dstva, const void *src, uint64 len) {
  return copyout_pt(active_user_pt, dstva, src, len);
}
/* LAB3：安全复制用户字符串，遇到 NUL 成功，越界或超长则失败。 */
int copyinstr(char *dst, uint64 srcva, uint64 max) {
  /* 逐字节复制可以正确处理字符串跨页，并在遇到非法页时立即失败。 */
  for(uint64 i=0;i<max;i++){if(copyin(&dst[i],srcva+i,1)<0)return -1;if(dst[i]=='\0')return 0;}return -1;
}

/* LAB3：递归打印页表层级、叶子 VA/PA 和 R/W/X/U 权限。 */
static void dump_level(pagetable_t pt, int level, uint64 base) {
  /* 非叶子项递归展开，叶子项输出其覆盖区间起始 VA 和目标 PA。 */
  for (int i=0;i<512;i++) if (pt[i]&PTE_V) { uint64 va=base+((uint64)i<<PXSHIFT(level)),pa=PTE2PA(pt[i]); uint64 f=PTE_FLAGS(pt[i]); if(f&(PTE_R|PTE_W|PTE_X)){printf("LEAF va=0x%lx pa=0x%lx perm=%c%c%c%c\n",va,pa,(f&PTE_R)?'r':'-',(f&PTE_W)?'w':'-',(f&PTE_X)?'x':'-',(f&PTE_U)?'u':'-');} else {printf("L%d va=0x%lx pa=0x%lx perm=----\n",level,va,pa);dump_level((pagetable_t)pa,level-1,va);} }
}
/* LAB3：按实验规定的格式输出完整页表，用于验收映射和权限。 */
void dump_pagetable(pagetable_t pt){printf("DUMP-PAGETABLE begin\n");dump_level(pt,2,0);printf("DUMP-PAGETABLE end\n");}

/*
 * LAB3：开启分页的总入口。先准备分配器和内核页表，再写 satp；
 * satp 改变后立即 sfence.vma，避免 CPU 继续使用旧的 TLB 翻译。
 */
void vm_init(void) {
  /* 开启分页前，所有内核仍通过物理地址直接访问这些初始化结构。 */
  //清零
  zero_page(kernel_pt_store); kinit();
  if (map_kernel() < 0)
    for (;;) asm volatile("wfi");
    //写入satp，CPU 开始使用 kernel_pt_store 作为根页表。
  w_satp(MAKE_SATP(kernel_pt_store)); sfence_vma();
}
