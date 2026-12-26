#ifndef NEXUS_NATIVE64_H
#define NEXUS_NATIVE64_H
#include "../../kernel/types.h"
#include "../../kernel/fat32.h"
#include "blockdev.h" /* block devices, partitions, root volume (AHCI/NVMe/IDE) */
#include "vfs.h" /* routes the fat32_* file API to the mounted root filesystem (FAT32 or ext4) */
#define NATIVE_STACK_SIZE (8 * 1024 * 1024ULL)

/* ---- Symmetric multiprocessing (smp.c) ----
 * One big kernel lock: a CPU holds it whenever it runs kernel code (except while spinning for it or
 * halted idle), so kernel data needs no finer locking. It belongs to the CPU, not the task: a task
 * that blocks in the kernel may resume on another CPU. User code runs on every CPU. */
#define MAX_CPUS 32                /* keep in sync with entry.asm (GDT TSS slots, SYSCALL stubs) */
#define VEC_LAPIC_TIMER 48         /* application-processor preemption tick */
#define VEC_WAKE 49                /* IPI: leave hlt / re-enter the kernel (signals, exit) */
/* IPI: TLB shootdown (handled without the kernel lock). Highest priority class: a CPU spinning for
 * the kernel lock inside a device handler (LAPIC ISR set, e.g. the IOAPIC-routed tick) must still
 * acknowledge it, or the lock holder waiting in smp_tlb_shootdown deadlocks. */
#define VEC_TLB 0xFC
#define VEC_SPURIOUS 63
struct task;
struct address_space;
struct cpu {
    unsigned index; uint32_t apic_id;
    struct task* task;                  /* running task, NULL in this CPU's scheduler loop */
    uint64_t scheduler_rsp;             /* this CPU's scheduler context */
    uint64_t loaded_fs, loaded_gs;      /* FS/GS base in this CPU's MSRs */
    uint64_t loaded_root;               /* CR3 */
    struct address_space* loaded_space; /* space whose root is loaded (NULL: unknown/raw) */
    uint64_t fallback_top;              /* kernel stack when no task runs */
    uint64_t stack_top, ist_top;        /* application processor: scheduler and IST stacks */
    volatile bool arrived, online, idle, wake_pending;
    volatile bool polling;              /* idle, watching wake_pending: a waker sends no IPI (idle_poll, process.c) */
    uint32_t poll_ns;                   /* how long the next idle period polls before it halts */
    volatile bool resched;              /* local wake or wake IPI: re-check preemption on return */
    volatile int go;
    uint64_t switches;                  /* tasks dispatched on this CPU */
    struct address_space* vm_held;      /* space lock taken with the big lock (NULL: none) */
    int64_t tsc_offset;                 /* added to this CPU's TSC to match the BSP's (0 when synchronized) */
    int64_t tsc_skew;                   /* offset measured at bring-up, before IA32_TSC_ADJUST */
    uint64_t tsc_round_trip;            /* shortest BSP<->AP ping-pong of that measurement (TSC ticks) */
    uint64_t tsc_warps, tsc_warp_max, tsc_warp_steps; /* bring-up warp test against the BSP */
};
extern bool smp_tsc_skewed;             /* some CPU needs tsc_offset: clocks read the TSC with interrupts off */
extern bool smp_rdtscp;                 /* RDTSCP present; TSC_AUX holds the CPU index */
extern bool smp_tsc_unstable;           /* warps remain after correction: clocks are clamped, vDSO clock off */
extern struct cpu cpus[MAX_CPUS];
extern unsigned cpu_count;
extern uint64_t smp_kernel_root;
/* GDT (entry.asm gdt64; per-CPU copies in segments.c) in the Linux x86-64 layout, which Wine's WoW64
 * relies on: 0x08 kernel code32 (AP trampoline, UEFI entry), 0x10 kernel code64, 0x18 kernel data,
 * 0x23 user code32 (compatibility mode), 0x2b user data, 0x33 user code64, 0x50 this CPU's LDT,
 * 0x63/0x6b/0x73 the running thread's TLS slots (set_thread_area), TSS of CPU n at 0x80 + 16 * n. */
#define KERNEL_CS 0x10
#define KERNEL_DS 0x18
#define USER32_CS 0x23
#define USER_DS 0x2B
#define USER_CS 0x33
#define TSS_SELECTOR 0x80
#define GDT_ENTRIES (16 + 2 * MAX_CPUS)
#define USER_MODE(r) (((r)->cs & 3) == 3)  /* trap frame from ring 3 (64-bit or compatibility mode) */
#define IA32_SYSCALL_VECTOR 0x180          /* trap-frame vector of int $0x80 (SYSCALL pushes 128) */
/* Each CPU loads its own TSS selector (TSS_SELECTOR + 16 * index): STR names the CPU without a VM exit. */
static inline struct cpu* cpu_self(void) {
    uint16_t selector; __asm__ volatile("str %0" : "=r"(selector));
    return &cpus[selector >= TSS_SELECTOR ? (unsigned)(selector - TSS_SELECTOR) >> 4 : 0];
}
/* User segment state of a thread (segments.c): TLS descriptors and selectors saved at a switch. */
struct user_segments { uint64_t tls[3]; uint16_t ds, es, fs, gs; };
struct registers;
void segments_cpu_init(unsigned index, uint64_t tss, uint32_t tss_limit);
void segments_switch_out(struct user_segments* s, uint64_t* fs_base, uint64_t* gs_base);
void segments_switch_in(const struct user_segments* s, struct address_space* space, uint64_t fs_base, uint64_t gs_base);
void segments_user_return(struct address_space* space); /* LDT/DS/ES refresh before ring 3 (any CPU, no lock) */
void segments_clone(struct user_segments* child, const struct user_segments* parent, bool new_tls);
void segments_exec(struct user_segments* s);
bool segments_space_clone(struct address_space* source, struct address_space* child);
void segments_space_release(struct address_space* space);
bool segments_fixup(struct registers* r);              /* trap64: kernel faults on user selectors */
struct registers* segments_int80(struct registers* r); /* int $0x80 (IA-32 system calls) */
int64_t segments_arch_prctl(uint64_t code, uint64_t argument);
int64_t segments_modify_ldt(uint64_t function, uint64_t address, uint64_t bytes);
bool segments_user_code(uint16_t selector);            /* sigreturn: valid ring-3 CS */
bool segments_user_stack(uint16_t selector);           /* sigreturn: valid ring-3 SS */
struct user_segments* task_segments(void);             /* process.c: the running thread's state */
void segments_selftest(void);
void smp_init(void);
bool kernel_lock_held(void);
bool task_kernel_thread(void (*entry)(void), const char* name);   /* process.c: starts without the big lock */
void task_kernel_sleep(void* channel, uint64_t deadline);           /* such a thread, not holding it, waits */
void task_kernel_sleep_unless(void* channel, uint64_t deadline, volatile int* pending);   /* not when *pending is set; 0: no deadline */
void kernel_lock_acquire(void);
void kernel_lock_release(void);
bool kernel_lock_contended(void);   /* lock3b: another CPU spins for the big lock */
bool kernel_lock_break(void);       /* lock3b (kernel.c): let it in and take the lock back (long sections), see there */
void smp_send_ipi(unsigned cpu, unsigned vector);
bool smp_wake_idle(void); /* false: no CPU was idle */
void smp_tlb_shootdown(uint64_t root, bool drop);
void smp_tlb_ipi(void);
void smp_wake_ipi(void);
void lapic_eoi(void);
void cpu_local_init(unsigned index, uint64_t kernel_top, uint64_t ist_top);
void fpu_cpu_init(void);
void kernel_trampoline_page(uint64_t address, bool executable);
void space_activate_lazy(void);
void space_drop_loaded(uint64_t root);
void task_context_reload(void);
void task_scheduler_ap(void) __attribute__((noreturn));
/* Scheduler lock: runqueue, task states, wait/futex/timer queues, on_cpu, CPU idle flags.
 * Taken after the big kernel lock (never the reverse); interrupts stay off while held. */
void sched_lock(void);
void sched_unlock(void);
bool sched_lock_held(void);
void space_load_cr3(struct address_space* space); /* this CPU's CR3 only; no kernel globals */
/* Interrupts-off spinlocks (owner = CPU index + 1, 0 = free) that answer TLB shootdowns while spinning. */
void spin_acquire(volatile int* lock);
void spin_release(volatile int* lock);
bool spin_held(volatile int* lock);
void smp_tlb_poll(void); /* acknowledge a pending shootdown aimed at this CPU, if any */
void serial_drain(void);  /* write queued console output (no big lock needed) */
/* The big lock's holder owns its task's address space (page tables and VMAs) as well. */
void space_lock_task(void);
void space_unlock_held(void);
bool space_fault_fast(struct address_space* space, uint64_t address, uint64_t error); /* no big lock */
int user_read32(uint64_t address, uint32_t* out);  /* 0, or -14 if the page is not mapped (no BKL needed) */
struct signal_state;
bool signals_maybe_pending(struct signal_state* state); /* lockless hint; may be a false positive */
struct registers;
struct registers* native_syscall_finish(struct registers* r, uint64_t call);

/* ---- Platform: ACPI, interrupt routing, MSI/MSI-X, MMIO (acpi.c, irq.c) ----
 * Interrupt mode is chosen once at boot (irq_init): when the ACPI MADT reports an IOAPIC the 8259s
 * are masked and ISA lines are routed through the IOAPIC to the BSP, honouring MADT interrupt
 * source overrides (polarity/trigger); otherwise (no MADT/IOAPIC, or kernel option `noioapic`)
 * the legacy PIC stays in charge. EOI always goes through irq_eoi(vector).
 *
 * Vector map: 0x20-0x2F ISA lines (PIC mode: all; IOAPIC mode: ordinary lines), 0x30-0x3F local
 * (VEC_* above), 0x40-0x8F dynamic, 0x90-0x9F ISA lines that may wake a restricted wait (IOAPIC
 * mode: PIT, IDE), 0xA0-0xEF dynamic "wake" vectors, 0xF0-0xFF reserved (VEC_TLB), 0x80 is the
 * syscall pseudo-vector. A device vector stays in service (blocking its priority class and below
 * on that CPU) until trap64 calls irq_eoi after the handlers ran.
 *
 * Handlers run from trap64 on the CPU the interrupt was delivered to, with the big kernel lock
 * held (taken by trap64 if the CPU was in user mode or idle) and interrupts disabled. They must be
 * short: acknowledge the device, record work and wake tasks (task_wake_channel); the heavy lifting
 * belongs at scheduler/syscall boundaries, as for the NIC. Up to IRQ_SHARED_MAX handlers may share
 * a vector (shared INTx lines); each must tolerate being called when its device did not interrupt.
 *
 * MSI/MSI-X: allocate a vector (irq_alloc_vector), register the handler, then point the device at
 * it with pci_enable_msi / pci_enable_msix. Messages are edge-triggered, fixed delivery, physical
 * destination = cpus[cpu].apic_id (use cpu 0, the BSP, unless the device is serviced elsewhere).
 * These helpers also set PCI command bits for memory decoding, bus mastering (MSI writes are
 * upstream memory writes) and INTx-disable. */
#include "../../kernel/pci.h"
struct registers;
typedef void (*irq_handler_t)(unsigned vector, void* context);
#define IRQ_SHARED_MAX 4
#define IRQ_WAKE 1u        /* the vector may interrupt irq_wait_restricted() (disk completion, timer) */
#define IRQ_PCI_INTX 2u    /* irq_attach_isa: PCI INTx routed to an ISA line: level-triggered, PCI polarity */
void irq_init(void);
bool irq_ioapic_mode(void);
int irq_attach_isa(unsigned line, unsigned flags, irq_handler_t handler, void* context); /* -> vector, or -errno */
void irq_mask(unsigned line);           /* ISA line: PIC mask bit or IOAPIC redirection mask */
void irq_unmask(unsigned line);
int irq_alloc_vector(unsigned flags);   /* dynamic vector (IRQ_WAKE: wake class), or -28 */
void irq_free_vector(unsigned vector);  /* drops its handlers too */
int irq_register(unsigned vector, irq_handler_t handler, void* context);
int irq_unregister(unsigned vector, irq_handler_t handler, void* context);
bool irq_device_vector(unsigned vector);/* trap64: does this vector belong to a device/ISA line? */
void irq_dispatch(unsigned vector);     /* trap64: run the registered handlers */
void irq_eoi(unsigned vector);          /* trap64: PIC (ISA vector in PIC mode) or LAPIC EOI */
void irq_wait_restricted(void);         /* BSP: sti;hlt;cli letting only IRQ_WAKE vectors through */
uint8_t pci_find_capability(const pci_device_t* device, uint8_t id); /* config offset, 0 = absent */
uint64_t pci_bar_address(const pci_device_t* device, unsigned bar);   /* memory BAR (32/64-bit), 0 = I/O or unset */
int pci_enable_msi(pci_device_t* device, unsigned vector, unsigned cpu);
int pci_disable_msi(pci_device_t* device);
int pci_msix_count(const pci_device_t* device);                       /* table entries, or -95 */
int pci_enable_msix(pci_device_t* device, unsigned entry, unsigned vector, unsigned cpu);
int pci_disable_msix(pci_device_t* device);
volatile void* pci_ecam_address(unsigned segment, unsigned bus, unsigned device, unsigned function); /* MCFG, NULL if none */
#define MMIO_UNCACHED 0
#define MMIO_WRITE_COMBINED 1
/* Kernel virtual address for device memory: the direct map below 4 GiB; above 4 GiB (64-bit BARs, GOP
 * framebuffers on large-BAR systems) a kernel-only window in PML4 slot 510 shared by every address
 * space. Mappings are permanent; repeated calls for a covered range reuse them. */
volatile void* mmio_map(uint64_t physical, uint64_t size, unsigned cache);
void platform_init(void);               /* after memory_init: IRQ routing, MMIO window */
void platform_selftest(void);           /* MSI (QEMU edu) / MSI-X (virtio-rng) / MMIO-window checks when present */
void acpi_init(void);                   /* parse RSDP/XSDT/MADT/FADT/MCFG/DSDT (no allocation) */
void acpi_poweroff(void);               /* ACPI S5; returns only if it did not take effect */
void acpi_reset(void) __attribute__((noreturn)); /* FADT reset register, 8042 pulse, triple fault */
void platform_shutdown(unsigned code) __attribute__((noreturn)); /* final kernel exit (finish) */
int64_t platform_reboot_call(struct registers* registers);        /* reboot(2) */
/* ACPI interpreter and power management (power.h has the details): PCI INTx through the ACPI _PRT
 * (irq_attach_pci, else the firmware line), GSIs beyond the ISA lines, interrupt state after a power loss. */
int irq_attach_pci(const pci_device_t* device, unsigned flags, irq_handler_t handler, void* context);
int irq_attach_gsi(uint32_t gsi, unsigned flags, bool level, bool active_low, irq_handler_t handler, void* context);
void irq_resume(void);
void irq_resume_messages(void);
bool acpi_aml_init(void);   /* uACPI namespace, SCI, EC, ACPI devices; false: table-only mode */
void hibernate_resume(void);   /* hibernate.c: after block_probe, restore a valid hibernation image (no return) */
void power_init(void);      /* ACPI devices in /sys, power events, suspend/resume registry */
void power_poll(void);      /* boot CPU scheduler loop: ACPI worker, power events, pending sleep */
bool power_orderly_active(void);   /* power.c: an orderly shutdown/reboot is ending user space */
struct input_reader;
int rtc_device_open_check(uint64_t flags);   /* power.c: /dev/rtc0 (device.c) */
void rtc_device_open(struct input_reader* reader);
int64_t rtc_device_read(uint64_t buffer, uint64_t count, bool nonblock, struct input_reader* reader);
int rtc_device_ioctl(uint64_t command, uint64_t argument);
void* rtc_device_source(void);
uint32_t rtc_device_ready(const struct input_reader* reader);
void cpu_idle_enter(void);         /* cpufreq.c: the scheduler's idle wait (HLT, MWAIT or ACPI C-state) */
void cpufreq_tick(void);           /* cpufreq.c: apply this CPU's pending performance request (timer/wake interrupt) */
bool pm_freezing(void);     /* a system sleep transition holds every task */
bool pm_snapshotting(void); /* the hibernation image is being written: defer timeouts and alarms (pm.c) */
void pm_cpu_park(void);     /* application processor scheduler loop: park while pm_freezing() */
uint64_t pm_boottime_offset_ns(void); /* time spent suspended: CLOCK_BOOTTIME - CLOCK_MONOTONIC */
uint64_t native_suspended_ns(void);   /* kernel.c: the same offset, kept with the clocks */
void native_clock_resume(uint64_t monotonic, uint64_t slept_seconds); /* after a system sleep: monotonic continues */
void native_vdso_clock_update(void);  /* republish clock parameters (after APs re-synchronized their TSCs) */
void smp_restart(void);               /* smp.c: start the application processors again after a system sleep */
extern bool smp_restarting;           /* smp.c: set while smp_restart runs */
void pm_cpu_online(unsigned index);   /* ap_main: restore what a system sleep reset (pm.c) */

struct registers {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8, rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector, error, rip, cs, flags, rsp, ss;
};
bool user_range(uint64_t address, uint64_t size);
bool accessible(uint64_t address, uint64_t size, bool write);
bool user_touch(uint64_t address, uint64_t size, bool write);   /* kernel.c: bring user pages in; may sleep, so only where nothing is held */
/* The running task (process.c): inside a system call's handler, that handler inside a user access, the page it found no
 * memory for (blockio.c, kernel.c page_resolve_held). The setters return the previous value. */
bool task_in_call(void); bool task_set_in_call(bool on); bool task_in_user_access(void); bool task_set_user_access(bool on);
uint64_t task_starved(void); void task_set_starved(uint64_t page); bool task_io_free(void);
/* Work on everybody's behalf (the flusher, sync(2), the end of a detached mount) gives a FUSE daemon this long for each
 * answer; one that let it pass is left out until it answers something (fuse.c call, mount_daemon_silent). */
#define DAEMON_PATIENCE 5000000000ULL
uint64_t task_daemon_patience(void); uint64_t task_set_daemon_patience(uint64_t ns);   /* returns the previous one */
/* And for all of them together: past this time (0: none) such work asks nothing more, what is left waits for the flusher. */
uint64_t task_set_daemon_until(uint64_t time); bool task_daemon_over(void);
#include "uaccess.h"   /* SMAP: every user access goes through copy_to_user, copy_from_user, uget32, uput32... */
/* ---- Address layout (memory.c) ----
 * Lower half (PML4 entries 0-255): user space only, 0x10000 .. 0x7FFFFFFFF000 (each space's own tables).
 * Upper half (PML4 entries 256-511), shared by every address space:
 *   DIRECT_MAP_BASE     every physical page: the low 4 GiB (2 MiB pages, device memory included) and all RAM
 *   0xFFFFFF0000000000  MMIO window for device memory above 4 GiB (irq.c mmio_map)
 *   KERNEL_VMA          the kernel image (top 2 GiB), linked at KERNEL_VMA + its physical address
 * The boot identity map exists only until protect_kernel() and while application processors start.
 * page_alloc/arena_alloc/dma32_alloc return kernel virtual (direct-map) addresses; page tables and devices
 * take physical ones (virt_to_phys, frame_alloc). page_free/page_retain/page_references accept either form. */
#define DIRECT_MAP_BASE 0xFFFF800000000000ULL
#define KERNEL_VMA 0xFFFFFFFF80000000ULL
#include "boot_info.h"
#ifndef NEXUS_HOST_TEST
extern struct nexus_kaslr_info kaslr_info;   /* kaslr.c: the image runs at KERNEL_VMA + kaslr_info.slide + physical */
/* KASLR virtual offset of the running kernel image (0 with nokaslr or an old loader): a running address minus
 * kaslr_offset() is its link address (kernel.elf, the .kallsyms table); a link address plus it is where it runs now. */
static inline uint64_t kaslr_offset(void) { return kaslr_info.slide; }
static inline void* phys_to_virt(uint64_t physical) { return (void*)(physical + DIRECT_MAP_BASE); }
static inline uint64_t virt_to_phys(const volatile void* address) {
    uint64_t a = (uint64_t)address; return a >= KERNEL_VMA ? a - KERNEL_VMA - kaslr_info.slide : a - DIRECT_MAP_BASE;
}
uint64_t kaslr_image_va(uint64_t physical);   /* kaslr.c: the kernel image map's address of a physical one */
void kaslr_report(void);
bool kaslr_build_identity(uint8_t out[32]);
#else /* host-side driver tests (tests/hda_codec_test.c): simulated devices take pointers as bus addresses */
static inline void* phys_to_virt(uint64_t physical) { return (void*)physical; }
static inline uint64_t virt_to_phys(const volatile void* address) { return (uint64_t)address; }
#endif
uint64_t page_alloc(void);
uint64_t frame_alloc(void);                /* zeroed page by physical address (page tables, user frames); 0 = none */
void page_free(uint64_t address);
void page_retain(uint64_t address);
uint32_t page_references(uint64_t address);
uint64_t arena_alloc(uint64_t bytes);
uint64_t dma32_alloc(uint64_t bytes);      /* arena_alloc whose pages lie below 4 GiB (32-bit DMA devices) */
void arena_free(uint64_t address, uint64_t bytes);
void memory_init(void);
void memory_selftest(void);
uint64_t memory_used_pages(void);
uint64_t memory_total_pages(void);         /* managed RAM pages (all zones) */
unsigned memory_zone_view(unsigned index, uint64_t* begin, uint64_t* end, const uint32_t** references); /* hibernate.c */
bool memory_page_claim(uint64_t physical);  /* a free pool page becomes allocated (hibernation restore) */
bool memory_kernel_buffer(const void* buffer, uint64_t bytes); /* direct-mapped RAM or the kernel image: DMA-able as is */
/* Physical memory as user space sees it (sysinfo, /proc/meminfo), in bytes. */
void native_memory_info(uint64_t* total, uint64_t* free, uint64_t* cached);
unsigned task_count(void);
void panic(const char* message) __attribute__((noreturn));
struct address_space;
struct descriptor_table;
struct filesystem_state;
struct open_file;
struct lock_file_info { uint64_t device, inode, position, size, flags; };
int fd_lock_info(struct open_file* file, struct lock_file_info* info);
int64_t file_lock_call(struct open_file* file, uint32_t fd, uint32_t command, uint64_t argument, bool whole_file);
void file_locks_close(struct open_file* file, uint32_t pid);
void file_locks_release(struct open_file* file);
void file_locks_exit(uint32_t pid);
struct memory_block;
struct linux_stat;
struct memory_file {
    struct memory_file* next;
    struct memory_block* blocks;
    uint64_t size, inode, pages, changed;
    uint64_t index_pages, valid_size;
    unsigned references, seals, mode;
    uint32_t uid, gid;
    bool disk_backed, metadata_dirty;
    int io_error;
    fat32_file_t disk;
    uint64_t dirty_since, dirty_pages; /* write-back state (dirty_since: native_clock_ns()|1) */
    unsigned exec_maps;                /* live file-backed ELF image segments of this inode */
    unsigned writable_maps;            /* live shared mappings that may write */
    unsigned maps;                     /* live VMAs using this cache */
    struct open_file* views;           /* descriptions using this cache */
    struct memory_file* shmem_prev; bool swappable; /* shared memory whose pages may go to swap (shmem.c list via next) */
    bool daemon;                       /* a FUSE file: its reads and writes wait for a process */
    void* syncing;                     /* the task whose write-back pass runs */
    bool cut;                          /* made shorter, and the daemon has not been told yet */
    uint64_t cuts, pass;               /* times it was made shorter; the last memory_file_sync_daemons pass that saw it */
    struct memory_quota* quota; /* tmpfs size= (tmpfs.c): the filesystem that `pages` are charged to */
};
struct memory_quota { uint64_t used, limit; };   /* pages; limit 0: none */
bool memory_quota_full(struct memory_file* file);                       /* shmem.c: a new page was refused for the quota, not for want of memory */
bool memory_quota_room(struct memory_file* file, uint64_t first, uint64_t last);   /* abi3b: ... has a page for everything the range misses */
void memory_quota_detach(struct memory_file* file);                     /* shmem.c: return the charge, forget the quota */
struct memory_file* memory_file_create(unsigned flags);
void memory_file_retain(struct memory_file* file);
void memory_file_release(struct memory_file* file);
uint64_t memory_file_page(struct memory_file* file, uint64_t index, bool create);
/* Page-fault path without the big lock: a retained resident page (shared memory: may create a zero
 * page), or 0. The caller's mapping keeps `file` alive. */
uint64_t memory_file_fault_page(struct memory_file* file, uint64_t index, bool create);
int64_t memory_file_io(struct memory_file* file, uint64_t address, uint64_t count, uint64_t offset, bool write);
int memory_file_truncate(struct memory_file* file, uint64_t size);
int memory_file_seal(struct memory_file* file, uint64_t seals);
int memory_file_chmod(struct memory_file* file, uint64_t mode);
bool memory_file_access(struct memory_file* file, bool write);
void memory_file_stat(struct memory_file* file, struct linux_stat* stat);
bool memory_file_writable_maps(struct memory_file* file);
void memory_file_invalidate(struct memory_file* file, uint64_t size);
struct memory_file* memory_file_disk_find(const fat32_file_t* disk);
struct memory_file* memory_file_disk_get(const fat32_file_t* disk);
uint64_t memory_file_disk_pages(void);
void memory_file_dirty(struct memory_file* file, uint64_t index);
void memory_file_writeprotect(struct memory_file* file, uint64_t index);
void memory_file_writeprotect_range(struct memory_file* file, uint64_t first, uint64_t count);
uint64_t memory_file_dirty_total(void);
uint64_t memory_file_dirty_files(void);
int memory_file_writeback(bool all, uint64_t min_age_ns, uint64_t budget_bytes);   /* (files of a FUSE daemon: below) */
int memory_file_sync_daemons(unsigned mount, uint64_t min_age_ns, bool retry);     /* mount 0: every FUSE mount's files */
uint64_t memory_file_daemons_dirty(void);
void native_daemon_flush(bool now);                                                /* kernel.c: wake their flusher */
bool mount_waits_for_daemon(const fat32_file_t* file);                             /* mount.c */
bool mount_daemon_silent(unsigned mount); bool mount_daemon_gone(unsigned mount);  /* mount.c */
void mount_reap_daemons(void);                                                     /* mount.c, for the flusher */
bool memory_file_passing(void);                                                    /* this task writes a FUSE file back now */
int memory_file_daemon_throttle(struct memory_file* file);                         /* before a store to a mapped page of it; not 0: it waited (or < 0) */
int memory_file_writeback_slice(bool all, uint64_t min_age_ns, uint64_t budget_bytes, uint64_t slice_ns);
void native_writeback_poll(bool idle);
bool native_writeback_active(void);   /* the flush thread has work: tasks may not be all gone for shutdown yet */
void memory_file_refresh_views(struct memory_file* file);
void native_gc_poll(void);
bool ipc_rights_inflight(void);
/* Extended FPU state: xsave_mask is XCR0 when XSAVE is enabled, else 0 (FXSAVE only). */
#define FPU_AREA_BYTES 1024
extern uint64_t xsave_mask; extern uint32_t xsave_size;
static inline void fpu_save(void* area) {
    if (xsave_mask) __asm__ volatile(".byte 0x48,0x0f,0xae,0x27" :: "D"(area), "a"((uint32_t)xsave_mask), "d"((uint32_t)(xsave_mask >> 32)) : "memory");
    else __asm__ volatile("fxsave64 (%0)" :: "r"(area) : "memory");
}
static inline void fpu_restore(const void* area) {
    if (xsave_mask) __asm__ volatile(".byte 0x48,0x0f,0xae,0x2f" :: "D"(area), "a"((uint32_t)xsave_mask), "d"((uint32_t)(xsave_mask >> 32)) : "memory");
    else __asm__ volatile("fxrstor64 (%0)" :: "r"(area) : "memory");
}
int64_t task_sched_call(struct registers* r);
void task_sched_yield(void);
int task_subreaper(bool set, uint64_t argument);
void task_set_name(const char* name);
void task_get_name(char* name);
void memory_file_writeback_init(void);
void memory_file_cache_stats(uint64_t* misses, uint64_t* readahead);
void native_io_poll(void);
struct kernel_counters { uint64_t switches, syscalls, faults, irqs, syncs, sync_pages, flush_passes, opens, closes, forks; };
extern struct kernel_counters kstat;
int memory_file_sync(struct memory_file* file, uint64_t begin, uint64_t end);
int disk_file_touch(fat32_file_t* file);
void file_refresh_views(const fat32_file_t* file);
uint64_t disk_inode_id(const fat32_file_t* file);
bool disk_same_inode(const fat32_file_t* a, const fat32_file_t* b);
int disk_inode_reserve(unsigned count);
void disk_inode_rekey(const fat32_file_t* old, fat32_file_t* moved);
uint64_t disk_inode_pages(void);
struct disk_orphan;
struct disk_orphan* disk_orphan_prepare(void);
void disk_orphan_cancel(struct disk_orphan* orphan);
void disk_orphan_adopt(struct disk_orphan* orphan, const fat32_file_t* file);
void disk_orphan_refresh(const fat32_file_t* file);
void disk_orphan_collect(void);
bool disk_inode_live(const fat32_file_t* file);
void memory_file_disk_moved(const fat32_file_t* old, const fat32_file_t* moved);
/* kabi3: O_TMPFILE - unnamed ext4 inodes (vfs.c), linkable once (inode.c, Linux I_LINKABLE), named by linkat (kernel.c) */
int disk_create_tmpfile(const char* directory, const char* name_path, uint32_t mode, fat32_file_t* out);
int disk_link_tmpfile(fat32_file_t* file, const char* path);
int kernel_link_tmpfile(const fat32_file_t* file, const char* path);
void disk_orphan_mark_linkable(const fat32_file_t* file);
bool disk_orphan_linkable(const fat32_file_t* file);
void disk_orphan_forget(const fat32_file_t* file);
void memory_file_disk_relinked(const fat32_file_t* linked);
struct filesystem_state* filesystem_current(void);
struct filesystem_state* filesystem_clone(struct filesystem_state* source, bool share);
void filesystem_activate(struct filesystem_state* state);
void filesystem_release(struct filesystem_state* state);
bool mount_detached_proc(struct open_file* file);
unsigned filesystem_users(struct filesystem_state* state);   /* tasks sharing it (CLONE_FS); setns(CLONE_NEWUSER) */
bool filesystem_chrooted(void);
struct open_file* filesystem_directory(struct filesystem_state* state, bool root);
const char* filesystem_path(struct filesystem_state* state, bool root);
const char* filesystem_visible_path(const char* path);
struct signal_state;
struct credentials;
struct user_namespace;
struct credentials* credentials_current(void);
void credentials_boot_root(bool root);  /* the next boot session runs as root (test disks) */
void credentials_activate(struct credentials* credentials);
struct credentials* credentials_clone(struct credentials* source, bool new_user_namespace, int* error);
struct credentials* credentials_exec(struct credentials* source);
bool credentials_exec_raised(struct credentials* old, struct credentials* next);   /* the new program has other rights than the one that started it */
bool credentials_exec_secure(bool file_setid);   /* AT_SECURE for the execve being prepared */
bool credentials_exec_gains(void);               /* an execve gives root the capabilities back that it has given up */
void credentials_destroy(struct credentials* credentials);
uint32_t credentials_id(struct credentials* credentials, bool group, unsigned which);
uint32_t credentials_kernel_id(struct credentials* credentials, bool group, unsigned which);
uint32_t credentials_visible_id(uint32_t id, bool group);
struct user_namespace* credentials_namespace(struct credentials* credentials);
bool credentials_kernel_from_visible(uint32_t id, bool group, uint32_t* result);
bool credentials_in_group(struct credentials* credentials, uint32_t gid, bool real);
bool credentials_capable(struct credentials* credentials, struct user_namespace* space, unsigned capability);
bool credentials_capable_wrt(uint32_t uid, uint32_t gid, unsigned capability);   /* over an inode with this owner, in the caller's user namespace */
bool credentials_signal_allowed(struct credentials* target);
bool credentials_inspect_allowed(struct credentials* target, bool dumpable);
bool credentials_limits_allowed(struct credentials* target);
int64_t credentials_call(struct registers* registers);
void credentials_selftest(void);
void namespace_retain(struct user_namespace* space);
void namespace_release(struct user_namespace* space);
uint64_t namespace_id(struct user_namespace* space);
bool namespace_mapping(struct user_namespace* space, struct user_namespace* reader, bool group, unsigned index, uint32_t values[3]);
bool namespace_groups_allowed(struct user_namespace* space);
int namespace_write_map(struct user_namespace* space, struct credentials* opener, bool group, const char* text, unsigned size, uint64_t offset);
uint32_t namespace_limit(struct user_namespace* space);                       /* user.max_user_namespaces */
int namespace_write_limit(struct credentials* opener, const char* text);
int namespace_write_groups(struct user_namespace* space, struct credentials* opener, const char* text, unsigned size, uint64_t offset);
struct pid_namespace {
    struct pid_namespace* parent;
    struct user_namespace* owner;
    uint64_t id;
    unsigned references, depth;
    uint32_t last, init;
    bool dead;
    uint8_t reboot;           /* reboot(2) inside: the signal its init's parent sees as the reason of the end (acpi.c) */
};
struct pid_identity {
    struct pid_identity* next;
    struct pid_namespace* space;
    unsigned references;
    bool published;
    uint32_t numbers[33];
};
struct pid_namespace* pid_namespace_root(void);
struct pid_namespace* pid_namespace_create(struct pid_namespace* parent, struct credentials* owner, int* error);
void pid_namespace_retain(struct pid_namespace* space);
void pid_namespace_release(struct pid_namespace* space);
bool pid_namespace_contains(struct pid_namespace* ancestor, struct pid_namespace* space);
struct pid_identity* pid_allocate(struct pid_namespace* space);
void pid_publish(struct pid_identity* pid);
void pid_retain(struct pid_identity* pid);
void pid_release(struct pid_identity* pid);
struct pid_identity* pid_lookup(uint32_t number, struct pid_namespace* space);
uint32_t pid_number(struct pid_identity* pid, struct pid_namespace* space);
void pid_reset(void);
void pid_selftest(void);
struct address_space* space_current(void);
bool space_dumpable(struct address_space* space);
void space_set_dumpable(struct address_space* space, bool dumpable);
/* Which program image runs in a space: a number of its own for every execve and fork, 0 once somebody else could have
 * changed it or read its secrets: another process traced it, opened its /proc/PID/mem, used process_vm_readv/writev or
 * pidfd_getfd on it, or its environment made the loader run other code (LD_PRELOAD, ...). A Unix socket remembers the
 * image that connected; getsockopt(SOL_SOCKET, SO_NEXUS_PEER_IMAGE) says 1 while that very image still runs there.
 * SO_PEERCRED cannot tell this: its process may have connected first and called execve afterwards. (Super+Esc in
 * Aurora, aurora_sak.c, relies on it.) */
#define SO_NEXUS_PEER_IMAGE 0x4E585301
uint64_t space_image(struct address_space* space);
void space_touch(struct address_space* space);
struct address_space* space_clone(struct address_space* source);
void space_activate(struct address_space* space);
void space_retain(struct address_space* space);
void space_release(struct address_space* space);
void kernel_guard_page(uint64_t address, bool guard);
void cpu_task_stack(uint64_t top);
uint64_t native_clock_ns(void);
uint64_t native_realtime_ns(void);
uint64_t native_tsc(void); /* this CPU's TSC corrected to the boot CPU's (see smp_tsc_skewed) */
bool native_random_available(void);
bool native_random(void* output, uint64_t length);
struct framebuffer_info { uint64_t physical; uint32_t width, height, stride, size, format; };   /* format: NEXUS_FB_XRGB8888/XBGR8888 */
const struct framebuffer_info* framebuffer_get(void);
void hwinfo_display_report(uint64_t physical, uint32_t width, uint32_t height, uint32_t stride, uint32_t format, bool write_combining);
uint64_t hw_tsc_calibrate(bool pm_first, const char** source);   /* hwinfo.c: HPET, ACPI PM timer (no PIT) */
void pci_bar_fixup(void);   /* pcifix.c: memory BARs the firmware left unassigned (behind bridges) */
void diag_log_char(char c); /* diag.c: kernel log ring for the diagnostics report */
void diag_run(void);        /* diag.c: boot option `diag` -> NEXUSDIAG.TXT on the boot medium + summary */
int diagfat_write(const uint8_t* data, uint64_t bytes, char* where, unsigned size);   /* diagfat.c */
const pci_device_t* hda_pci(void);   /* hda.c: the controller driving the PCM, NULL if none */
void framebuffer_retain(void);
void framebuffer_release(void);
struct input_reader { uint64_t sequence; int clock; bool report; uint32_t seat; uint32_t events_seen; };   /* events_seen: ALSA control events read (sound.c) */
/* seat.c: the console user (logind-style device access for the one seat; pid 1 sets it on session switches) */
uint32_t seat_console_uid(void);
bool seat_device_access(void);                 /* root, pid 1 or the console user may open console devices */
bool seat_input_access(void);                  /* ... and the console's keyboard and pointer: not the console user's own programs */
uint32_t seat_open_token(void);                /* stored in an input reader at open */
bool seat_revoked(uint32_t token);             /* the console user changed since (not for root/pid 1 readers) */
int64_t seat_prctl(uint64_t operation, uint64_t value);   /* prctl(PR_NEXUS_SEAT, 0 get | 1 set, uid) */
void uinput_seat_changed(uint32_t uid);        /* uinput.c: what the virtual keyboards of other users hold down goes up */
#define PR_NEXUS_SEAT 0x4E585301
#define PR_NEXUS_CAMERA 0x4E585303                  /* camera privacy rules (v4l2.c v4l2_privacy_prctl) */
int64_t v4l2_privacy_prctl(uint64_t operation, uint64_t a, uint64_t b, uint64_t c);
void input_init(void);
void input_irq(void);
bool native_nic_init(void);
void native_nic_poll(void);
void native_nic_irq(unsigned vector);
bool native_nic_rx_pending(void);
void native_nic_rx_mode(bool promiscuous, bool all_multicast, const uint8_t* groups, unsigned count);   /* netdev.c filter */
void native_nic_late_init(void);   /* after the root mount: NIC firmware from /lib/firmware (nic.c) */
void native_nic_suspend(void);     /* system sleep hooks for the active NIC (nic.c) */
bool native_nic_resume(void);
/* USB host controllers and devices (usb.c): init at boot, poll from the BSP loop, IRQ from trap64. */
void hwnode_init(void);                /* hwnode.c: /dev/uinput, virtual test camera (boot option vcam) */
void hwnode_poll(uint64_t now);        /* hwnode.c: cameras, force-feedback durations */
bool bluetooth_descriptor(struct open_file* description);   /* bluetooth.c: AF_BLUETOOTH sockets, AF_ALG */
int64_t bluetooth_call(struct registers* registers);
int bluetooth_socket_type(struct open_file* description);
struct iovec64;
bool hwnode_write_vectors(unsigned device, const struct iovec64* vectors, unsigned count, uint64_t total, uint64_t flags, struct input_reader* reader, int64_t* result);   /* hwnode.c: writev = one message */
void usb_init(void);
void usb_poll(void);
void usb_irq(unsigned vector);
/* Extra evdev sources (USB HID) merge into the keyboard (index 0) and pointer (index 1) nodes. */
void input_source_attach(unsigned index, const uint8_t* key_bits, bool absolute);
void input_source_key(unsigned index, unsigned code, int value);
void input_source_motion(unsigned type, unsigned code, int value);
void input_source_report(unsigned index);
void native_network_init(void);
void native_network_poll(void);
int ip_loopback_pending(void);    /* kernel/ip.c: loopback packets waiting for the network poll */
/* ptrace (process.c) and cross-process memory (kernel.c) */
int64_t task_ptrace(uint64_t request, int64_t pid, uint64_t address, uint64_t data);
int64_t task_itimer(uint64_t call, uint64_t which, uint64_t value, uint64_t old);   /* alarm, getitimer, setitimer */
int task_ptrace_stop(struct registers* r, int number);
/* app3b: ptrace.c hooks (kernel.c syscall entry/exit and #DB/#BP, signal.c, seccomp.c, trap64) */
extern unsigned ptrace_active;
bool task_ptraced(void); bool task_ptrace_syscall_enter(struct registers* r); void task_ptrace_syscall_exit(struct registers* r, uint64_t call);
struct registers* task_ptrace_trap(struct registers* r); void ptrace_kernel_debug_trap(void); uint64_t ptrace_debug_stack_top(unsigned cpu);
int task_ptrace_signal_stop(struct registers* r, void* info); bool task_ptrace_jobctl(struct registers* r); int task_ptrace_seccomp(struct registers* r, uint32_t data);
void task_ptrace_exit_event(struct registers* r); bool task_trap_pending(void);
struct address_space* task_space(uint32_t tid);
int task_set_name_tid(uint32_t tid, const char* name);
int64_t space_access(struct address_space* space, uint64_t address, void* buffer, uint64_t count, bool write);
bool native_network_available(void);
uint64_t native_network_background_pages(void);
/* DHCP client (dhcp64.c): started by native_network_init, driven by native_network_poll. */
void native_dhcp_start(void);
void native_dhcp_poll(void);
void native_dhcp_receive(const void* data, uint16_t length);
bool native_dhcp_bound(void);
unsigned native_dhcp_resolv(char* text, unsigned capacity);
uint64_t native_dhcp_resolv_stamp(unsigned* length);
bool native_network_selftest(uint16_t port);
bool input_available(unsigned index);
void input_open(unsigned index, struct input_reader* reader);
void* input_source(unsigned index);
uint32_t input_ready(unsigned index, const struct input_reader* reader);
int64_t input_read(unsigned index, struct input_reader* reader, uint64_t buffer, uint64_t count, bool nonblock);
int input_ioctl(unsigned index, struct input_reader* reader, uint64_t command, uint64_t argument);
int device_lookup(const char* path);
int device_open_check(unsigned device, uint64_t flags);
uint64_t device_open(unsigned device, uint64_t flags, struct input_reader* reader);
void device_close(unsigned device, uint64_t flags, struct input_reader* reader);
int64_t device_io(unsigned device, uint64_t buffer, uint64_t count, bool write, uint64_t* position, uint64_t flags, struct input_reader* reader);
int64_t device_seek(unsigned device, uint64_t* position, int64_t offset, uint64_t whence, struct input_reader* reader);
int device_ioctl(unsigned device, uint64_t command, uint64_t argument, struct input_reader* reader, uint64_t flags);
bool device_framebuffer(unsigned device);
struct memory_file* device_mapping(unsigned device, uint64_t* offset, uint64_t length, struct input_reader* reader);
/* device pages (not guest memory) behind a mapping of the device: a mappable host GPU blob (drm.c drm_blob_mapping) */
bool device_physical_mapping(unsigned device, uint64_t offset, uint64_t length, struct input_reader* reader, uint64_t* physical, unsigned* cache, uint32_t* token);
void device_physical_retain(uint32_t token);
void device_physical_release(uint32_t token);
bool sound_init(void);
bool sound_available(void);
bool sound_capture_available(void);   /* pcmC0D0c: the engine has an input path */
void sound_poll(void);
int sound_open_check(unsigned node, uint64_t flags);
void sound_open(unsigned node, struct input_reader* reader, bool container);   /* container: a container's node opened it */
void sound_close(unsigned node, struct input_reader* reader);
int64_t sound_ioctl(unsigned node, uint64_t command, uint64_t argument, uint64_t flags, struct input_reader* reader);
int64_t sound_io(unsigned node, uint64_t buffer, uint64_t count, bool write, uint64_t flags, struct input_reader* reader);
uint32_t sound_ready(unsigned node, const struct input_reader* reader);
void* sound_source(unsigned node);
struct memory_file* sound_mapping(unsigned node, uint64_t offset, uint64_t length, const struct input_reader* reader);
void* device_event_source(unsigned device, const struct input_reader* reader);
uint32_t device_ready(unsigned device, const struct input_reader* reader);
bool device_pollable(unsigned device);
struct futex_key { uint64_t domain, word; unsigned kind; };
int memory_futex_key(uint64_t address, bool private, struct futex_key* key);
/* seccomp (seccomp.c): the syscall-entry hook, prctl/seccomp(2) entry, and the per-task state helpers it
 * reaches in process.c. seccomp_enforce returns true when the syscall must not run (*out is the frame to
 * return, NULL kills the thread), false to let native_dispatch run it. arch = AUDIT_ARCH_X86_64 or _I386. */
struct seccomp_filter;
bool seccomp_enforce(struct registers* r, struct registers** out);
int64_t seccomp_syscall(struct registers* r);
int64_t seccomp_set_mode_prctl(uint64_t mode, uint64_t argument);
int64_t seccomp_get_mode(void);
void seccomp_filter_retain(struct seccomp_filter* f);
void seccomp_filter_release(struct seccomp_filter* f);
void seccomp_filter_chain(struct seccomp_filter* f, struct seccomp_filter* prev);
unsigned seccomp_filter_count(struct seccomp_filter* f);
bool seccomp_filter_is_ancestor(struct seccomp_filter* maybe_ancestor, struct seccomp_filter* chain);
unsigned seccomp_actions_text(bool logged, char* out, unsigned capacity);   /* /proc/sys/kernel/seccomp/actions_* */
int seccomp_actions_logged_write(const char* text);
uint8_t task_seccomp_mode(void);
struct seccomp_filter* task_seccomp_head(void);
void task_seccomp_set(uint8_t mode, struct seccomp_filter* head);
int task_seccomp_tsync(struct seccomp_filter* added);
void task_seccomp_kill(int signal, bool group);
void task_seccomp_info(uint32_t tid, int* mode, unsigned* filters);
bool task_alive(uint32_t tid);
bool credentials_no_new_privs(void);
void credentials_mark_no_new_privs(struct credentials* c);
/* ASLR: randomize_va_space sysctl (kernel.c) and per-task personality (process.c). */
int native_get_randomize(void);
void native_set_randomize(int value);
int native_get_kptr_restrict(void);
void native_set_kptr_restrict(int value);
int native_get_dmesg_restrict(void);
void native_set_dmesg_restrict(int value);
uint32_t task_personality(void);
int64_t task_personality_call(uint64_t persona);
void task_set_ptracer(int64_t pid);   /* Yama PR_SET_PTRACER */
int native_yama_scope(void);          /* /proc/sys/kernel/yama/ptrace_scope */
uint64_t task_net_namespace(void);    /* the calling thread's network namespace: a namespaces.c slot, 0 = the initial one (netns.h) */
/* PR_NEXUS_NET_SHADOW (prctl 0x4E585302, 1 = set, 0 = get): the process and its descendants change no network
 * configuration - their netlink/ioctl/sysctl changes succeed without effect (netlink.c). The Android container's
 * init gets it (android_user.c): Android configures "its" interface like a phone in the desktop's own stack. It covers
 * the initial network namespace only: in one of its own such a process configures the real thing (netns.h).
 * Its terminals and abstract socket names stay separate in either case (pty.c, ipc.c). */
#define PR_NEXUS_NET_SHADOW 0x4E585302
bool task_net_shadow(void);           /* set, and the network code works in the initial namespace: do not apply */
bool task_net_shadowed(void);         /* set */
void task_set_net_shadow(void);
/* network / IPC namespaces (namespaces.c): reference-counted slots, 0 = the initial namespace */
enum { NSOBJ_NET, NSOBJ_IPC };
int nsobj_create(unsigned kind, struct user_namespace* owner);   /* new slot or -ENOSPC */
void nsobj_retain(unsigned kind, unsigned slot);
void nsobj_release(unsigned kind, unsigned slot);
uint64_t nsobj_inode(unsigned kind, unsigned slot);
int task_nsobj_of(uint32_t tid, unsigned kind);   /* /proc/PID/ns/{net,ipc}: the task's slot, or -ENOENT */
uint32_t* task_nsobj_slot(unsigned kind);          /* the current process's slot (setns) */
int task_set_children_namespace(struct pid_namespace* space);
int task_enter_user_namespace(struct user_namespace* space);
struct credentials* credentials_enter(struct credentials* source, struct user_namespace* target, int* error);
int namespace_setns(unsigned long type, unsigned slot, struct user_namespace* user, struct pid_namespace* pid, uint64_t nstype);
struct proc_handle;
int proc_setns(struct proc_handle* handle, uint64_t nstype);   /* setns(2) */
extern bool sandbox_trace;   /* `sbxtrace` boot option (seccomp.c) */
/* Kernel hardening (hardening.c): SMEP/SMAP/UMIP per CPU, W^X audit, stack canary, boot report. */
void security_cpu_init(void);
bool security_verify_wx(void);
void hardening_report(void);
int umip_emulate(struct registers* r);   /* ring-3 #GP: emulate SGDT/SIDT/SLDT/SMSW/STR (umip.c; 1 if handled) */
/* Kernel lockdown (lockdown.c): integrity/confidentiality, from Secure Boot or the `lockdown=` boot option. */
void lockdown_init(const char* option);
void lockdown_selftest(void);
int kernel_lockdown_level(void);
bool kernel_lockdown_active(void);
bool kernel_lockdown_confidential(void);
bool kernel_lockdown_denied(const char* reason, bool confidential);
bool kernel_lockdown_allows_kernel_image(bool authenticated);
int kernel_lockdown_set(int level);
unsigned kernel_lockdown_text(char* out, unsigned capacity);
int kernel_lockdown_write(const char* text);
extern bool umip_enabled;
extern bool smap_enabled;
int fd_install_into(uint32_t tid, uint32_t srcfd, uint32_t newfd, bool setfd, bool close_exec);
struct registers* signal_seccomp_sigsys(struct registers* r, int nr, uint32_t arch, uint64_t call_addr, int errno_data);
struct registers* native_dispatch(struct registers* registers);

int task_run(uint64_t entry, uint64_t stack, struct address_space* space,
             struct descriptor_table* descriptors, struct signal_state* signals, const char* executable);
int64_t task_clone(struct registers* registers);
int task_unshare(uint64_t flags);
int task_unshare_call(uint64_t flags);
int kernel_proc_process(struct open_file* f, uint32_t* tid);   /* kabi3: a /proc/<pid> directory descriptor's process (pidfd.c) */   /* kabi3: unshare(2) and close_range CLOSE_RANGE_UNSHARE (CLONE_FILES, THREAD/SIGHAND/VM, SYSVSEM) */
bool fd_table_shared(struct descriptor_table* table);   /* kabi3 */
void fd_table_exit_close(struct descriptor_table* table);   /* kabi3 r3: exit_files (process.c terminate) */
unsigned space_reference_count(struct address_space* space);   /* kabi3 */
unsigned signals_handler_references(struct signal_state* state);   /* kabi3 */
void sysvipc_unshare_sem(uint32_t pid);
bool sysvipc_has_undo(uint32_t pid);   /* kabi3: kcmp KCMP_SYSVSEM */   /* kabi3: unshare(CLONE_SYSVSEM) = Linux exit_sem */
int task_exec(struct registers* registers, uint64_t entry, uint64_t stack, struct address_space* space, const char* executable, uint64_t inode, bool deleted,
              const void* file);   /* file: the fat32_file_t whose set-ID bits this exec takes */
void native_exec_identity(const void* file, bool arm);   /* kernel.c, for task_exec: the set-ID bits of file count until (file, false) */
int64_t task_wait4(int64_t pid, uint64_t status, uint64_t options, uint64_t usage);
int task_waitid(uint64_t kind, uint64_t id, uint64_t info, uint64_t options, uint64_t usage);
void task_yield(void);
int task_wait_channel(void* channel);
int task_wait_channel_killable(void* channel);   /* only a fatal signal ends it */
int task_wait_channel_killable_until(void* channel, uint64_t deadline);
int kernel_io_wait(void* channel, uint64_t deadline, bool killable);   /* kernel.c: the kernel globals kept (killable: a FUSE daemon's answer) */
bool signals_fatal_pending(void);
int task_wait_until(void* channel, uint64_t deadline);
int task_wait_word(void* channel, uint64_t deadline, const volatile unsigned* word, unsigned seen);   /* ... unless *word has changed (sched_lock alone protects it) */
void task_wake_channel(void* channel);
bool task_channel_waiting(void* channel);
bool task_session_alive(uint32_t session);   /* kabi3: keyring.c */
bool task_uid_alive(uint32_t uid);
void keyring_process_exit(uint32_t pid, uint32_t session);   /* kabi3: keyring.c, process.c terminate */
void keyring_process_exec(uint32_t pid);
void keyring_session_left(uint32_t session);                 /* keyring.c, process.c setsid */
void task_syscall_mark(struct registers* frame, int64_t number);   /* kabi3: /proc/PID/syscall */
void task_restart_note(uint64_t deadline); void task_restart_arm(uint64_t call); bool task_restart_deadline(uint64_t* deadline);   /* timed sleeps ended by a stop only keep their deadline (process.c) */
int task_syscall_text(uint32_t tid, char* out, unsigned capacity);   /* kabi3: EPOLLEXCLUSIVE (event.c) */
/* Internal IDs serve the scheduler and the initial procfs mount. */
uint32_t task_pid(void);
uint32_t task_tid(void);
uint32_t task_parent_pid(void);
struct pid_namespace* task_pid_namespace(void);
struct pid_namespace* task_children_namespace(uint32_t tid);
uint32_t task_visible_pid(uint32_t internal);
uint32_t task_internal_pid(uint32_t visible);
uint32_t task_uid(void);
uint32_t task_gid(void);
uint32_t task_kernel_uid(void);
struct credentials* task_credentials(uint32_t tid);
uint32_t task_process_id(uint32_t tid);
uint32_t task_next_id(uint32_t group, uint32_t after);
unsigned task_thread_count(uint32_t group);
struct descriptor_table* task_files(uint32_t tid);
struct filesystem_state* task_filesystem(uint32_t tid);
const char* task_executable(uint32_t tid);
bool task_executable_deleted(uint32_t tid);
int task_files_moved(const char* from, const char* to, uint64_t inode, bool directory, bool apply);
int path_moved(char* path, const char* from, const char* to, bool apply);
bool task_inspect_allowed(uint32_t tid);
bool task_is_dumpable(uint32_t tid);
bool task_active(void);
uint64_t task_cpu_time(bool thread);
uint64_t task_resource_soft(unsigned resource);
uint64_t task_file_size_limit(void);      /* RLIMIT_FSIZE soft limit of the caller */
int task_resource_limit(uint32_t pid, uint32_t resource, uint64_t next, uint64_t previous);
bool task_exiting(void);
void task_exit_group(int status);
bool task_kguard_containable(void);               /* kguard: a task is to blame and its locks can be unwound */
void task_kguard_kill(void) __attribute__((noreturn));  /* kguard: SIGKILL the current task and leave to the scheduler */
bool task_kernel_stack_overflow(uint64_t fault_address, uint64_t rsp);
int task_signal(int64_t pid, uint64_t number, int code);
int task_thread_signal(int32_t group, int32_t tid, uint64_t number);
int64_t task_futex(struct registers* registers);
int64_t task_futex_waitv(struct registers* registers);   /* futex_waitv (449, kabi3) */
int64_t kabi3_knob(const char* name);   /* kabi3.c: an integer sysctl's value (-1: none) */
extern unsigned fd_async_count; void fd_async_event(void* source);
void inotify_self_event(const fat32_file_t* file, uint32_t mask);   /* kabi3: inotify.c, the object's own watches only */
void task_send_sigio(struct pid_identity* owner, unsigned type, const uint32_t by[2], unsigned number, unsigned reason, int fd);   /* process.c, for kernel.c: O_ASYNC / SIGIO, F_SETSIG, lease breaks */
bool task_owner_exists(struct pid_identity* owner, unsigned type);
uint64_t task_exec_id(uint32_t pid);      /* process.c: a number no other process or program ever has (0: no such process) */
int64_t task_session(uint64_t call, int64_t pid, int64_t group);
void task_set_clear_tid(uint64_t address);
void native_exit_trace(struct registers* registers, unsigned status);
extern unsigned user_termination_signal;
extern int user_result;
void reset_user_fpu(void);

struct open_file;
struct linux_stat {
    uint64_t dev, ino, nlink; uint32_t mode, uid, gid, pad; uint64_t rdev;
    int64_t size, block_size, blocks, atime; uint64_t atime_ns;
    int64_t mtime; uint64_t mtime_ns; int64_t ctime; uint64_t ctime_ns, reserved[3];
};
struct directory_item { uint64_t inode, next; uint8_t type; char name[256]; };
#define CG_ROOT "/sys/fs/cgroup/devices"
#define CG_BASE 0x20000000U
#define CG_NODE(n) ((n) >= CG_BASE && (n) < 0x40000000U)
#define CG_PATH(p) (!strncmp(p, CG_ROOT, sizeof(CG_ROOT)-1) && (!(p)[sizeof(CG_ROOT)-1] || (p)[sizeof(CG_ROOT)-1]=='/'))
unsigned cg_total(void);
const char* cg_task_path(uint32_t tid);
bool cg_device(unsigned mode, uint32_t dev, unsigned access);
bool cg_confined(void);
bool kernel_device_denied(uint32_t mode, uint64_t rdev, unsigned access);   /* kernel.c: by the v1 rules or a v2 device program; 1 read, 2 write, 4 mknod */
int cg_change(const char* path, bool create);
int cg_resolve(const char* path, unsigned* node);
int cg_stat(unsigned node, struct linux_stat* st);
int cg_path(unsigned node, char* out, unsigned capacity);
int cg_entry(unsigned node, uint64_t position, struct directory_item* item);
bool cg_writable(unsigned node);
int64_t cg_write(unsigned node, uint64_t address, uint64_t count);
int64_t cg_read(unsigned node, uint64_t address, uint64_t count, uint64_t offset);
void device_stat(unsigned device, struct linux_stat* stat);
void device_description_stat(unsigned device, const struct input_reader* reader, struct linux_stat* stat);
int device_directory(unsigned device, uint64_t position, struct directory_item* item);
struct proc_handle;
bool proc_path(const char* path);
struct proc_handle* proc_open(const char* path, uint64_t flags, int* error);
struct proc_handle* proc_clone(struct proc_handle* source, uint64_t flags, int* error);
void proc_close(struct proc_handle* handle);
void proc_release_dead_images(void);   /* after a task left its address space: unpin images no task runs */
int proc_stat(struct proc_handle* handle, struct linux_stat* stat);
int proc_path_stat(const char* path, bool follow, struct linux_stat* stat);
int64_t proc_read(struct proc_handle* handle, uint64_t address, uint64_t count, uint64_t offset);
int64_t proc_write(struct proc_handle* handle, uint64_t address, uint64_t count, uint64_t offset);
int proc_directory(struct proc_handle* handle, uint64_t position, struct directory_item* item);
int proc_readlink(const char* path, char* result, unsigned capacity);
int proc_magic_target(const char* path, char* result, unsigned capacity, struct open_file** bound);
int proc_descriptor_path(struct proc_handle* handle, char* result, unsigned capacity);
struct open_file* fd_lookup_table(struct descriptor_table* table, uint64_t fd);
int fd_next_number(struct descriptor_table* table, uint32_t minimum);
int fd_description_stat(struct open_file* description, struct linux_stat* stat);
int fd_socket_chown(struct open_file* f, uint32_t uid, uint32_t gid);   /* fchown of a socket (kernel.c); 1: not a socket */
int fd_information(struct descriptor_table* table, uint32_t fd, uint64_t values[4]);
unsigned fd_information_text(struct descriptor_table* table, uint32_t fd, char* out, unsigned capacity);   /* fdinfo.c lines */
unsigned kfmt(char* out, unsigned capacity, unsigned used, const char* format, ...);   /* fdinfo.c: small formatter */
uint32_t fdinfo_sdev(uint64_t dev);
const char* fd_internal_path(struct open_file* description);
int disk_path_stat(const char* path, struct linux_stat* stat);
int fd_description_path(struct open_file* description, char* result, unsigned capacity);
void number64(uint64_t value, char* text);
struct iovec64 { uint64_t address, size; };
struct message64 { uint64_t name; uint32_t name_size, pad; uint64_t vectors, count, control, control_size; uint32_t flags, pad2; };
struct inet_socket;
int fd_create_inet(struct inet_socket* socket, uint64_t flags);
struct inet_socket* fd_inet(struct open_file* file, uint64_t* flags);
int64_t inet_call(struct registers* registers);
/* netlink.c: AF_NETLINK sockets (rtnetlink reads, uevent), SIOCGIF* ioctls, /proc/net text */
int64_t netlink_call(struct registers* registers);
bool netlink_descriptor(struct open_file* description);
int64_t packet_call(struct registers* registers);                 /* AF_PACKET (packet.c) */
extern unsigned packet_socket_count;
bool packet_descriptor(struct open_file* description);
struct memory_file* packet_mapping(struct open_file* description, uint64_t* offset, uint64_t length);
int tun_open(uint64_t flags);                                      /* /dev/net/tun (tun.c) */
/* Android binder IPC (binder.c): /dev/binder, /dev/hwbinder, /dev/vndbinder */
int binder_lookup(const char* path);                               /* the device's minor (char 10:N), -1: not binder */
int binder_open(const char* path, uint64_t flags);
struct memory_file* binder_mapping(struct open_file* description, uint64_t offset, uint64_t length, uint64_t prot, int* error);
void binder_mapped(struct open_file* description, uint64_t address);
int netif_ioctl(uint64_t command, uint64_t argument);
int64_t inet_ioctl(struct inet_socket* socket, uint64_t command, uint64_t argument);   /* inet.c */
bool netif_proc_text(const char* name, char* out, unsigned capacity);
uint64_t fd_status_flags(struct open_file* description);
int64_t inet_socket_call(struct inet_socket* socket, uint64_t status_flags, struct registers* registers);
int64_t inet_vectors(struct inet_socket* socket, const struct iovec64* vectors, unsigned count, uint64_t total, bool write, uint64_t flags);
void inet_close(struct inet_socket* socket);
void inet_poll(void);
uint64_t inet_background_pages(void);
void inet_datagram_receive(uint32_t source, uint32_t destination, uint16_t source_port, uint16_t destination_port, const void* data, uint16_t length);
void inet_icmp_error(uint32_t reporter, const void* data, uint16_t length);
uint32_t inet_ready(struct inet_socket* socket);
int inet_socket_type(const struct inet_socket* socket);
unsigned inet_available(struct inet_socket* socket);
bool iov_access(const struct iovec64* vectors, unsigned count, uint64_t skip, uint64_t length, bool write);
void iov_copy(const struct iovec64* vectors, unsigned count, uint64_t skip, uint8_t* data, unsigned length, bool write);
struct pipe_end;
int fd_create_pipe(struct pipe_end* end, bool write, uint64_t flags);
int pipe_create(uint64_t descriptors, uint64_t flags);
int64_t pipe_io(struct pipe_end* end, const struct iovec64* vectors, unsigned count, uint64_t total, bool write, bool nonblock);
void pipe_close(struct pipe_end* end);
struct pipe_end* pipe_reopen(struct pipe_end* any, bool write);   /* open through /proc/PID/fd/N */
struct open_file;
struct open_file* proc_fd_object(const char* path);              /* /proc/PID/fd/N -> the open file, else NULL */
int64_t pipe_control(struct pipe_end* end, uint64_t command, uint64_t argument);
struct pipe_end* fd_anonymous_pipe(struct open_file* file);
void pipe_owner(struct pipe_end* end, struct linux_stat* st);
int pipe_chown(struct pipe_end* end, uint32_t uid, uint32_t gid);
int pipe_chmod(struct pipe_end* end, uint32_t mode);
uint64_t pipe_identity(struct pipe_end* end);
unsigned pipe_available(struct pipe_end* end);
uint32_t pipe_ready(struct pipe_end* end);
struct pipe_end* pipe_create_named(void);                          /* named pipes (fifo.c) */
bool pipe_end_open(struct pipe_end* any, bool write);
unsigned pipe_writers_seen(struct pipe_end* any);
int pipe_wait(struct pipe_end* any);
int fifo_open(uint64_t identity, uint32_t generation, uint64_t flags, const char* path); /* open(2) of a FIFO inode */
bool fifo_matches(struct open_file* description, const fat32_file_t* file);
bool fifo_description(struct open_file* description);
bool fifo_inode_open(uint64_t identity);                    /* a description of this FIFO inode is open */
struct event_poll;
int fd_create_epoll(struct event_poll* poll, bool close_exec);
struct event_poll* fd_epoll(struct open_file* description);
bool fd_pollable(struct open_file* description);
void* fd_event_source(struct open_file* description);
uint32_t fd_ready(struct open_file* description);
int64_t event_call(struct registers* registers);
void event_source_changed(void* source, uint32_t events);
void event_forget(struct open_file* description);
void event_destroy(struct event_poll* poll);
uint32_t event_ready(struct event_poll* poll);
struct event_counter;
int fd_create_counter(struct event_counter* counter, uint64_t flags);
void counter_destroy(struct event_counter* counter);
uint32_t counter_ready(struct event_counter* counter);
int64_t counter_io(struct event_counter* counter, const struct iovec64* vectors, unsigned count, uint64_t total, bool write, bool nonblock);
struct descriptor_table;
struct descriptor_table* fd_table_current(void);
struct descriptor_table* fd_table_new(bool standard);
struct descriptor_table* fd_table_clone(struct descriptor_table* source, bool share);
void fd_table_activate(struct descriptor_table* table);
void fd_table_release(struct descriptor_table* table);
void fd_close_exec(void);
struct unix_socket;
/* The caller's descriptor. Inside a system call the description stays until the call has returned, also when another thread
 * closes the descriptor meanwhile (Linux fdget); what outlives the call needs its own fd_pin/fd_reference. */
struct open_file* fd_lookup(uint64_t fd);
struct open_file* fd_peek(uint64_t fd);   /* the lookup alone: good until the caller sleeps (loops over many descriptors) */
struct call_files { struct open_file *few[6], **more; uint32_t count, room; };   /* what the running call looked up (kernel.c) */
struct call_files* task_call_files(void);
void fd_call_end(unsigned mark);          /* let go of what was looked up since `mark` (0: everything) */
void fd_reference(struct open_file* description);
void fd_release(struct open_file* description);
void fd_pin(struct open_file* description);
void fd_unpin(struct open_file* description);
void fd_mark(struct open_file* description);
int fd_install(struct open_file* description, int minimum, bool close_exec);
int fd_close(uint64_t fd);
int fd_create_socket(struct unix_socket* socket, uint64_t flags);
struct unix_socket* fd_socket(uint64_t fd, uint64_t* flags);
int64_t ipc_call(struct registers* r);
int64_t ipc_socket_call(struct unix_socket* socket, uint64_t status_flags, struct registers* registers);
int64_t ipc_read(struct unix_socket* socket, uint64_t address, uint64_t count, uint64_t flags);
int64_t ipc_write(struct unix_socket* socket, uint64_t address, uint64_t count, uint64_t flags);
int64_t ipc_vectors(struct unix_socket* socket, const struct iovec64* vectors, unsigned count, uint64_t total, bool write, uint64_t flags);
void ipc_close(struct unix_socket* socket);
void ipc_mark(struct unix_socket* socket);
void ipc_discard(struct unix_socket* socket);
unsigned ipc_live_pairs(void);
void ipc_path_unlinked(uint64_t inode);
int unix_path_inode(const char* path, bool create, uint64_t* inode);
uint32_t ipc_ready(struct unix_socket* socket);
int ipc_socket_type(const struct unix_socket* socket);
int fd_socket_type(struct open_file* description);   /* kernel.c: SOCK_STREAM 1, SOCK_DGRAM 2, SOCK_SEQPACKET 5...; 0: another kind of file */
int64_t ipc_available(struct unix_socket* socket);

struct signal_state;
struct signal_state* signals_current(void);
struct signal_state* signals_create(struct signal_state* source, bool share_handlers);
struct signal_state* signals_exec(struct signal_state* source);
void signals_take(struct signal_state* state, struct signal_state* source);   /* exec: the signals pending in the old state */
bool signals_share_pending(struct signal_state* state, struct signal_state* source);
void signals_disable_altstack(struct signal_state* state);
bool signals_masked(struct signal_state* state, unsigned number);
bool signals_has_handler(struct signal_state* state, unsigned number);
bool task_init_ignores(uint64_t number);                                     /* process.c: the calling thread is an init without a handler for it */
bool task_is_init(void);                                                     /* process.c: the calling process is the init of its pid namespace */
void signals_activate(struct signal_state* state);
void signals_destroy(struct signal_state* state);
void signals_selftest(void);
int signals_enqueue(struct signal_state* state, uint64_t number, int code, uint32_t sender, uint32_t uid, int status, bool group);
bool signals_interrupt_pending(void);
bool signals_reap_children(struct signal_state* state);
bool signals_should_restart(bool trapped);
int signals_wait_mask(uint64_t address, uint64_t size);
int signal_action(uint64_t number, uint64_t action, uint64_t old, uint64_t size);
int signal_mask_change(uint64_t how, uint64_t set, uint64_t old, uint64_t size);
int signal_pending_mask(uint64_t address, uint64_t size);
int signal_altstack(uint64_t address, uint64_t old, uint64_t rsp);
int signal_send(int64_t pid, uint64_t number, int code);
struct registers* signal_dispatch(struct registers* r); struct registers* signal_dispatch_restart(struct registers* r, unsigned again);
struct registers* signal_fault(struct registers* r, unsigned number, int code, uint64_t address);
struct registers* signal_return(struct registers* r);

/* ---- Application platform (apps agent): generic descriptor objects, terminals, job control, inotify ---- */
/* FD_OBJECT descriptions delegate to an operations table (pty.c, inotify.c). */
struct object_operations {
    int64_t (*io)(void* object, const struct iovec64* vectors, unsigned count, uint64_t total, bool write, uint64_t flags);
    int (*ioctl)(void* object, uint64_t command, uint64_t argument, uint64_t flags);
    uint32_t (*ready)(void* object);
    void* (*source)(void* object);
    void (*release)(void* object);
    void (*stat)(void* object, struct linux_stat* stat);
};
int fd_create_object(const struct object_operations* operations, void* object, uint64_t flags, const char* path);
void* fd_object(struct open_file* description, const struct object_operations* operations);
struct terminal;
#define DEVICE_PTMX 0x10000U   /* /dev/ptmx */
#define DEVICE_TTY 0x10001U    /* /dev/tty: the caller's controlling terminal */
#define DEVICE_PTS 0x10100U    /* /dev/pts/N = DEVICE_PTS + N */
int pty_lookup(const char* name);
bool pty_operations(const struct object_operations* operations);   /* a terminal side (blockio.c: I/O-free) */
bool device_io_free(unsigned device); bool device_ioctl_io_free(unsigned device, uint32_t command);   /* device.c, for blockio.c */
void pty_device_stat(unsigned device, struct linux_stat* stat);
int pty_directory(uint64_t position, struct directory_item* item);
int pty_open_device(unsigned device, uint64_t flags);
/* Kernel log: /dev/kmsg and syslog(2) (kmsg.c) */
void kmsg_putc(char c);
void kmsg_init(void);
void kmsg_clock_start(void);
void kmsg_poll(void);
bool kmsg_path(const char* path);
int kmsg_open(uint64_t flags);
int64_t kmsg_syslog(uint64_t type, uint64_t buffer, uint64_t length);
/* Settable/slewed CLOCK_REALTIME (timekeeping.c) */
uint64_t timekeeping_realtime(uint64_t monotonic_ns);
void timekeeping_init(uint64_t epoch_seconds);
void timekeeping_resume(uint64_t monotonic_ns, uint64_t slept_ns);   /* after system sleep (pm.c) */
void timekeeping_vdso(uint64_t* fields);
void timekeeping_poll(void);
int64_t timekeeping_call(struct registers* r);
/* Host/domain name (uts.c) */
const char* uts_hostname(void);
const char* uts_domainname(void);
int64_t uts_call(struct registers* r);
/* A/B core update slots: the booted slot's init, /proc/cmdline (bootslot.c) */
const char* boot_cmdline(void);
const char* boot_slot_init(char* out, unsigned size);
#define DEVICE_SHM 0x1000000U  /* /dev/shm/<name> = DEVICE_SHM + entry id (shmfs.c) */
bool shm_path(const char* path);
int shm_lookup(const char* name);
void shm_device_stat(unsigned device, struct linux_stat* stat);
int shm_directory(uint64_t position, struct directory_item* item);
int shm_open_path(const char* path, uint64_t flags, uint32_t mode, uint32_t umask);
int shm_unlink_path(const char* path);
int shm_rename_path(const char* from, const char* to, bool no_replace);
int shm_link_path(const char* from, const char* to);   /* link(2) within /dev/shm (sem_open) */
int shm_truncate_path(const char* path, uint64_t size);
int shm_chmod_path(const char* path, uint32_t mode);
int fd_create_memory(struct memory_file* memory, const char* path, uint64_t flags);
void terminal_session_exit(struct terminal* terminal);
struct terminal* task_terminal(void);
void task_set_terminal(struct terminal* terminal);
void task_terminal_forget(struct terminal* terminal, uint32_t session);
bool task_session_leader(void);
uint32_t task_session_id(void);
uint32_t task_group_id(void);
bool task_group_exists(uint32_t group, uint32_t session);
bool task_group_orphaned(uint32_t group);
int task_signal_group(uint32_t group, unsigned number);
int task_signal_process(uint32_t pid, unsigned number);
bool task_handles_signal(uint32_t pid, unsigned number);
void task_stop(unsigned number);
void task_stop_point(void);
int64_t task_rusage(int64_t who, uint64_t address);
int64_t task_times(uint64_t address);
void signals_discard(struct signal_state* state, uint64_t mask);
void signals_discard_thread(struct signal_state* state, uint64_t mask);   /* the thread's own queue only */
bool signals_ignored(struct signal_state* state, unsigned number);
bool signals_nocldstop(struct signal_state* state);
bool signals_stop_pending(bool trapped);
uint64_t space_resident_pages(struct address_space* space);
uint64_t space_read(struct address_space* space, uint64_t address, void* output, uint64_t count);
uint64_t space_next_page(struct address_space* space, uint64_t at, uint64_t end);   /* core files: the next page with contents */
bool space_dump_skips(struct address_space* space, uint64_t address);
struct open_file* kernel_core_create(const char* name);   /* core files: a new file of the caller, pinned; or NULL */
int disk_may_link(const fat32_file_t* file);              /* vfs.c: fs.protected_hardlinks: 0 or -EPERM */
void space_arguments(struct address_space* space, uint64_t range[4]);
void space_auxv(struct address_space* space, uint64_t range[2]);   /* app3b: /proc/PID/auxv */
uint64_t space_virtual_bytes(struct address_space* space, uint64_t* stack, uint64_t* data);
uint64_t space_locked_bytes(struct address_space* space);   /* mlocked bytes (VmLck) */
struct map_cursor { struct vm_area* area; uint64_t end, yields; };   /* all zero: before the first mapping */
int space_map_line(struct address_space* space, struct map_cursor* at, char* line, unsigned capacity);   /* the next one as a line of /proc/PID/maps; 0: no more */
struct task_info {
    uint32_t pid, tid, ppid, group, session, threads, uid[4], gid[4];
    char state, name[16]; int nice, oom_score_adj; unsigned processor;
    uint64_t cpu_ns, start_ns, faults, child_faults, child_cpu_ns, voluntary, involuntary;
    struct address_space* space; struct terminal* terminal;
    uint32_t tracer;   /* app3b: the tracer's process (kernel pid; 0 untraced) - /proc status TracerPid */
};
bool task_info(uint32_t tid, bool thread, struct task_info* info);
/* /proc/PID/task/TID/kstack (kernel option debug.kstack): where a task sleeps in the kernel */
#define TASK_TRACE_FRAMES 40
struct task_trace {
    char state; bool on_cpu, io_free, uninterruptible, stopped, futex_waiting, traced_stop, timed; uint8_t cpu;
    uint64_t channel, deadline, now, futex_word, switched_ns;
    uint64_t user_rax, user_rdi, user_rsi, user_rdx, user_rip, user_vector;
    uint64_t frames[TASK_TRACE_FRAMES]; unsigned count;
};
bool task_trace(uint32_t tid, struct task_trace* trace);
bool task_zombie_process(uint32_t pid);                  /* kabi3: exited, not yet reaped (/proc/PID state Z) */
bool task_zombie_info(uint32_t pid, struct task_info* info);   /* kabi3: its /proc/PID/stat|status fields */
bool procext_task_zombie(unsigned index);                /* kabi3: per-process files a zombie keeps */
int task_set_oom_score(uint32_t tid, int value);
void task_cpu_usage(uint64_t busy[MAX_CPUS], unsigned* running, unsigned* total);
int procext_global(const char* path);
bool procext_global_directory(unsigned index);
const char* procext_global_path(unsigned index, unsigned* length);
int procext_global_child(int parent, uint64_t position, char* name, bool* directory, unsigned* index);
int procext_task(const char* name);
const char* procext_task_name(unsigned index);
uint32_t procext_mode(bool task, unsigned index);
bool procext_namespace_limit(unsigned index);                                  /* sys/user: the file of a user namespace */
int64_t procext_read(bool task, unsigned index, uint32_t tid, bool thread, uint64_t address, uint64_t count, uint64_t offset);
int64_t procext_write(unsigned index, uint32_t tid, uint64_t address, uint64_t count);
/* /proc/sys/net (netproc.c): procext node ids from NETPROC_BASE */
#define NETPROC_BASE 0x01000000U
int netproc_lookup(const char* path);
bool netproc_directory(unsigned id);
bool netproc_path(unsigned id, char* out);
int netproc_child(unsigned id, uint64_t position, char* name, bool* directory, unsigned* child);
uint32_t netproc_mode(unsigned id);
int64_t netproc_read(unsigned id, uint64_t address, uint64_t count, uint64_t offset);
int64_t netproc_write(unsigned id, uint64_t address, uint64_t count);
int64_t procext_write_global(unsigned index, uint64_t address, uint64_t count); /* /proc/sys/vm (reclaim.c) */
uint32_t terminal_device(struct terminal* terminal, uint32_t* foreground);
/* inotify.c: kernel file operations report events on canonical paths. */
#define IN_ACCESS 0x1U
#define IN_MODIFY 0x2U
#define IN_ATTRIB 0x4U
#define IN_CLOSE_WRITE 0x8U
#define IN_CLOSE_NOWRITE 0x10U
#define IN_OPEN 0x20U
#define IN_MOVED_FROM 0x40U
#define IN_MOVED_TO 0x80U
#define IN_CREATE 0x100U
#define IN_DELETE 0x200U
#define IN_DELETE_SELF 0x400U
#define IN_MOVE_SELF 0x800U
extern unsigned inotify_watches;
void inotify_event(const char* path, const fat32_file_t* file, uint32_t mask, uint32_t cookie);
void inotify_device_event(uint64_t device, uint64_t inode, uint32_t mask, const char* name);   /* a devfs folder's child came or went */
uint64_t hwnode_changed_ns(void);    /* hwnode.c: realtime of the last hot-plug node change (the device folders' mtime) */
uint32_t inotify_cookie(void);
int64_t inotify_call(struct registers* registers);
/* fsext.c: statx, links, permissions, ownership, preallocation, in-kernel copies, file handles. */
int64_t fsext_call(struct registers* registers);
int native_path_resolve(uint64_t directory, uint64_t address, bool follow, char* path, struct open_file** bound);
int native_path_stat(const char* path, struct open_file* bound, bool follow, struct linux_stat* stat);
bool native_path_private(const char* path);
int64_t fd_transfer(struct open_file* description, uint64_t buffer, uint64_t count, uint64_t offset, bool positional, bool write);
bool fd_positional(struct open_file* description);   /* kabi3: pread/pwrite capable (else ESPIPE) */
int native_path_canonical(uint64_t directory, char* path, bool follow, struct open_file** bound);
bool native_parent_writable(const char* path);
bool native_path_writable(const char* path);
struct regular_view { struct memory_file* memory; const char* path; uint64_t* position; uint64_t flags; };
int fd_regular(struct open_file* description, struct regular_view* view); /* 1 FAT file, 2 memory file, 3 directory, 0 other */
int fd_resize(struct open_file* description, uint64_t size);
uint64_t native_scratch_map(uint64_t bytes);
void native_scratch_unmap(uint64_t address, uint64_t bytes);
int memory_file_punch(struct memory_file* file, uint64_t offset, uint64_t length);
void memory_file_unmap_page(struct memory_file* file, uint64_t index, uint64_t frame);
void memory_file_invalidate_range(struct memory_file* file, uint64_t first, uint64_t last); /* unmap pages [first, last) */
/* ---- Linux ABI completeness (kabi, wave 2): small-object slab, POSIX timers + timerfd, signalfd, pidfd/clone3 ---- */
struct kslab_page;
struct kslab { unsigned size, pages; uint64_t objects; struct kslab_page* partial; };   /* kslab.c: size-byte slots in pages */
void* kslab_alloc(struct kslab* slab);          /* zeroed object, NULL without memory */
void kslab_free(struct kslab* slab, void* object);
uint64_t cgroup_hierarchy_pages(void);          /* cgroup.c: pages of the cgroups themselves (they outlive their creator) */
void* kalloc(uint64_t bytes);                    /* zeroed; size classes up to 2016 bytes, else the arena */
void kfree(void* object, uint64_t bytes);       /* the size given to kalloc */
/* abi3b (wave 3b) kpath.c: FAT32_PATH_MAX (4096, Linux PATH_MAX) path buffers off the kernel stack. KPATH(name, failure)
 * declares `char* name` = an empty buffer of FAT32_PATH_MAX bytes, released at scope exit (sizeof(name) is a pointer's:
 * use FAT32_PATH_MAX); without memory the function returns `failure` (nothing for a void function: KPATH(name, );).
 * KPATH_TRY(name): the same buffer, but the function itself handles NULL. KPATH_VIEW(name, failure): the buffer of
 * mount_virtual_path, NULL while the caller's mount namespace has no virtual mounts (nothing is translated then).
 * kstr: immutable reference-counted strings (NULL = ""). */
void kpath_init(void);
char* kpath_alloc(void);                         /* NULL without memory */
void kpath_free(char* buffer);
void kpath_cleanup(char** buffer);
bool mount_virtual_active(void);                 /* mount.c: the caller's mount namespace has mounts of proc, sysfs or devtmpfs */
#define KPATH_TRY(name) char* name __attribute__((cleanup(kpath_cleanup))) = kpath_alloc()
#define KPATH(name, failure) KPATH_TRY(name); if (!name) return failure
#define KPATH_VIEW(name, failure) bool name##_needed = mount_virtual_active(); \
    char* name __attribute__((cleanup(kpath_cleanup))) = name##_needed ? kpath_alloc() : NULL; if (name##_needed && !name) return failure
struct kstr;
struct kstr* kstr_new(const char* text);
struct kstr* kstr_get(struct kstr* s);
void kstr_put(struct kstr* s);
const char* kstr_text(const struct kstr* s);
/* signal.c additions */
int signals_enqueue_info(struct signal_state* state, const void* siginfo, bool group, void* timer);   /* 0, 1 ignored, -errno */
int signals_dequeue(uint64_t mask, void* siginfo);           /* the caller's lowest pending signal of mask (0: none) */
bool signals_pending_set(struct signal_state* state, uint64_t mask);
bool signals_unqueue_timer(struct signal_state* state, void* timer);
void signals_reset_handlers(struct signal_state* state);     /* CLONE_CLEAR_SIGHAND */
/* posix_timers.c */
bool posix_timer_unqueued(void* timer, void* siginfo);       /* signal.c: a timer's queued signal left its queue */
void posix_timers_expire(uint64_t now);                      /* process.c trap64: due timers (big lock) */
void posix_timers_exit(uint32_t pid);
void posix_timers_exec(uint32_t pid);
void posix_clock_was_set(void);                              /* timekeeping.c: CLOCK_REALTIME stepped / resume */
bool posix_timer_operations(const struct object_operations* operations);   /* a timerfd (blockio.c: I/O-free) */
int64_t posix_timer_call(struct registers* r);               /* timer_create .. timer_delete, timerfd_* */
int64_t posix_itimer_cpu(uint64_t call, uint64_t which, uint64_t value, uint64_t old);   /* ITIMER_VIRTUAL/PROF */
bool posix_cpu_clock(int32_t clock, uint64_t* value);        /* clock ids < 0: CPU clocks of threads/processes */
unsigned posix_timer_objects(void);
/* signalfd.c */
void signalfd_queued(struct signal_state* state, unsigned number);   /* signal.c: a signal was queued for `state` */
int64_t signalfd_syscall(struct registers* r);               /* signalfd(4), rt_sigtimedwait, rt_sig(tg)queueinfo */
int sigpending_charge(struct signal_state* state, unsigned number, int code, uint32_t* charged);   /* 0, 1 no info, -11 */
bool sigpending_charge_current(uint32_t* charged);           /* a POSIX timer's preallocated signal */
void sigpending_uncharge(uint32_t charged);
uint32_t sigpending_count(uint32_t uid);
/* pidfd.c */
struct cgroup;
struct clone3_request { struct registers* frame; uint64_t pidfd; bool clear_sighand; struct cgroup* cgroup; };   /* cgroup: CLONE_INTO_CGROUP */
struct proc_handle* kernel_file_proc(struct open_file* description);   /* kernel.c: an FD_PROC description's handle */
/* cont3: mount namespaces (mount.c; filesystem_state.mntns, NULL = initial) and UTS namespaces (uts.c) */
struct mnt_namespace; struct uts_ns;
struct mnt_namespace* filesystem_mntns(struct filesystem_state* state);   /* NULL state: the active one */
void filesystem_set_mntns(struct filesystem_state* state, struct mnt_namespace* ns);
struct mnt_namespace* mntns_copy(struct mnt_namespace* from, struct user_namespace* owner, int* error);
struct mnt_namespace* mntns_get(struct mnt_namespace* ns);
void mntns_put(struct mnt_namespace* ns);
bool mntns_chrooted(void);   /* the caller's root is not its mount namespace's root */
struct uts_ns* uts_ns_new(struct uts_ns* from, int* error);
struct uts_ns* uts_ns_get(struct uts_ns* ns);
void uts_ns_put(struct uts_ns* ns);
const char* mount_virtual_path(const char* path, char* buffer);   /* mount.c: a path inside proc/sys/dev views -> the kernel path (KPATH_VIEW) */
const char* mount_virtual_head(const char* path, char* buffer, unsigned size);   /* the same cut to size - 1 characters: what a name starts with, without a page */
const char* mount_source_head(const char* path, char* buffer, unsigned size);   /* mount.c: the place on the root filesystem of a path below a bind of a root directory (its first size - 1 characters), else path */
void kernel_fat_owner(const char* path, fat32_file_t* file);   /* kernel.c: owner and mode the FAT32 root's access rules give a file (overlay.c) */
int mount_root_name(char* path);   /* mount.c: a new name below a bind of a root directory -> its place on the root filesystem */
bool mount_virtual_nodev(const char* path);                       /* mount.c: the view covering path is nodev */
bool mount_path_readonly(const char* path);                       /* mount.c: a read-only mount (or bind) covers path */
#define MOUNT_NOSUID 2ULL
#define MOUNT_NOEXEC 8ULL
uint64_t mount_path_flags(const char* path);                      /* mount.c: the MS_* flags of the mount path is reached through (a bind has its own) */
bool cgroupfs_path(const char* path);
struct cgroup* proc_cgroup_directory(struct proc_handle* handle);      /* proc.c: an open cgroup2 directory */
int64_t pidfd_call(struct registers* r);                     /* pidfd_open/send_signal/getfd, clone3, waitid(P_PIDFD) */
void pidfd_process_changed(struct pid_identity* identity);   /* process.c: exited / reaped */
int pidfd_clone_install(struct pid_identity* identity, uint64_t address);   /* process.c: CLONE_PIDFD */
/* kabi.c */
int64_t kabi_call(struct registers* r);                      /* quotactl, quotactl_fd, getcpu, rseq */
uint16_t kabi_narrow(struct registers* r, uint64_t saved[6]);   /* native_dispatch: the 32-bit arguments of call r->rax */
void kabi_restore(struct registers* r, uint16_t mask, const uint64_t saved[6]);
/* timekeeping.c */
int32_t timekeeping_tai_seconds(void);
/* process.c helpers (big lock held) */
void task_timer_deadline(uint64_t deadline);                 /* the timer interrupt's expiry pass runs by then */
uint64_t task_rlimit_soft(unsigned resource);
uint32_t task_live_thread(uint32_t pid);
struct signal_state* task_signal_target(uint32_t pid, uint32_t tid);
int task_queue_info(uint32_t pid, uint32_t tid, const void* siginfo, void* cookie);
bool task_cpu_clock(uint32_t id, bool thread, uint64_t* ns);
int task_pidfd_state(uint32_t pid);                          /* 0 running, 1 exited, 2 reaped */
bool task_attach_allowed(uint32_t tid);
int64_t task_clone3(const struct clone3_request* request, struct registers* arguments);
int task_signal_info(int64_t pid, int32_t tid, const void* siginfo);
int task_waitid_found(void);
bool task_signal_owner(struct signal_state* state, uint32_t* uid, uint64_t* limit);   /* RLIMIT_SIGPENDING */
/* sysvipc.c: System V semaphores, message queues, shared memory */
int64_t sysvipc_call(struct registers* r);
void sysvipc_exit(uint32_t pid);                            /* process.c: SEM_UNDO, shm_rmid_forced */
void sysvipc_namespace_gone(uint32_t slot);                 /* namespaces.c: an IPC namespace went away */
uint32_t sysvipc_proc_mode(const char* name);               /* procext.c: /proc/sysvipc, /proc/sys/kernel IPC sysctls (0: not ours) */
int sysvipc_proc_text(const char* name, char* out, unsigned capacity);
int64_t sysvipc_sysctl_write(const char* name, const char* value);
unsigned sysvipc_objects(void);
/* landlock.c */
struct landlock_domain;
extern unsigned landlock_users;                             /* credentials with a domain (native_dispatch fast path) */
int64_t landlock_call(struct registers* r);                 /* landlock_create_ruleset, _add_rule, _restrict_self */
int64_t landlock_check(struct registers* r);                /* native_dispatch, for calls without a path: 0 or -EACCES/-EPERM */
/* Asked by every operation with the path it has resolved, right after that: 0 or the call's error */
int landlock_open(const char* path, struct open_file* bound, uint64_t flags);
int landlock_make(const char* path, uint32_t mode);
int landlock_remove(const char* path, bool directory);
int landlock_refer(const char* from, struct open_file* bound, const char* to, bool removable, bool exchange);
int landlock_truncate(const char* path, struct open_file* bound);
int landlock_execute(const char* path, struct open_file* bound);
int landlock_net(uint16_t port, bool connect);
int landlock_core_check(const char* path, bool replaces);   /* the caller's core file: 0 or -EACCES */
void landlock_retain(struct landlock_domain* domain);       /* credentials.c: a copy of credentials keeps the sandbox */
void landlock_release(struct landlock_domain* domain);
struct landlock_domain* credentials_landlock(const struct credentials* credentials);
void credentials_set_landlock(struct credentials* credentials, struct landlock_domain* domain);
bool landlock_ptrace_allowed(const struct credentials* tracer, const struct credentials* tracee);
int64_t mountapi_call(struct registers* r);                 /* mountapi.c: fsopen .. mount_setattr */
void space_exit_mappings(void);                             /* kernel.c: exit_mm (process.c terminate) */
int64_t kabi_pdeath_set(uint64_t number);                   /* kabi.c: PR_SET_PDEATHSIG / PR_GET_PDEATHSIG */
int64_t kabi_pdeath_get(uint64_t address);
unsigned task_pdeath(void);                               /* process.c: the caller's, 0 none */
void task_set_pdeath(unsigned number);
/* ---- kabi3 (wave 3): io_uring, rseq, POSIX message queues, statmount/listmount, openat2, splice/tee ---- */
#define IOURING_SYSCALL_VECTOR 0x1F0U     /* native_dispatch: a request issued as its system call (no seccomp, no signal delivery) */
#define IOURING_FIXED_FD 0x7FFFFF00U      /* file_get: the file of the io_uring request in progress (+1: its second file) */
struct poll_hook { struct poll_hook *s_next, *s_prev; void* source; void* channel; unsigned s_bucket; bool linked; uint32_t fired; void (*notify)(struct poll_hook* hook); };
void event_hook_add(struct poll_hook* hook, void* source, void* channel);   /* event.c: wake `channel` (and count) on changes */
void event_hook_remove(struct poll_hook* hook);
/* event.c: what a (kernel, real) uid holds of kernel objects no resource limit covers: epoll watches (count), io_uring memory (bytes) */
enum { USER_WATCHES, USER_RINGS, USER_KINDS };
bool object_charge(uint32_t uid, unsigned kind, uint64_t amount, uint64_t limit);   /* false: over the limit, nothing charged */
void object_uncharge(uint32_t uid, unsigned kind, uint64_t amount);
bool signalfd_descriptor(struct open_file* description);                    /* signalfd.c */
void counter_signal(struct event_counter* counter);                         /* event.c: eventfd += 1 */
struct event_counter* fd_counter(struct open_file* description);           /* kernel.c: an eventfd's counter, else NULL */
uint64_t fd_flags_exchange(struct open_file* description, uint64_t flags); /* kernel.c: set the status flags, the old ones */
int kernel_open_path(char* path, uint64_t flags, uint64_t mode);   /* kernel.c: open(2) of the kernel's own absolute path; -EAGAIN: a part of it has become a symbolic link */
int kernel_openat2(uint64_t directory, uint64_t path_address, uint64_t flags, uint64_t mode, uint32_t resolve);   /* kernel.c: openat(2) under openat2's RESOLVE_* rules */
int64_t iouring_call(struct registers* r);                                  /* iouring.c: io_uring_setup/enter/register */
struct open_file** task_fixed_files(void);                                  /* process.c: of the calling thread */
int64_t inner_call(uint64_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f);   /* a system call for a request (iouring.c, aio.c) */
struct open_file* iouring_fixed_file(uint64_t fd);
struct memory_file* iouring_mapping(struct open_file* description, uint64_t* offset, uint64_t length);
bool iouring_descriptor(struct open_file* description);
bool fd_nowait_capable(struct open_file* description);
void iouring_task_exec(uint32_t tid, uint32_t pid);
void iouring_task_exit(uint32_t tid, uint32_t pid, bool last_user);         /* process.c: thread exit; exit/exec of the process */
unsigned iouring_objects(void);
extern int iouring_disabled; extern int64_t iouring_group;                  /* kernel.io_uring_disabled / io_uring_group */
int task_io_worker(void (*entry)(void*), void* argument, const char* name, bool limited); /* process.c: a kernel-only thread of the caller's process (limited: by RLIMIT_NPROC) */
void task_io_worker_zap(uint32_t tid);                                      /* ... ends it (its waits return -EINTR) */
struct credentials* task_credentials_exchange(struct credentials* credentials);
void task_sched_yield(void);
bool credentials_in_group(struct credentials* c, uint32_t gid, bool real);
struct task_rseq { uint64_t area; uint32_t len, sig; bool event; };
struct task_rseq* task_rseq_state(void);                                    /* process.c: the caller's rseq registration */
struct registers* rseq_user_return(struct registers* r);                     /* kabi3.c: cpu_id update / abort before ring 3 */
void rseq_signal_deliver(struct registers* r);                               /* signal.c: before a handler frame is built */
int64_t kabi3_call(struct registers* r);                                     /* kabi3.c: rseq, openat2, splice/tee/vmsplice, statmount/listmount */
int64_t kabi3_splice(uint64_t in, int64_t off_in, uint64_t out, int64_t off_out, uint64_t length, uint32_t flags);
int64_t kabi3_tee(uint64_t in, uint64_t out, uint64_t length, uint32_t flags);
uint32_t kabi3_proc_mode(const char* name);                                  /* sysvipc.c hooks: kernel.io_uring_*, fs.mqueue.* */
int kabi3_proc_text(const char* name, char* out, unsigned capacity);
int64_t kabi3_sysctl_write(const char* name, const char* value);
struct pipe_end* fd_pipe(struct open_file* description);                    /* kernel.c: a pipe's end, else NULL */
int64_t pipe_splice(struct pipe_end* in, struct pipe_end* out, uint64_t length, bool nonblock, bool tee);   /* pipe.c */
int64_t pipe_peek_user(struct pipe_end* end, uint64_t address, uint64_t count);   /* pipe.c: copy without consuming */
void pipe_consume(struct pipe_end* end, uint64_t count);
unsigned pipe_room(struct pipe_end* end);
bool pipe_busy(struct pipe_end* end); void pipe_hold(struct pipe_end* end, bool on);   /* pipe.c: another thread's splice has this end; take it or give it back */
int64_t mqueue_call(struct registers* r);                                    /* mqueue.c: mq_open .. mq_getsetattr */
bool mqueue_path(const char* path);                                          /* /dev/mqueue/<name> */
int mqueue_lookup(const char* name);
int mqueue_open_path(const char* path, uint64_t flags, uint32_t mode, uint32_t umask);
int mqueue_unlink_path(const char* path);
void mqueue_device_stat(unsigned device, struct linux_stat* stat);
int mqueue_directory(uint64_t position, struct directory_item* item);
void mqueue_namespace_gone(uint32_t slot);
void mqueue_process_gone(uint32_t pid);                                      /* process.c: the end of a process or its exec drops its mq_notify registrations; can sleep */
unsigned mqueue_objects(void);
uint32_t mqueue_proc_mode(const char* name);                                 /* /proc/sys/fs/mqueue */
int mqueue_proc_text(const char* name, char* out, unsigned capacity);
int64_t mqueue_sysctl_write(const char* name, const char* text);
int netlink_send_raw(struct open_file* description, const void* data, unsigned size);   /* netlink.c */
int64_t kabi3x_call(struct registers* r);                                   /* kabi3x.c: the ENOSYS audit's calls */
bool device_seekable(unsigned device);                                      /* device.c: /dev/null, zero, random, urandom take pread/pwrite */
void kabi3_handle_note(uint64_t inode, uint64_t dev, const char* path);     /* fsext.c name_to_handle_at -> open_by_handle_at */
void kabi3_task_exit(uint32_t tid, bool last_user);                         /* kabi3x.c: robust futex lists */
int64_t aio_call(struct registers* r);                                      /* aio.c: io_setup .. io_pgetevents */
void aio_exit(uint32_t pid);                                                /* aio.c: exit/exec drop the process's contexts */
unsigned aio_objects(void);
#define DEVICE_MQUEUE 0x1800000U   /* /dev/mqueue/<name> = DEVICE_MQUEUE + queue id (mqueue.c) */
#endif
