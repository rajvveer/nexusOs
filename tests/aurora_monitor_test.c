/* Exercise the exact /proc layouts emitted by procext.c and reclaim.c. */
#undef NDEBUG
#include <assert.h>
#include <fcntl.h>
#ifndef O_CLOEXEC
#define O_CLOEXEC 0      /* the build machine */
#endif
#include "../arch/x86_64/aurora_monitor.h"
int main(void){
    struct mon_cpu cpu;
    assert(mon_parse_cpu("cpu  105 0 0 295 0 0 0 0 0 0\ncpu0 55 0 0 145 0", &cpu));
    assert(cpu.total==400&&cpu.busy==105);
    assert(mon_parse_cpu("cpu  100 4 16 120 10 8 5 2 10 0", &cpu));
    assert(cpu.total==265&&cpu.busy==135);
    assert(!mon_parse_cpu("cpu0 100 33 13 99",&cpu));
    uint64_t used,total;
    assert(mon_parse_memory("MemTotal:  4096000 kB\nMemFree: 2000000 kB\nMemAvailable:  3072000 kB\n",&used,&total));
    assert(used==1024000&&total==4096000&&mon_percent(used,total)==250);
    assert(!mon_parse_memory("MemTotal: 4096 kB\n",&used,&total));
    assert(!mon_parse_memory("MemTotal: 2048 kB\nMemAvailable: 4096 kB\n",&used,&total));
    struct mon_process row={0};
    const char *stat="152 (a) b (c)) R 1 150 150 0 -1 4194304 2 3 0 0 77 11 300 8 20 -5 3 0 155 10485760 257 18446744073709551615\n";
    assert(mon_parse_process(stat,&row));
    assert(row.pid==152&&row.state=='R'&&!strcmp(row.name,"a) b (c)"));
    assert(row.kib==1028&&row.ticks==88&&row.start==155&&row.threads==3);
    struct mon_process last=row;last.ticks=80;
    assert(mon_usage(&row,&last,800)==10&&mon_usage(&row,&last,0)==-1);
    last.start=22;assert(mon_usage(&row,&last,800)==-1);
    assert(mon_usage(&row,NULL,800)==-1);
    assert(!mon_parse_process("52 (missing) S 1 2 3 4 5",&row));
    assert(!mon_parse_process("52 (unfinished",&row));
    puts("Aurora monitor tests passed: CPU, memory, process parsing, PID reuse, malformed records");
    return 0;
}
