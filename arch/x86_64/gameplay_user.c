/* nexus-game-tool: guest helper of the real-games tests (tests/test_wine_games.py builds and stages it).
 *
 *   nexus-game-tool frames           Aurora's control command "frames" as it is (aurora_games.c)
 *   nexus-game-tool fps SECONDS      two readings SECONDS apart: "[64] GAME FPS pid=P fps=F frames=N size=WxH" for every
 *                                    client that presented a frame in between, then "[64] GAME FPS best pid=P fps=F"
 *   nexus-game-tool wait-frames N SECONDS   wait until some client presented N more frames than at the start (a game
 *                                    reached its first pictures); exit 1 after SECONDS
 * The frame counts are the compositor's: one per content commit of a client, whatever API the program draws with. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

struct reading { int pid; unsigned long long frames; int width, height; };
static int ask(const char* command, char* reply, size_t size) {
    const char* runtime = getenv("XDG_RUNTIME_DIR"); if (!runtime || runtime[0] != '/') runtime = "/run/user/1000";
    struct sockaddr_un address = {.sun_family = AF_UNIX}; snprintf(address.sun_path, sizeof(address.sun_path), "%s/aurora-control", runtime);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0 || connect(s, (struct sockaddr*)&address, sizeof(address))) { perror("aurora-control"); if (s >= 0) close(s); return -1; }
    char line[128]; int n = snprintf(line, sizeof(line), "%s\n", command);
    if (send(s, line, (size_t)n, MSG_NOSIGNAL) != n) { perror("send"); close(s); return -1; }
    size_t used = 0;
    while (used + 1 < size) {
        ssize_t got = recv(s, reply + used, size - 1 - used, 0);
        if (got <= 0) break;
        used += (size_t)got; reply[used] = 0;
        if (strstr(reply, "\nOK\n") || !strncmp(reply, "OK\n", 3) || strstr(reply, "\nERROR") || !strncmp(reply, "ERROR", 5)) break;
    }
    close(s); reply[used] = 0;
    return strstr(reply, "ERROR") == reply || strstr(reply, "\nERROR") ? -1 : 0;
}
static int read_frames(struct reading* out, int capacity, long long* now) {
    static char reply[16384]; int count = 0;
    if (ask("frames", reply, sizeof(reply))) return -1;
    *now = 0;
    for (char* line = strtok(reply, "\n"); line; line = strtok(NULL, "\n")) {
        struct reading r; long long first, last;
        if (sscanf(line, "client pid=%d frames=%llu first_ms=%lld last_ms=%lld size=%dx%d", &r.pid, &r.frames, &first, &last, &r.width, &r.height) == 6) { if (count < capacity) out[count++] = r; }
        else sscanf(line, "now_ms=%lld", now);
    }
    return count;
}
static void nap(double seconds) { struct timespec t = {(time_t)seconds, (long)((seconds - (double)(time_t)seconds) * 1e9)}; nanosleep(&t, NULL); }

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 2 && !strcmp(argv[1], "frames")) {
        static char reply[16384]; int r = ask("frames", reply, sizeof(reply)); fputs(reply, stdout); return r ? 1 : 0;
    }
    if (argc == 3 && !strcmp(argv[1], "fps")) {
        struct reading a[64], b[64]; long long ta, tb; double seconds = atof(argv[2]);
        int na = read_frames(a, 64, &ta); if (na < 0) return 1;
        nap(seconds > 0 ? seconds : 1);
        int nb = read_frames(b, 64, &tb); if (nb < 0 || tb <= ta) return 1;
        double best = 0; int best_pid = 0;
        for (int i = 0; i < nb; i++) {
            unsigned long long before = 0; for (int k = 0; k < na; k++) if (a[k].pid == b[i].pid) before = a[k].frames;
            if (b[i].frames <= before) continue;
            double fps = (double)(b[i].frames - before) * 1000.0 / (double)(tb - ta);
            printf("[64] GAME FPS pid=%d fps=%.1f frames=%llu size=%dx%d window_ms=%lld\n", b[i].pid, fps, b[i].frames - before, b[i].width, b[i].height, tb - ta);
            if (fps > best) { best = fps; best_pid = b[i].pid; }
        }
        printf("[64] GAME FPS best pid=%d fps=%.1f\n", best_pid, best);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "wait-frames")) {
        struct reading a[64], b[64]; long long ta, tb; unsigned long long want = strtoull(argv[2], NULL, 0); double limit = atof(argv[3]);
        int na = read_frames(a, 64, &ta); if (na < 0) return 1;
        for (double waited = 0; waited < limit; waited += 0.25) {
            nap(0.25); int nb = read_frames(b, 64, &tb); if (nb < 0) return 1;
            for (int i = 0; i < nb; i++) {
                unsigned long long before = 0; for (int k = 0; k < na; k++) if (a[k].pid == b[i].pid) before = a[k].frames;
                if (b[i].frames >= before + want) { printf("[64] GAME FRAMES pid=%d frames=%llu after_ms=%lld size=%dx%d\n", b[i].pid, b[i].frames - before, tb - ta, b[i].width, b[i].height); return 0; }
            }
        }
        printf("[64] GAME FRAMES none after %.0f s\n", limit); return 1;
    }
    fprintf(stderr, "usage: nexus-game-tool frames | fps SECONDS | wait-frames N SECONDS\n"); return 2;
}
