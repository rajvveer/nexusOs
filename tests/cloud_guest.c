/* Built only for a fresh QEMU fixture, with a temporary loopback TLS server. */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <sys/wait.h>
#include "../arch/x86_64/aurora_cloud.h"

int main(void) {
    setbuf(stdout,NULL);
    setbuf(stderr,NULL);
    char url[256];
    const char *name="one #1.bin";
    assert(cloud_url(url,sizeof(url),"http://example.invalid",name)<0);
    assert(cloud_url(url,sizeof(url),BASE_URL,"../other")<0);
    assert(cloud_url(url,sizeof(url),BASE_URL,"a/b")<0);
    assert(!cloud_url(url,sizeof(url),BASE_URL,name));
    assert(strstr(url,"one%20%231.bin"));
    const char data[]="sample\0binary\n";
    char copy[sizeof(data)];
    FILE *out=fopen("/tmp/data","wb");
    assert(out && fwrite(data,1,sizeof(data),out)==sizeof(data) && !fclose(out));
    puts("[64] DAV test ready");
    assert(!cloud_transfer(1,BASE_URL,name,"/tmp/data","fixture","local-only","/ca.pem"));
    assert(cloud_transfer(1,BASE_URL,name,"/tmp/data","fixture","local-only","/ca.pem"));
    assert(cloud_transfer(0,BASE_URL,name,"/tmp/missing","fixture","wrong","/ca.pem"));
    assert(access("/tmp/missing",F_OK)<0);
    assert(!cloud_transfer(0,BASE_URL,name,"/tmp/output","fixture","local-only","/ca.pem"));
    assert(cloud_transfer(0,BASE_URL,name,"/tmp/output","fixture","local-only","/ca.pem"));
    FILE *in=fopen("/tmp/output","rb");
    assert(in && fread(copy,1,sizeof(copy),in)==sizeof(copy) && !memcmp(data,copy,sizeof(data)) && fgetc(in)==EOF);
    assert(!fclose(in));
    puts("[64] NEXUS DAV PASS");
#ifdef TEST_DOCKER
    int pid=fork(),status;
    assert(pid>=0);
    if (!pid) {execl("/usr/bin/docker","docker","--version",(char *)NULL);_exit(127);}
    assert(waitpid(pid,&status,0)==pid && WIFEXITED(status) && WEXITSTATUS(status)==0);
    puts("[64] NATIVE DOCKER CLIENT PASS");
#ifdef TEST_ENGINE
    pid=fork();
    assert(pid>=0);
    if (!pid) {
        execl("/usr/bin/docker","docker","run","--rm","--network=none","nexus-local",
              "/bin/busybox","echo","NEXUS_REMOTE_CONTAINER_OK",(char *)NULL);
        _exit(127);
    }
    assert(waitpid(pid,&status,0)==pid && WIFEXITED(status) && WEXITSTATUS(status)==0);
    puts("[64] NEXUS REMOTE PASS");
#ifdef TEST_PLUGINS
    for (int i=0;i<2;i++) {
        pid=fork();
        assert(pid>=0);
        if (!pid) {
            execl("/usr/bin/docker","docker",i?"buildx":"compose","version",(char *)NULL);
            _exit(127);
        }
        assert(waitpid(pid,&status,0)==pid && WIFEXITED(status) && WEXITSTATUS(status)==0);
    }
    puts("[64] NATIVE PLUGINS PASS");
#endif
#endif
#endif
    return 0;
}
