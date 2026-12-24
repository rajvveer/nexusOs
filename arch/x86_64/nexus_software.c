/* /usr/bin/nexus-software [--updates]: the command of the Software app, which is part of aurora-app (aurora_software.c). */
#include <stdio.h>
#include <unistd.h>
int main(int argc, char** argv) {
    execl("/bin/aurora-app", "aurora-app", "software", argc > 1 ? argv[1] : (char*)NULL, (char*)NULL);
    perror("nexus-software: /bin/aurora-app"); return 127;
}
