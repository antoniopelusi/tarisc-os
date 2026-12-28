// The kernel: runs in supervisor mode. Sections:
//   1. firmware (console and shutdown)
//   2. memory and paging
//   3. disk (VirtIO)
//   4. file system
//   5. processes and scheduler
//   6. traps and system calls
//   7. boot
#include "os.h"

#define PANIC(fmt, ...)                                                        \
    do {                                                                       \
        printf("PANIC: %s:%d: " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__);  \
        for (;;) {}                                                            \
    } while (0)

// CSRs are the CPU control registers.
#define READ_CSR(reg)                                                          \
    ({                                                                         \
        uint32_t value;                                                        \
        __asm__ __volatile__("csrr %0, " #reg : "=r"(value));                  \
        value;                                                                 \
    })
#define WRITE_CSR(reg, value)                                                  \
    __asm__ __volatile__("csrw " #reg ", %0" : : "r"(value))

// Symbols defined in kernel.ld and shell.bin.o.
extern char __kernel_base[], __bss[], __bss_end[];
extern char __free_ram[], __free_ram_end[];
extern char _binary_shell_bin_start[], _binary_shell_bin_size[];

// ---------------------------------------------------------------------------
// 1. Firmware: OpenSBI runs below the kernel and is called with ecall
// ---------------------------------------------------------------------------

#define SBI_PUTCHAR 1
#define SBI_GETCHAR 2
#define SBI_SHUTDOWN 8

static long sbi_call(long arg, long function) {
    register long a0 __asm__("a0") = arg;
    register long a7 __asm__("a7") = function;
    __asm__ __volatile__("ecall" : "+r"(a0) : "r"(a7) : "a1", "memory");
    return a0;
}

void putchar(char ch) {
    sbi_call(ch, SBI_PUTCHAR);
}

static void shutdown(void) {
    printf("shutting down...\n");
    for (int i = 0; i < LINE_WIDTH; i++)
        putchar('=');
    putchar('\n');
    sbi_call(0, SBI_SHUTDOWN);
}

// ---------------------------------------------------------------------------
// 2. Memory and paging (Sv32: two levels of page tables)
// ---------------------------------------------------------------------------

#define PAGE_SIZE 4096
#define PAGE_V (1 << 0)     // valid
#define PAGE_R (1 << 1)     // readable
#define PAGE_W (1 << 2)     // writable
#define PAGE_X (1 << 3)     // executable
#define PAGE_U (1 << 4)     // accessible in user mode
#define SATP_SV32 (1u << 31)

static uint32_t next_page = (uint32_t)__free_ram;

// Minimal allocator: hands out the next page and never frees it.
static uint32_t alloc_page(void) {
    uint32_t page = next_page;
    if (page >= (uint32_t)__free_ram_end)
        PANIC("out of memory");
    next_page += PAGE_SIZE;
    memset((void *)page, 0, PAGE_SIZE);
    return page;
}

// Maps the virtual address vaddr to the physical address paddr.
// vaddr = 10-bit level 1 index | 10-bit level 0 index | 12-bit offset
static void map_page(uint32_t *table1, uint32_t vaddr, uint32_t paddr, uint32_t flags) {
    uint32_t vpn1 = vaddr >> 22;
    uint32_t vpn0 = (vaddr >> 12) & 0x3ff;
    if (!(table1[vpn1] & PAGE_V))
        table1[vpn1] = (alloc_page() / PAGE_SIZE) << 10 | PAGE_V;

    uint32_t *table0 = (uint32_t *)((table1[vpn1] >> 10) * PAGE_SIZE);
    table0[vpn0] = (paddr / PAGE_SIZE) << 10 | flags | PAGE_V;
}

// ---------------------------------------------------------------------------
// 3. Disk: VirtIO driver ("legacy" interface), one sector at a time
// ---------------------------------------------------------------------------

#define SECTOR_SIZE 512

#define VIRTIO_BASE 0x10001000      // address of the disk registers
#define REG(offset) (*(volatile uint32_t *)(VIRTIO_BASE + (offset)))
#define VIRTIO_MAGIC        REG(0x00)
#define VIRTIO_VERSION      REG(0x04)
#define VIRTIO_DEVICE_ID    REG(0x08)
#define VIRTIO_PAGE_SIZE    REG(0x28)
#define VIRTIO_QUEUE_SEL    REG(0x30)
#define VIRTIO_QUEUE_NUM    REG(0x38)
#define VIRTIO_QUEUE_PFN    REG(0x40)
#define VIRTIO_QUEUE_NOTIFY REG(0x50)
#define VIRTIO_STATUS       REG(0x70)

#define QUEUE_SIZE 16
#define DESC_NEXT 1         // the request continues in the next descriptor
#define DESC_DEVICE_WRITE 2 // the device writes into this buffer
#define BLK_READ 0
#define BLK_WRITE 1

// The "virtqueue" is the memory shared by driver and device. Its layout
// is fixed by the VirtIO standard.
static struct {
    struct {
        uint64_t addr;
        uint32_t len;
        uint16_t flags;
        uint16_t next;
    } desc[QUEUE_SIZE];     // where the buffers are
    struct {
        uint16_t flags;
        uint16_t index;
        uint16_t ring[QUEUE_SIZE];
    } avail;                // requests sent by the driver
    struct {
        uint16_t flags;
        volatile uint16_t index;
        struct { uint32_t id, len; } ring[QUEUE_SIZE];
    } used __attribute__((aligned(PAGE_SIZE)));     // completed requests
} queue __attribute__((aligned(PAGE_SIZE)));

static struct {
    uint32_t type;          // BLK_READ or BLK_WRITE
    uint32_t reserved;
    uint64_t sector;
    uint8_t data[SECTOR_SIZE];
    uint8_t status;         // 0 = success
} request;

static void disk_init(void) {
    if (VIRTIO_MAGIC != 0x74726976 || VIRTIO_VERSION != 1 || VIRTIO_DEVICE_ID != 2)
        PANIC("virtio: disk not found");

    VIRTIO_STATUS = 0;              // reset
    VIRTIO_STATUS = 1;              // ACKNOWLEDGE
    VIRTIO_STATUS = 1 | 2;          // + DRIVER
    VIRTIO_PAGE_SIZE = PAGE_SIZE;
    VIRTIO_QUEUE_SEL = 0;
    VIRTIO_QUEUE_NUM = QUEUE_SIZE;
    VIRTIO_QUEUE_PFN = (uint32_t)&queue / PAGE_SIZE;
    VIRTIO_STATUS = 1 | 2 | 4;      // + DRIVER_OK
}

static void set_desc(int i, void *addr, uint32_t len, uint16_t flags) {
    queue.desc[i].addr = (uint32_t)addr;
    queue.desc[i].len = len;
    queue.desc[i].flags = flags;
    queue.desc[i].next = i + 1;
}

static void disk_access(void *buf, unsigned sector, int type) {
    request.type = type;
    request.sector = sector;
    if (type == BLK_WRITE)
        memcpy(request.data, buf, SECTOR_SIZE);

    // One request = three chained descriptors: header, data, status.
    set_desc(0, &request, 16, DESC_NEXT);
    set_desc(1, request.data, SECTOR_SIZE,
             DESC_NEXT | (type == BLK_READ ? DESC_DEVICE_WRITE : 0));
    set_desc(2, &request.status, 1, DESC_DEVICE_WRITE);

    queue.avail.ring[queue.avail.index % QUEUE_SIZE] = 0;
    queue.avail.index++;
    __sync_synchronize();
    VIRTIO_QUEUE_NOTIFY = 0;

    // Busy wait until the device is done.
    while (queue.used.index != queue.avail.index) {}
    __sync_synchronize();

    if (request.status != 0)
        PANIC("virtio: error on sector %d", sector);
    if (type == BLK_READ)
        memcpy(buf, request.data, SECTOR_SIZE);
}

// ---------------------------------------------------------------------------
// 4. File system: the file table in RAM is identical to the disk content
// ---------------------------------------------------------------------------

struct file {
    char name[FILE_NAME_MAX];   // empty name = free slot
    uint32_t size;
    char data[FILE_DATA_MAX];
} __attribute__((aligned(SECTOR_SIZE)));

static struct file files[FILES_MAX];

// Copies the whole table from or to the disk.
static void fs_sync(int type) {
    for (unsigned i = 0; i < sizeof(files) / SECTOR_SIZE; i++)
        disk_access((char *)files + i * SECTOR_SIZE, i, type);
}

static struct file *fs_lookup(const char *name) {
    for (int i = 0; i < FILES_MAX; i++)
        if (files[i].name[0] && !strcmp(files[i].name, name))
            return &files[i];
    return NULL;
}

static int fs_create(const char *name) {
    if (!name[0] || strlen(name) >= FILE_NAME_MAX)
        return -1;
    if (fs_lookup(name))
        return 0;

    for (int i = 0; i < FILES_MAX; i++) {
        if (!files[i].name[0]) {
            memcpy(files[i].name, name, strlen(name) + 1);
            files[i].size = 0;
            fs_sync(BLK_WRITE);
            return 0;
        }
    }
    return -1;
}

static int fs_delete(const char *name) {
    struct file *file = fs_lookup(name);
    if (!file)
        return -1;
    memset(file, 0, sizeof(*file));
    fs_sync(BLK_WRITE);
    return 0;
}

static int fs_read(const char *name, char *buf, int len) {
    struct file *file = fs_lookup(name);
    if (!file)
        return -1;
    if (len > (int)file->size)
        len = file->size;
    memcpy(buf, file->data, len);
    return len;
}

static int fs_write(const char *name, const char *buf, int len) {
    struct file *file = fs_lookup(name);
    if (!file || len < 0 || len > FILE_DATA_MAX)
        return -1;
    memcpy(file->data, buf, len);
    file->size = len;
    fs_sync(BLK_WRITE);
    return len;
}

// Copies the name of file number i into name and returns its length.
static int fs_list(int i, char *name) {
    if (i < 0 || i >= FILES_MAX)
        return -1;
    memcpy(name, files[i].name, FILE_NAME_MAX);
    return strlen(name);
}

// ---------------------------------------------------------------------------
// 5. Processes and scheduler
// ---------------------------------------------------------------------------

#define PROCS_MAX 8
#define STACK_SIZE 8192
#define USER_BASE 0x1000000     // same as in user.ld
#define SSTATUS_SPIE (1 << 5)
#define SSTATUS_SUM (1 << 18)   // the kernel can access user pages

enum { UNUSED, RUNNABLE, EXITED };

struct process {
    int pid;
    int state;
    uint32_t sp;                // saved stack pointer
    uint32_t *page_table;
    uint8_t stack[STACK_SIZE] __attribute__((aligned(16)));     // kernel stack
};

static struct process procs[PROCS_MAX];
static struct process *current;
static uint32_t scheduler_sp;

// Saves registers on the current stack, switches stack, restores from the new one.
__attribute__((naked))
static void switch_context(uint32_t *prev_sp, uint32_t *next_sp) {
    __asm__ __volatile__(
        "addi sp, sp, -16 * 4\n"
        "sw ra,  0 * 4(sp)\n"  "sw s0,  1 * 4(sp)\n"  "sw s1,  2 * 4(sp)\n"
        "sw s2,  3 * 4(sp)\n"  "sw s3,  4 * 4(sp)\n"  "sw s4,  5 * 4(sp)\n"
        "sw s5,  6 * 4(sp)\n"  "sw s6,  7 * 4(sp)\n"  "sw s7,  8 * 4(sp)\n"
        "sw s8,  9 * 4(sp)\n"  "sw s9, 10 * 4(sp)\n"  "sw s10, 11 * 4(sp)\n"
        "sw s11, 12 * 4(sp)\n"
        "sw sp, (a0)\n"
        "lw sp, (a1)\n"
        "lw ra,  0 * 4(sp)\n"  "lw s0,  1 * 4(sp)\n"  "lw s1,  2 * 4(sp)\n"
        "lw s2,  3 * 4(sp)\n"  "lw s3,  4 * 4(sp)\n"  "lw s4,  5 * 4(sp)\n"
        "lw s5,  6 * 4(sp)\n"  "lw s6,  7 * 4(sp)\n"  "lw s7,  8 * 4(sp)\n"
        "lw s8,  9 * 4(sp)\n"  "lw s9, 10 * 4(sp)\n"  "lw s10, 11 * 4(sp)\n"
        "lw s11, 12 * 4(sp)\n"
        "addi sp, sp, 16 * 4\n"
        "ret\n");
}

// First "return" of a new process: sret jumps to USER_BASE in user mode.
static void user_entry(void) {
    WRITE_CSR(sepc, USER_BASE);
    WRITE_CSR(sstatus, SSTATUS_SPIE | SSTATUS_SUM);
    __asm__ __volatile__("sret");
}

static void create_process(const char *image, size_t size) {
    int i = 0;
    while (i < PROCS_MAX && procs[i].state != UNUSED)
        i++;
    if (i == PROCS_MAX)
        PANIC("no free process slots");
    struct process *proc = &procs[i];

    // Initial stack as switch_context would leave it, with ra = user_entry.
    uint32_t *sp = (uint32_t *)&proc->stack[STACK_SIZE] - 16;
    sp[0] = (uint32_t)user_entry;

    // The kernel is mapped in every process (without PAGE_U), disk included.
    uint32_t *page_table = (uint32_t *)alloc_page();
    for (uint32_t addr = (uint32_t)__kernel_base; addr < (uint32_t)__free_ram_end;
         addr += PAGE_SIZE)
        map_page(page_table, addr, addr, PAGE_R | PAGE_W | PAGE_X);
    map_page(page_table, VIRTIO_BASE, VIRTIO_BASE, PAGE_R | PAGE_W);

    // The user program is copied into its own pages, starting at USER_BASE.
    for (size_t off = 0; off < size; off += PAGE_SIZE) {
        uint32_t page = alloc_page();
        size_t n = size - off < PAGE_SIZE ? size - off : PAGE_SIZE;
        memcpy((void *)page, image + off, n);
        map_page(page_table, USER_BASE + off, page, PAGE_U | PAGE_R | PAGE_W | PAGE_X);
    }

    proc->pid = i + 1;
    proc->state = RUNNABLE;
    proc->sp = (uint32_t)sp;
    proc->page_table = page_table;
}

// Gives up the CPU: back to the scheduler.
static void yield(void) {
    switch_context(&current->sp, &scheduler_sp);
}

// Runs the ready processes in turn, as long as there is at least one.
static void scheduler(void) {
    bool found = true;
    while (found) {
        found = false;
        for (int i = 0; i < PROCS_MAX; i++) {
            if (procs[i].state != RUNNABLE)
                continue;
            found = true;
            current = &procs[i];

            // Activates its page table and its stack for traps.
            __asm__ __volatile__("sfence.vma");
            WRITE_CSR(satp, SATP_SV32 | (uint32_t)current->page_table / PAGE_SIZE);
            __asm__ __volatile__("sfence.vma");
            WRITE_CSR(sscratch, &current->stack[STACK_SIZE]);

            switch_context(&scheduler_sp, &current->sp);
        }
    }
}

// ---------------------------------------------------------------------------
// 6. Traps and system calls
// ---------------------------------------------------------------------------

#define SCAUSE_ECALL 8      // ecall executed in user mode

// User registers, in the order kernel_entry saves them.
struct trap_frame {
    uint32_t ra, gp, tp, t[7], a[8], s[12], sp;
};

// Entry point of every trap: saves the registers, calls C, restores them.
__attribute__((naked, aligned(4)))
static void kernel_entry(void) {
    __asm__ __volatile__(
        "csrrw sp, sscratch, sp\n"      // switch to the kernel stack
        "addi sp, sp, -32 * 4\n"
        "sw ra,   0*4(sp)\n"  "sw gp,   1*4(sp)\n"  "sw tp,   2*4(sp)\n"
        "sw t0,   3*4(sp)\n"  "sw t1,   4*4(sp)\n"  "sw t2,   5*4(sp)\n"
        "sw t3,   6*4(sp)\n"  "sw t4,   7*4(sp)\n"  "sw t5,   8*4(sp)\n"
        "sw t6,   9*4(sp)\n"  "sw a0,  10*4(sp)\n"  "sw a1,  11*4(sp)\n"
        "sw a2,  12*4(sp)\n"  "sw a3,  13*4(sp)\n"  "sw a4,  14*4(sp)\n"
        "sw a5,  15*4(sp)\n"  "sw a6,  16*4(sp)\n"  "sw a7,  17*4(sp)\n"
        "sw s0,  18*4(sp)\n"  "sw s1,  19*4(sp)\n"  "sw s2,  20*4(sp)\n"
        "sw s3,  21*4(sp)\n"  "sw s4,  22*4(sp)\n"  "sw s5,  23*4(sp)\n"
        "sw s6,  24*4(sp)\n"  "sw s7,  25*4(sp)\n"  "sw s8,  26*4(sp)\n"
        "sw s9,  27*4(sp)\n"  "sw s10, 28*4(sp)\n"  "sw s11, 29*4(sp)\n"
        "csrr a0, sscratch\n"           // the user stack pointer
        "sw a0,  30*4(sp)\n"
        "addi a0, sp, 32*4\n"
        "csrw sscratch, a0\n"

        "mv a0, sp\n"                   // argument: the trap_frame
        "call handle_trap\n"

        "lw ra,   0*4(sp)\n"  "lw gp,   1*4(sp)\n"  "lw tp,   2*4(sp)\n"
        "lw t0,   3*4(sp)\n"  "lw t1,   4*4(sp)\n"  "lw t2,   5*4(sp)\n"
        "lw t3,   6*4(sp)\n"  "lw t4,   7*4(sp)\n"  "lw t5,   8*4(sp)\n"
        "lw t6,   9*4(sp)\n"  "lw a0,  10*4(sp)\n"  "lw a1,  11*4(sp)\n"
        "lw a2,  12*4(sp)\n"  "lw a3,  13*4(sp)\n"  "lw a4,  14*4(sp)\n"
        "lw a5,  15*4(sp)\n"  "lw a6,  16*4(sp)\n"  "lw a7,  17*4(sp)\n"
        "lw s0,  18*4(sp)\n"  "lw s1,  19*4(sp)\n"  "lw s2,  20*4(sp)\n"
        "lw s3,  21*4(sp)\n"  "lw s4,  22*4(sp)\n"  "lw s5,  23*4(sp)\n"
        "lw s6,  24*4(sp)\n"  "lw s7,  25*4(sp)\n"  "lw s8,  26*4(sp)\n"
        "lw s9,  27*4(sp)\n"  "lw s10, 28*4(sp)\n"  "lw s11, 29*4(sp)\n"
        "lw sp,  30*4(sp)\n"
        "sret\n");
}

static void print_info(void) {
    int procs_used = 0, files_used = 0, data_used = 0;
    for (int i = 0; i < PROCS_MAX; i++)
        procs_used += procs[i].state != UNUSED;
    for (int i = 0; i < FILES_MAX; i++) {
        files_used += files[i].name[0] != '\0';
        data_used += files[i].size;
    }

    printf(
        "  _______         _           ____   _____ \n"
        " |__   __|       (_)         / __ \\ / ____|\n"
        "    | | __ _ _ __ _ ___  ___| |  | | (___  \n"
        "    | |/ _` | '__| / __|/ __| |  | |\\___ \\ \n"
        "    | | (_| | |  | \\__ \\ (__| |__| |____) |\n"
        "    |_|\\__,_|_|  |_|___/\\___|\\____/|_____/ \n"
        "    ======================== v%s ===== \n\n",
        OS_VERSION);
    printf("kernel (static): %d B\n", (int)(__free_ram - __kernel_base));
    printf("  procs: %d B (used %d/%d, stack %d B each)\n",
           (int)sizeof(procs), procs_used, PROCS_MAX, STACK_SIZE);
    printf("  files: %d B (used %d/%d, data %d/%d B)\n",
           (int)sizeof(files), files_used, FILES_MAX,
           data_used, FILES_MAX * FILE_DATA_MAX);
    printf("ram (alloc): %d/%d pages of %d B\n",
           (int)(next_page - (uint32_t)__free_ram) / PAGE_SIZE,
           (int)(__free_ram_end - __free_ram) / PAGE_SIZE, PAGE_SIZE);
}

// Note: for simplicity the kernel trusts the pointers received from the program.
// A real OS must check that they point into the process memory.
static int handle_syscall(int number, int arg0, int arg1, int arg2) {
    switch (number) {
        case SYS_PUTCHAR:
            putchar(arg0);
            return 0;
        case SYS_GETCHAR:
            for (;;) {
                long ch = sbi_call(0, SBI_GETCHAR);     // -1 if there is nothing
                if (ch >= 0)
                    return ch;
                yield();
            }
        case SYS_EXIT:
            printf("process %d exited\n", current->pid);
            current->state = EXITED;
            yield();
            PANIC("unreachable");
        case SYS_SHUTDOWN:
            shutdown();
            return 0;
        case SYS_READFILE:
            return fs_read((char *)arg0, (char *)arg1, arg2);
        case SYS_WRITEFILE:
            return fs_write((char *)arg0, (char *)arg1, arg2);
        case SYS_TOUCH:
            return fs_create((char *)arg0);
        case SYS_REMOVE:
            return fs_delete((char *)arg0);
        case SYS_LIST:
            return fs_list(arg0, (char *)arg1);
        case SYS_INFO:
            print_info();
            return 0;
        default:
            PANIC("unknown syscall %d", number);
    }
}

__attribute__((used))
static void handle_trap(struct trap_frame *f) {
    uint32_t scause = READ_CSR(scause);
    uint32_t sepc = READ_CSR(sepc);     // the instruction that caused the trap
    if (scause != SCAUSE_ECALL)
        PANIC("unexpected trap scause=%x, stval=%x, sepc=%x",
              scause, READ_CSR(stval), sepc);

    f->a[0] = handle_syscall(f->a[3], f->a[0], f->a[1], f->a[2]);
    WRITE_CSR(sepc, sepc + 4);          // resume after the ecall
}

// ---------------------------------------------------------------------------
// 7. Boot
// ---------------------------------------------------------------------------

__attribute__((used))
static void kernel_main(void) {
    memset(__bss, 0, __bss_end - __bss);
    for (int i = 0; i < LINE_WIDTH; i++)
        putchar('=');
    putchar('\n');

    WRITE_CSR(stvec, kernel_entry);     // where to jump on a trap
    disk_init();
    fs_sync(BLK_READ);
    create_process(_binary_shell_bin_start, (size_t)_binary_shell_bin_size);
    print_info();
    scheduler();

    shutdown();                         // no process left
}

// First code to run (see kernel.ld): OpenSBI jumps here.
__attribute__((section(".text.boot"), naked))
void boot(void) {
    __asm__ __volatile__(
        "la sp, __stack_top\n"
        "j kernel_main\n");
}
