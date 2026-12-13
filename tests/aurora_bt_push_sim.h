/* Virtual Downloads and two sockets. All radio and filesystem operations
 * are intercepted before the production translation unit is included. */
#include <stdlib.h>
#define SOCK_STREAM 1
#define SOCK_SEQPACKET 5
#define POLLOUT 4
#define POLLERR 8
#define POLLHUP 16
#define POLLNVAL 32
#define MSG_NOSIGNAL 0x4000
#define SOL_SOCKET 1
#define SO_ERROR 4
#define O_RDONLY 0
#define O_DIRECTORY 1
#define O_NOFOLLOW 2
#define O_CLOEXEC 4
#define O_NONBLOCK 8
#define AT_SYMLINK_NOFOLLOW 16
#define S_ISREG(mode) ((mode) == 1)
struct stat { unsigned st_mode; uint64_t st_dev, st_ino; int64_t st_size; };
struct pollfd { int fd; short events, revents; };
struct dirent { char d_name[48]; };
typedef int DIR;
typedef unsigned socklen_t;
static int opened[20], listing, replaced, deny_security, sdp_count;
static unsigned source_offset, source_size = 500;
static unsigned char wire[5000], from_peer[1024];
static unsigned wire_len, reply_len, reply_pos;
static int virtual_fd(int s) { assert(s < 20 && !opened[s]); opened[s] = 1; return s; }
static void test_close(int s) {
    if (s == 9) { fake_close(s); return; }
    assert(s > 9 && s < 20 && opened[s]); opened[s] = 0;
}
static const char* test_home(const char* key) { assert(!strcmp(key, "HOME")); return "/home/nexus"; }
static int test_open(const char* path, int flags) {
    assert(!strcmp(path, "/home/nexus") && flags == (O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    return virtual_fd(10);
}
static int test_openat(int s, const char* path, int flags) {
    assert(opened[s] && (flags & O_NOFOLLOW) && (flags & O_CLOEXEC));
    if (s == 10) { assert((flags & O_DIRECTORY) && !strcmp(path,"Downloads")); return virtual_fd(11); }
    assert(s == 11 && !strcmp(path, "File.txt") && (flags & O_NONBLOCK)); source_offset = 0; return virtual_fd(13);
}
static int test_dup(int s) { assert(s == 11 && opened[s]); return virtual_fd(12); }
static DIR* test_fdopendir(int s) { assert(s == 12 && opened[s]); listing = 0; return &listing; }
static struct dirent* test_readdir(DIR* d) {
    static struct dirent entries[] = {{".hidden"}, {".."}, {"a/b"}, {"subdir"}, {"symlink"}, {"File.txt"}};
    assert(d == &listing);
    if (listing == 6) return NULL;
    return &entries[listing++];
}
static int test_fstatat(int s, const char* path, struct stat* st, int flags) {
    assert(s == 11 && opened[s] && flags == AT_SYMLINK_NOFOLLOW);
    *st = (struct stat){!strcmp(path,"File.txt"), 2, 22, source_size};
    return 0;
}
static int test_fstat(int s, struct stat* st) {
    assert(s == 13 && opened[s]); *st = (struct stat){1, 2, 22 + replaced, source_size}; return 0;
}
static void test_closedir(DIR* d) { assert(d == &listing); test_close(12); }
static int test_socket(int family, int type, int proto) {
    if (proto == 1) return fake_socket(family, type, proto);
    assert(family == 31 && (proto == 0 || proto == 3));
    assert(type == ((proto ? SOCK_STREAM : SOCK_SEQPACKET) | SOCK_NONBLOCK | SOCK_CLOEXEC));
    if (!proto) sdp_count++;
    return virtual_fd(proto ? 15 : 14);
}
static int test_bind(int s, const struct sockaddr* a, int length) {
    if (s == 9) return fake_bind(s, a, length);
    const uint8_t* q = (const uint8_t*)a;
    assert(opened[s] && length == (s == 14 ? 14 : 10) && q[0] == 31 && q[s == 14 ? 4 : 2] == 7);
    return 0;
}
static int test_setsockopt(int s, int level, int option, const void* v, unsigned n) {
    assert(s == 15 && opened[s] && level == 274 && option == 4 && n == 2 && *(const uint8_t*)v == 3);
    return deny_security ? -1 : 0;
}
static int test_connect(int s, const struct sockaddr* a, int length) {
    const uint8_t* q = (const uint8_t*)a;
    assert(opened[s] && length == (s == 14 ? 14 : 10) && q[0] == 31);
    assert(!memcmp(q + (s == 14 ? 4 : 2), "\1\2\3\4\5\6", 6));
    assert(s == 14 ? q[2] == 1 : q[8] == 12);
    errno = EINPROGRESS; return -1;
}
static int test_poll(struct pollfd* p, int count, int timeout) {
    assert(opened[p->fd] && count == 1 && p->events == POLLOUT && !timeout);
    p->revents = POLLOUT; return 1;
}
static int test_getsockopt(int s, int level, int option, int* value, socklen_t* n) {
    assert(opened[s] && level == SOL_SOCKET && option == SO_ERROR && *n == 4); *value = 0; return 0;
}
static int test_read(int s, void* out, unsigned n) {
    if (s == 9) return fake_read(s, out, (int)n);
    assert(opened[s]);
    if (s == 13) {
        assert(n <= source_size - source_offset);
        for (unsigned i = 0; i < n; i++) ((uint8_t*)out)[i] = (uint8_t)(source_offset++);
        return (int)n;
    }
    if (reply_pos == reply_len) { errno = EAGAIN; return -1; }
    if (n > reply_len - reply_pos) n = reply_len - reply_pos;
    if (s == 15 && n > 1) n = 1; /* exercise every stream fragment boundary */
    memcpy(out, from_peer + reply_pos, n);
    reply_pos += n;
    return (int)n;
}
static int test_send(int s, const void* data, unsigned n, int flags) {
    assert(opened[s] && flags == MSG_NOSIGNAL && wire_len + n <= sizeof(wire));
    if (s == 15 && n > 17) n = 17;
    memcpy(wire + wire_len, data, n); wire_len += n;
    return (int)n;
}
#define getenv test_home
#define open test_open
#define openat test_openat
#define dup test_dup
#define fdopendir test_fdopendir
#define readdir test_readdir
#define fstatat test_fstatat
#define fstat test_fstat
#define closedir test_closedir
#define close test_close
#define socket test_socket
#define bind test_bind
#define connect test_connect
#define poll test_poll
#define setsockopt test_setsockopt
#define getsockopt test_getsockopt
#define read test_read
#define send test_send
#define write fake_write
