/* Shared by the guest backend test and a standalone Linux host check. */
#undef NDEBUG
#include <assert.h>
#include "../arch/x86_64/aurora_archive.h"

static void archive_fixture(const char *file,const uint8_t *data,size_t size) {
    int fd=open(file,O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW,0600);
    assert(fd>=0 && !af_write(fd,data,size) && !close(fd));
}

#ifdef AURORA_RAR_FIXTURES
static void rar_tests(const char *folder) {
    char dest[PATH_MAX],file[PATH_MAX];
    assert(!af_join(dest,folder,"unpacked"));
    int rc=af_extract("/fixtures/classic.rar",folder,"unpacked");
    if (rc) fprintf(stderr,"RAR 4: %s\n",strerror(errno));
    assert(!rc);
    assert(af_extract("/fixtures/compressed.rar",folder,"unpacked")==-1 && errno==EEXIST);
    assert(snprintf(file,sizeof(file),"%s/folder/note.txt",dest)<(int)sizeof(file));
    uint8_t buf[1201];
    int fd=open(file,O_RDONLY);
    assert(fd>=0 && read(fd,buf,sizeof(buf))==13 && !memcmp(buf,"Hello NexusOS",13) && !close(fd));
    af_discard(AT_FDCWD,dest);
    assert(!af_extract("/fixtures/windows.rar",folder,"unpacked"));
    assert(snprintf(file,sizeof(file),"%s/testdir/test.txt",dest)<(int)sizeof(file));
    fd=open(file,O_RDONLY);
    assert(fd>=0 && read(fd,buf,sizeof(buf))==16 && !memcmp(buf,"test text file\r\n",16) && !close(fd));
    af_discard(AT_FDCWD,dest);
    rc=af_extract("/fixtures/compressed.rar",folder,"unpacked");
    if (rc) fprintf(stderr,"RAR 5: %s\n",strerror(errno));
    assert(!rc);
    assert(!af_join(file,dest,"test.bin"));
    fd=open(file,O_RDONLY);
    assert(fd>=0 && read(fd,buf,sizeof(buf))==1200 && !close(fd));
    /* Upstream fixture contains 300 little-endian terms in sequence. */
    for (unsigned i=0;i<300;i++) assert(af_u32(buf+4*i)==(i<2?0:i*(i-1)-1));
    af_discard(AT_FDCWD,dest);
    rc=af_extract("/fixtures/multivolume_single_file.part1.rar",folder,"unpacked");
    if (rc) fprintf(stderr,"Split RAR 4: %s\n",strerror(errno));
    assert(!rc);
    assert(!af_join(file,dest,"LibarchiveAddingTest.html"));
    fd=open(file,O_RDONLY);
    assert(fd>=0 && lseek(fd,-7,SEEK_END)==20104 && read(fd,buf,7)==7 &&
           !memcmp(buf,"</HTML>",7) && !close(fd));
    af_discard(AT_FDCWD,dest);
    rc=af_extract("/fixtures/multiarchive.part01.rar",folder,"unpacked");
    if (rc) fprintf(stderr,"Split RAR 5: %s\n",strerror(errno));
    assert(!rc);
    const char *members[]={"bsdcat_test","bsdtar_test"};
    const unsigned expected[]={0x35277473,0xe59665f8};
    for (unsigned m=0;m<2;m++) {
        assert(snprintf(file,sizeof(file),"%s/home/antek/temp/build/unrar5/libarchive/bin/%s",
                        dest,members[m])<(int)sizeof(file));
        fd=open(file,O_RDONLY);
        assert(fd>=0);
        unsigned crc=~0u;
        ssize_t n;
        while ((n=read(fd,buf,sizeof(buf)))>0) {
            for (ssize_t j=0;j<n;j++) {
                crc^=buf[j];
                for (unsigned b=0;b<8;b++) crc=(crc>>1)^((crc&1)?0xedb88320u:0);
            }
        }
        assert(!n && !close(fd) && ~crc==expected[m]);
    }
    af_discard(AT_FDCWD,dest);
    const char *bad[]={"unsafe.rar","symlink.rar","truncated.rar","checksum.rar","duplicate.rar",
                       "broken.part01.rar","damaged.part1.rar","missing.part01.rar","wrong.part01.rar","short.part01.rar","multiarchive.part02.rar"};
    for (unsigned i=0;i<sizeof(bad)/sizeof(*bad);i++) {
        assert(!af_join(file,"/fixtures",bad[i]));
        rc=af_extract(file,folder,"unpacked");
        if (!rc) fprintf(stderr,"unexpected success: %s\n",bad[i]);
        assert(rc==-1);
        struct stat st;
        assert(lstat(dest,&st)==-1 && errno==ENOENT);
    }
    assert(!af_join(file,folder,"escaped"));
    assert(access(file,F_OK)==-1 && errno==ENOENT);
    puts("[64] AURORA RAR TEST PASSED");
}
#endif

static void archive_tests(const char *folder) {
    /* Python zipfile: deflated abc/note = "hello from NexusOS", stored = "ok". */
    static const uint8_t zip[]={
        0x50,0x4b,0x03,0x04,0x14,0x00,0x00,0x00,0x08,0x00,0x67,0x98,0x8d,0x5d,0x93,0x47,
        0xb8,0xff,0x14,0x00,0x00,0x00,0x12,0x00,0x00,0x00,0x08,0x00,0x00,0x00,0x61,0x62,
        0x63,0x2f,0x6e,0x6f,0x74,0x65,0xcb,0x48,0xcd,0xc9,0xc9,0x57,0x48,0x2b,0xca,0xcf,
        0x55,0xf0,0x4b,0xad,0x28,0x2d,0xf6,0x0f,0x06,0x00,0x50,0x4b,0x03,0x04,0x14,0x00,
        0x00,0x00,0x00,0x00,0x67,0x98,0x8d,0x5d,0x47,0xdd,0xdc,0x79,0x02,0x00,0x00,0x00,
        0x02,0x00,0x00,0x00,0x06,0x00,0x00,0x00,0x73,0x74,0x6f,0x72,0x65,0x64,0x6f,0x6b,
        0x50,0x4b,0x01,0x02,0x14,0x00,0x14,0x00,0x00,0x00,0x08,0x00,0x67,0x98,0x8d,0x5d,
        0x93,0x47,0xb8,0xff,0x14,0x00,0x00,0x00,0x12,0x00,0x00,0x00,0x08,0x00,0x00,0x00,
        0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x80,0x01,0x00,0x00,0x00,0x00,0x61,0x62,
        0x63,0x2f,0x6e,0x6f,0x74,0x65,0x50,0x4b,0x01,0x02,0x14,0x00,0x14,0x00,0x00,0x00,
        0x00,0x00,0x67,0x98,0x8d,0x5d,0x47,0xdd,0xdc,0x79,0x02,0x00,0x00,0x00,0x02,0x00,
        0x00,0x00,0x06,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x80,0x01,
        0x3a,0x00,0x00,0x00,0x73,0x74,0x6f,0x72,0x65,0x64,0x50,0x4b,0x05,0x06,0x00,0x00,
        0x00,0x00,0x02,0x00,0x02,0x00,0x6a,0x00,0x00,0x00,0x60,0x00,0x00,0x00,0x00,0x00,
    };
    char file[PATH_MAX],result[PATH_MAX],name[PATH_MAX],buf[32];
    assert(!af_join(file,folder,"archive.zip"));
    assert(!af_join(result,folder,"extracted"));
    archive_fixture(file,zip,sizeof(zip));
    int rc=af_extract(file,folder,"extracted");
    if (rc) fprintf(stderr,"archive extraction failed: %s\n",strerror(errno));
    assert(!rc);
    assert(af_extract(file,folder,"extracted")==-1 && errno==EEXIST);
    assert(snprintf(name,sizeof(name),"%s/abc/note",result)<(int)sizeof(name));
    int fd=open(name,O_RDONLY);
    assert(fd>=0 && read(fd,buf,sizeof(buf))==18 && !memcmp(buf,"hello from NexusOS",18) && !close(fd));
    assert(!af_join(name,result,"stored"));
    fd=open(name,O_RDONLY);
    assert(fd>=0 && read(fd,buf,sizeof(buf))==2 && !memcmp(buf,"ok",2) && !close(fd));
    af_discard(AT_FDCWD,result);
    for (int i=0;i<9;i++) {
        uint8_t bad[sizeof(zip)];
        memcpy(bad,zip,sizeof(bad));
        switch (i) {
        case 0: memcpy(bad+30,"../wrong",8); memcpy(bad+142,"../wrong",8); break;
        case 1: bad[137]=0xa1; break; /* Unix symlink */
        case 2: bad[95]^=1; break;   /* corrupt last byte after the first file was written */
        case 3: bad[121]=0x40; break; /* over budget */
        case 4: bad[6]=bad[104]=1; break; /* encryption */
        case 5: bad[30]=0; bad[142]=0; break;
        case 6: bad[30]='/'; bad[142]='/'; break;
        case 7: bad[0]='!'; break;
        case 8: memcpy(bad,"Rar!\x1a\x07\x01\x00",8); break; /* unavailable reader or bad RAR */
        }
        archive_fixture(file,bad,sizeof(bad));
        assert(af_extract(file,folder,"extracted")==-1);
        struct stat st;
        assert(lstat(result,&st)==-1 && errno==ENOENT);
    }
    assert(!unlink(file));
#ifdef AURORA_RAR_FIXTURES
    rar_tests(folder);
#endif
    DIR *dir=opendir(folder);
    assert(dir);
    struct dirent *entry;
    while ((entry=readdir(dir))) assert(strncmp(entry->d_name,".nexus-extract-",15));
    assert(!closedir(dir));
    puts("[64] AURORA ARCHIVE TEST PASSED");
}

#ifdef AURORA_ARCHIVE_STANDALONE
int main(void) {
    char folder[]="/tmp/nexus-archive-XXXXXX";
    assert(mkdtemp(folder));
    archive_tests(folder);
    assert(!rmdir(folder));
    return 0;
}
#endif
