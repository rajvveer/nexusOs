/* Built only for a fresh QEMU fixture, with a temporary loopback TLS server. */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <sys/wait.h>
#include <signal.h>
#include "../arch/x86_64/aurora_cloud.h"

#ifdef TEST_FOLDERS
static int cloud_command(char **args) {
    int count=0, status;
    while (args[count]) count++;
    pid_t child=fork();
    assert(child>=0);
    if (!child) _exit(cloud_main(count,args));
    assert(waitpid(child,&status,0)==child && WIFEXITED(status));
    return WEXITSTATUS(status);
}
#define TEST_CLOUD(...) cloud_command((char *[]){__VA_ARGS__,NULL})

static void test_folders(void) {
    assert(!cloud_remote(":local:/tmp") && !cloud_remote("one:../escape") &&
           !cloud_remote("one,x=option:abc") && !cloud_remote("--test:path"));
    assert(cloud_remote("my-drive:") && cloud_remote("one:sub dir/item"));
    assert(!setenv("HOME","/home/nexus",1));
    assert(!setenv("RCLONE_CONFIG","/tmp/test.conf",1));
    FILE *config=fopen("/tmp/test.conf","w");
    assert(config && fprintf(config,"[fixture]\ntype = alias\nremote = /tmp/remote\n"
                            "[phone]\ntype = sftp\nhost = 127.0.0.1\nport = 20322\nuser = fixture\n"
                            "key_file = /client.pem\nknown_hosts_file = /known_hosts\ndisable_hashcheck = true\n"
                            "[https]\ntype = webdav\nurl = " TREE_URL "\nvendor = other\n")>0 && !fclose(config));
    assert(!setenv("SSL_CERT_FILE","/ca.pem",1));
    assert(!mkdir("/tmp/source",0700) && !mkdir("/tmp/source/nested",0700));
    assert(!rename("/tmp/data","/tmp/source/nested/file #1.bin"));
    assert(!TEST_CLOUD("accounts"));
    for (int i=0;i<4;i++) {
        const char *backend[]={"drive","onedrive","dropbox","sftp"};
        int status;
        pid_t child=fork();
        assert(child>=0);
        if (!child) {
            assert(freopen("/tmp/help","w",stdout));
            execl("/usr/bin/rclone","rclone","help","backend",backend[i],(char *)NULL);
            _exit(127);
        }
        assert(waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
    }
    FILE *secret=fopen("/tmp/source/rclone.conf","wb");
    assert(secret && fputs("private",secret)>=0 && !fclose(secret));
    assert(TEST_CLOUD("upload","other:folder","fixture:folder")==2);
    assert(!TEST_CLOUD("upload","/tmp/source","fixture:folder","--dry-run"));
    assert(access("/tmp/remote/folder/nested/file #1.bin",F_OK)<0);
    assert(!TEST_CLOUD("upload","/tmp/source","fixture:folder"));
    assert(access("/tmp/remote/folder/rclone.conf",F_OK)<0);
    assert(!TEST_CLOUD("ls","fixture:folder"));
    assert(!TEST_CLOUD("download","/tmp/restored","fixture:folder"));
    assert(!TEST_CLOUD("check","/tmp/restored","fixture:folder"));
    const char *path="/tmp/restored/nested/file #1.bin";
    FILE *file=fopen(path,"rb");
    char data[15];
    assert(file && fread(data,1,sizeof(data),file)==sizeof(data) &&
           !memcmp(data,"sample\0binary\n",sizeof(data)) && !fclose(file));
    file=fopen(path,"wb");
    assert(file && fputs("edited",file)>=0 && !fclose(file));
    assert(!TEST_CLOUD("download","/tmp/restored","fixture:folder"));
    file=fopen(path,"rb");
    assert(file && fread(data,1,sizeof(data),file)==6 && !memcmp(data,"edited",6) && !fclose(file));
    assert(TEST_CLOUD("check","/tmp/restored","fixture:folder")!=0);
    assert(!TEST_CLOUD("upload","/tmp/source/nested","https:"));
    assert(!TEST_CLOUD("download","/tmp/https","https:"));
    file=fopen("/tmp/https/file #1.bin","rb");
    assert(file && fread(data,1,sizeof(data),file)==sizeof(data) &&
           !memcmp(data,"sample\0binary\n",sizeof(data)) && !fclose(file));
    file=fopen("/tmp/remote/folder/nested/Phone.JPG","wb");
    assert(file && fputs("image",file)>=0 && !fclose(file));
    assert(!TEST_CLOUD("photos","/tmp/album","fixture:folder","--dry-run"));
    assert(access("/tmp/album",F_OK)<0);
    assert(!TEST_CLOUD("photos","/tmp/album","fixture:folder"));
    assert(!access("/tmp/album/nested/Phone.JPG",F_OK));
    assert(access("/tmp/album/nested/file #1.bin",F_OK)<0);
    assert(TEST_CLOUD("photos","/tmp/album","fixture:folder")==2);
    file=fopen("/tmp/note.txt","wb");
    assert(file && fputs("hello\n",file)>=0 && !fclose(file));
    assert(TEST_CLOUD("send-note","/tmp/note.txt","fixture:folder/*.txt")==2);
    assert(!TEST_CLOUD("send-note","/tmp/note.txt","fixture:folder/msg.txt"));
    assert(!TEST_CLOUD("receive-note","/tmp/copy.txt","fixture:folder/msg.txt"));
    assert(TEST_CLOUD("receive-note","/tmp/copy.txt","fixture:folder/msg.txt")==2);
    file=fopen("/tmp/copy.txt","rb");
    assert(file && fread(data,1,sizeof(data),file)==6 && !memcmp(data,"hello\n",6) && !fclose(file));
    file=fopen("/tmp/remote/folder/big.txt","wb");
    assert(file);
    for (int i=0;i<65537;i++) assert(fputc('x',file)!=EOF);
    assert(!fclose(file));
    assert(TEST_CLOUD("send-note","/tmp/remote/folder/big.txt","fixture:folder/test.txt")==2);
    assert(TEST_CLOUD("receive-note","/tmp/reject.txt","fixture:folder/big.txt")==1);
    assert(access("/tmp/reject.txt",F_OK)<0);
    pid_t server=fork();
    assert(server>=0);
    if (!server) {
        execl("/usr/bin/rclone","rclone","serve","sftp","/tmp/remote","--addr=127.0.0.1:20322",
              "--key=/host.pem","--authorized-keys=/authorized_keys",(char *)NULL);
        _exit(127);
    }
    sleep(1);
    assert(!TEST_CLOUD("send-note","/tmp/note.txt","phone:folder/phone.txt"));
    assert(!TEST_CLOUD("receive-note","/tmp/phone.txt","phone:folder/phone.txt"));
    file=fopen("/tmp/phone.txt","rb");
    assert(file && fread(data,1,sizeof(data),file)==6 && !memcmp(data,"hello\n",6) && !fclose(file));
    assert(!TEST_CLOUD("photos","/tmp/sftp-album","phone:folder"));
    assert(!access("/tmp/sftp-album/nested/Phone.JPG",F_OK));
    int result;
    assert(!kill(server,SIGTERM) && waitpid(server,&result,0)==server);
    puts("[64] NEXUS HANDOFF PASS");
    puts("[64] NEXUS FOLDERS PASS");
}
#endif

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
#ifdef TEST_FOLDERS
    test_folders();
#endif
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
