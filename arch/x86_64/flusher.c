/* The write-back thread (perf3, wave 3; Linux's flusher threads). The boot CPU's scheduler pass decides when dirty
 * file pages are due (native_writeback_poll: 20 ms while idle, 250 ms while busy) but no longer writes them itself:
 * that pass has no task, so its disk waits polled the controller with the big kernel lock held - every other CPU's
 * kernel entry stalled behind a write-back burst and its device cache flush (perf3 measured 30-450 ms holds while Chrome
 * wrote its profile). This kernel thread does the same bounded write-back in task context, where a disk wait sleeps
 * without the big lock (blockio.c), and sleeps without a timer between kicks (an idle machine never wakes for it).
 * A kick that races the thread going to sleep is never lost (task_kernel_sleep_unless checks `requested` under the
 * scheduler lock); while pages stay dirty the pass's 20 ms deadline (native_polls_next_event) kicks again anyway. */
#include "native.h"
#include "swap.h"
#include "boot_info.h"
#include "../../kernel/vga.h"

bool task_kernel_thread(void (*entry)(void), const char* name);   /* process.c */
void task_kernel_sleep_unless(void* channel, uint64_t deadline, volatile int* pending);
void block_io_barrier(void);                                      /* blockio.c */

static int channel;
static volatile int requested;      /* 0 nothing, 1 a busy-system pass, 2 an idle pass (larger batch, younger pages) */
static volatile bool running, sleeping;
static uint64_t passes;

static void flusher_main(void) {
    for (;;) {
        __atomic_store_n(&sleeping, true, __ATOMIC_SEQ_CST);   /* (store-load ordered against flusher_kick's) */
        task_kernel_sleep_unless(&channel, 0, &requested);
        sleeping = false;
        int mode = __atomic_exchange_n(&requested, 0, __ATOMIC_ACQ_REL);
        if (!mode) continue;
        kernel_lock_acquire();
        block_io_barrier();   /* not inside another task's disk sequence */
        if (memory_file_dirty_files()) memory_file_writeback(false, mode == 2 ? 200000000ULL : 3000000000ULL, mode == 2 ? 512 * 1024 : 256 * 1024);
        passes++;
        kernel_lock_release();
    }
}
/* Boot CPU pass (big lock held): ask the thread for one pass. False: no thread (the caller writes back itself). */
bool flusher_kick(int mode) {
    if (!running) return false;
    int previous = __atomic_load_n(&requested, __ATOMIC_ACQUIRE);
    if (mode > previous) __atomic_store_n(&requested, mode, __ATOMIC_SEQ_CST);   /* ordered before the load of sleeping */
    if (__atomic_load_n(&sleeping, __ATOMIC_SEQ_CST)) task_wake_channel(&channel);
    return true;
}
uint64_t flusher_passes(void) { return passes; }
void flusher_init(void) {
    if (boot_option("writeback.inline")) { vga_print("[64] WRITEBACK in the boot CPU's pass (writeback.inline)\n"); return; }
    running = task_kernel_thread(flusher_main, "flush-0");
    if (!running) vga_print("[64] WRITEBACK no memory for the flusher thread: write-back stays in the boot CPU's pass\n");
}
