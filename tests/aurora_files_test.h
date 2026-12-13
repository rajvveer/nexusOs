/* Execute inside the scratch directory created by aurora_extra_test.c. */
static void file_tests(const char *folder) {
    char src[PATH_MAX],sub[PATH_MAX],dst[PATH_MAX],copy[PATH_MAX],bin[PATH_MAX],renamed[PATH_MAX];
    assert(!af_name("../x") && !af_name("..") && !af_name(".") && !af_name("") && !af_name("x\\y"));
    assert(!af_join(src,folder,"example.txt") && !af_join(sub,folder,"test dir"));
    assert(!af_join(dst,sub,"example.txt") && !af_join(renamed,sub,"renamed.txt"));
    assert(!af_join(bin,sub,AF_TRASH) && !af_join(copy,folder,"test copy"));
    assert(!mkdir(sub,0700));
    unsigned char elf[64]={127,'E','L','F',2,1,1,[16]=3,[18]=62,[24]=1,[52]=64};
    assert(file_header(elf,sizeof(elf))==FILE_NATIVE);
    elf[18]=3;assert(file_header(elf,sizeof(elf))==FILE_ELF);
    assert(file_header((const unsigned char *)"PK\003\004",4)==FILE_ZIP);
    assert(file_header((const unsigned char *)"MZ",2)==FILE_WIN);
    char line[256],*av[3],literal[]="/path with spaces/\"test\" \\ $x";
    assert(!file_command(line,sizeof(line),literal));
    assert(arguments(line,av,3)==1 && !strcmp(av[0],literal));
    assert(file_command(line,sizeof(line),"/path\nfile")<0);
    assert(file_command(line,5,literal)<0);
    int fd=open(src,O_CREAT|O_EXCL|O_WRONLY,0600);
    char buf[8192]; memset(buf,'a',sizeof(buf));buf[8191]='B';
    assert(fd>=0 && !af_write(fd,buf,sizeof(buf)) && !af_write(fd,"Cd!",3) && !fsync(fd) && !close(fd));
    size_t budget=16000;
    assert(af_text_match(src,"bcd!",&budget));
    budget=8192; assert(!af_text_match(src,"bcd!",&budget));
    assert(!af_copy(src,sub,"example.txt"));
    assert(af_copy(src,sub,"example.txt")<0 && errno==EEXIST);
    assert(af_move(src,dst)<0 && errno==EEXIST);
    assert(!af_move(dst,renamed));
    assert(!af_trash(sub,"renamed.txt",false));
    assert(access(renamed,F_OK)<0 && errno==ENOENT);
    assert(!af_trash(sub,"renamed.txt",true));
    assert(!rmdir(bin));
    assert(af_copy(sub,sub,"bad")<0 && errno==EINVAL);
    assert(!af_copy(sub,folder,"test copy"));
    char nested[PATH_MAX];assert(!af_join(nested,copy,"renamed.txt"));
    budget=16000;assert(af_text_match(nested,"bCd!",&budget));
    assert(!unlink(nested)&&!rmdir(copy)&&!unlink(renamed)&&!rmdir(sub)&&!unlink(src));
    puts("[64] AURORA FILES TEST PASSED: names, copy, recursive copy, move, collision, Trash, restore and bounded content search");
}
