# TariscOS

A minimal operating system for 32-bit RISC-V, written from scratch.
It has virtual memory, user mode, processes, system calls, a disk driver, a file
system and a shell with a line editor.

It runs in QEMU (`virt` machine) and is not meant for real hardware.

## Setup and run

These instructions are for Linux (Fedora).

```sh
sudo dnf -y install make clang llvm lld qemu-system-riscv
make run
```

| Command | Effect |
|---|---|
| `make` | builds `kernel.elf` |
| `make run` | builds, creates the disk if missing, starts QEMU |
| `make clean` | removes build files **and the disk** `disk.img` |

To quit QEMU press `Ctrl-A`, then `X`. The `exit` and `shutdown` commands also
power off the machine.

| Shell command | Effect |
|---|---|
| `ls` | list files |
| `touch <name>` | create an empty file |
| `cat <name>` | print a file |
| `rm <name>` | delete a file |
| `ed <name>` | edit an existing file |
| `clear` | clear the screen |
| `info` | show memory, processes and files |
| `exit` | end the shell process |
| `shutdown` | power off |

## The big picture

A RISC-V CPU runs code at one of three privilege levels. `ecall` is the
instruction a level uses to ask the level below for a service.

```
user mode        shell.c     ── ecall ──▶ kernel       (system call)
supervisor mode  kernel.c    ── ecall ──▶ OpenSBI      (SBI call)
machine mode     OpenSBI     firmware, provided by QEMU
```

| File | Content |
|---|---|
| `os.h` | constants and system call numbers shared by kernel and shell |
| `lib.c` | the few C library functions, linked into both |
| `kernel.c` | the whole kernel, in 7 numbered sections |
| `shell.c` | the whole user program |
| `kernel.ld`, `user.ld` | where kernel and user program are placed in memory |
| `Makefile` | how everything is built |

There is no C library and no operating system underneath, so the code is compiled
*freestanding*: only headers provided by the compiler (`stdint.h`, `stddef.h`,
`stdbool.h`, `stdarg.h`) are used.

Two RISC-V notions appear everywhere:

- **Registers**: `sp` stack pointer, `ra` return address, `a0`-`a7` arguments,
  `s0`-`s11` preserved across function calls, `t0`-`t6` temporaries.
- **CSRs** (control and status registers), accessed with `csrr` and `csrw`,
  wrapped by the `READ_CSR` and `WRITE_CSR` macros.

| CSR | Meaning |
|---|---|
| `stvec` | address the CPU jumps to on a trap |
| `sepc` | PC of the instruction that trapped; `sret` returns there |
| `scause`, `stval` | why the trap happened, and the faulting value |
| `sscratch` | free slot, used to hold the kernel stack pointer |
| `sstatus` | CPU state flags |
| `satp` | enables paging and points to the active page table |

## Build

```
shell.c + lib.c ──▶ shell.elf ──▶ shell.bin ──▶ shell.bin.o
                                                    │
kernel.c + lib.c ───────────────────────────────────┴──▶ kernel.elf
```

1. The shell is compiled and linked at address `0x1000000` (`user.ld`).
2. `llvm-objcopy` strips it to a raw memory image, `shell.bin`. The `.bss` flags
   make the zero-initialized data and the user stack part of the image.
3. The image is wrapped in an object file that exports
   `_binary_shell_bin_start` and `_binary_shell_bin_size`.
4. The kernel is linked together with it, at `0x80200000` (`kernel.ld`).

So the shell is a byte array inside the kernel and no program loader is needed.

A **linker script** decides the address of each section: `.text` (code),
`.rodata` (constants), `.data` (initialized variables) and `.bss` (zeroed
variables). It also defines symbols that the C code reads, such as
`__free_ram`. `KEEP(*(.text.boot))` puts the entry function first.

The disk, `disk.img`, is a separate file of 24 sectors of 512 bytes.

## Boot

QEMU loads OpenSBI and `kernel.elf`. OpenSBI initializes the machine and jumps to
`0x80200000` in supervisor mode, where `boot` lives.

`boot` is `naked` (the compiler adds no prologue, since there is no stack yet):
it sets `sp` and jumps to `kernel_main`, which:

1. zeroes `.bss`;
2. writes the address of `kernel_entry` to `stvec`;
3. initializes the disk (`disk_init`);
4. loads the file table (`fs_sync(BLK_READ)`);
5. creates the shell process (`create_process`);
6. prints the system information;
7. runs the `scheduler`, and powers off when no process is left.

The kernel uses the console and power off through three "legacy" SBI calls:
`sbi_call` puts the argument in `a0`, the function number in `a7` and runs
`ecall`.

## Memory and paging

### Physical layout

`kernel.ld` reserves, from `0x80200000` upwards:

```
| kernel code and data | 128 KiB boot stack | 64 MiB free RAM |
                                            ^ __free_ram
```

`alloc_page` is the whole memory allocator: it returns the next 4 KiB page,
zeroed. Pages are never freed.

### Virtual memory (Sv32)

With paging on, every address used by a program is **virtual** and the CPU
translates it to a **physical** one through a two-level table:

```
virtual address:  | VPN[1] (10 bit) | VPN[0] (10 bit) | offset (12 bit) |

satp ──▶ table1[VPN[1]] ──▶ table0[VPN[0]] ──▶ physical page + offset
```

Each table has 1024 entries of 4 bytes, so it fills exactly one page. An entry
(PTE) holds the physical page number, shifted left by 10, and the flags:

| Flag | Meaning |
|---|---|
| `V` | entry is valid |
| `R`, `W`, `X` | readable, writable, executable |
| `U` | accessible in user mode |

An entry with only `V` set points to the next level table. `map_page` creates the
second level table when needed, then writes the entry.

### Address space of a process

| Virtual address | Mapped to | Flags |
|---|---|---|
| `0x1000000` | private copy of the user program | `R W X U` |
| `0x10001000` | disk registers (same physical address) | `R W` |
| `0x80200000` to end of free RAM | same physical address | `R W X` |

The kernel is mapped in every process because its code must be reachable as soon
as a trap arrives. Without `U`, user code cannot touch it.

## Processes and scheduler

A `struct process` holds:

- `pid`: its number;
- `state`: `UNUSED`, `RUNNABLE` or `EXITED`;
- `page_table`: its address space;
- `stack`: the stack used **by the kernel** while serving this process;
- `sp`: where that stack was when the process was suspended.

The user stack is separate and lives inside the user image (`user.ld`).

### Context switch

`switch_context(&prev, &next)` moves the CPU from one kernel stack to another:

1. push `ra` and `s0`-`s11` (the registers a C function must preserve);
2. store `sp` in `*prev` and load `sp` from `*next`;
3. pop the same registers and `ret`.

The `ret` uses the new `ra`, so execution continues where the *other* side had
called `switch_context`.

### Scheduler

`scheduler` runs on the boot stack and loops over the process table. For each
`RUNNABLE` process it loads its page table into `satp` (`sfence.vma` discards
cached translations), puts the top of its kernel stack in `sscratch` and switches
to it. The process comes back with `yield`. This is **cooperative** scheduling:
there is no timer, so a process keeps the CPU until it waits or exits.

### The first run

A new process has never called `switch_context`, so `create_process` builds a
fake saved context with `ra = user_entry`. The first switch "returns" into
`user_entry`, which sets `sepc` to `0x1000000` and runs `sret`: the CPU drops to
user mode and starts the shell. In `sstatus`, `SPIE` sets the interrupt state
after `sret` and `SUM` lets the kernel read and write user pages.

## Traps and system calls

A **trap** is a forced jump into the kernel, caused by `ecall` or by an error.
The full path of `putchar('a')` in the shell:

1. `syscall` puts the number in `a3` and the arguments in `a0`-`a2`, then runs
   `ecall`;
2. the CPU switches to supervisor mode, saves the PC in `sepc`, the reason in
   `scause`, and jumps to `kernel_entry`;
3. `kernel_entry` swaps `sp` with `sscratch`, moving to the kernel stack, and
   saves 31 registers there: this block is the `struct trap_frame`;
4. `handle_trap` checks that the cause is an `ecall` from user mode and calls
   `handle_syscall`;
5. the result is written to the saved `a0`, and `sepc` is advanced by 4 so the
   `ecall` is not executed again;
6. `kernel_entry` restores the registers and `sret` goes back to user mode.

The field order of `trap_frame` must match the order of the `sw` instructions.
Any other cause, such as an illegal memory access, ends in `PANIC`.

| Syscall | What it does |
|---|---|
| `SYS_PUTCHAR` | writes a character |
| `SYS_GETCHAR` | waits for a key, calling `yield` while there is none |
| `SYS_EXIT` | marks the process `EXITED` and never returns |
| `SYS_SHUTDOWN` | powers off the machine |
| `SYS_TOUCH`, `SYS_REMOVE` | creates or deletes a file |
| `SYS_READFILE`, `SYS_WRITEFILE` | reads or replaces the content of a file |
| `SYS_LIST` | gives the name of the file in slot `i` |
| `SYS_INFO` | prints memory, processes and files |

File operations return `-1` on failure.

To add a system call: add its number in `os.h`, a `case` in `handle_syscall` and
a wrapper in `shell.c`.

## Disk driver

The disk is a **VirtIO block device**, a standard virtual device. Its registers
are memory addresses starting at `0x10001000` (*memory-mapped I/O*): the `REG`
macro accesses them through a `volatile` pointer, so the compiler does not remove
or reorder the accesses.

`disk_init` checks that the device is there, goes through the status handshake
required by the standard and tells the device where the **virtqueue** is. This is
a structure in RAM shared by driver and device:

| Part | Written by | Content |
|---|---|---|
| `desc` | driver | address, length and flags of each buffer |
| `avail` | driver | ring of requests to process |
| `used` | device | ring of completed requests |

`disk_access` reads or writes one sector:

1. fill `request` with the operation and the sector number;
2. chain three descriptors: header (16 bytes), data (512 bytes), status (1 byte);
3. publish the first one in `avail` and write to `QUEUE_NOTIFY`;
4. busy wait until `used.index` catches up with `avail.index`;
5. check the status.

`__sync_synchronize` is a memory barrier: the device must see the request
complete before it is notified.

## File system

The table `files[8]` in RAM is **identical** to the content of the disk:

| Field | Size |
|---|---|
| `name` | 100 bytes, empty means free slot |
| `size` | 4 bytes |
| `data` | 1024 bytes |

Each entry is aligned to 512 bytes, so it takes 3 sectors, 24 in total.
`fs_sync` copies the whole table from or to the disk: it is read once at boot and
written after every change. A zeroed disk is therefore an empty file system.

`fs_lookup` finds a file by name; `fs_create`, `fs_delete`, `fs_read`,
`fs_write` and `fs_list` are the operations behind the system calls. There are no
directories, and a name has at most 99 characters.

If you change these sizes, update the `count` of the `disk.img` rule in the
`Makefile` and run `make clean`.

## User program: shell and editor

`start`, placed first by `user.ld`, sets the stack and calls `main`. The program
cannot touch any device: everything goes through `syscall`, an `ecall` with a
small wrapper function for each operation.

### Shell

`main` repeats forever:

1. `read_line` collects characters until Enter, echoing them and handling
   backspace (a line has at most 127 characters);
2. the line is split into command and argument;
3. `run_command` dispatches it. Commands that need a file name are listed in the
   `file_commands` table, the others are matched one by one.

### Editor

`ed` loads the file into the `text` buffer, changes it in memory and writes it
back on `w`. Appending, editing and deleting are one operation,
`replace(start, end, line)`: it replaces a range of bytes with a line, moving the
rest with `memmove`.

| Command | Effect |
|---|---|
| `p` | print the numbered lines |
| `a N text` | append after line N (0 = at the beginning) |
| `e N text` | replace line N |
| `d N` | delete line N |
| `w` | save |
| `q` | quit, refused if there are unsaved changes |
| `wq` | save and quit |
| `q!` | quit without saving |

## The library

`lib.c` provides `memset`, `memcpy`, `memmove`, `strlen`, `strcmp` and a small
`printf` that understands `%s`, `%d` and `%x`. `printf` calls `putchar`, which is
defined twice: in `kernel.c` it is an SBI call, in `shell.c` a system call.

## Debugging

QEMU writes traps, CPU resets and invalid accesses to `qemu.log`. To find the
source line of the `sepc` reported by a `PANIC`:

```sh
llvm-addr2line -e kernel.elf <sepc>   # use shell.elf for user addresses
```

`kernel.map` and `shell.map` list the address of every symbol.

## Deliberate simplifications

- The kernel trusts the pointers passed by the user program.
- Memory is never freed and process slots are not reused.
- There are no interrupts: scheduling is cooperative and the disk is polled.
- Traps inside the kernel are not supported.
- Any unexpected error stops everything with `PANIC`.
