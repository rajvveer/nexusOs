#undef NDEBUG
#include <assert.h>
#include <string.h>
#include "../kernel/task_search.h"

static void finds(const char *query,const char *name){
    const char *suggestion=task_suggestion(query);
    assert(suggestion && !strcmp(suggestion,name));
}
int main(void){
    finds("ram kitni hai","Activity Monitor");
    finds("task manger","Activity Monitor");
    finds("PAIR BLUETOOTH","Network");
    finds("wifi chalu","Network");
    finds("App Store","Software");
    finds("write note","Notes");
    finds("docker container","Terminal");
    finds("zip extract","Files");
    finds("edit code","Visual Studio Code");
    finds("photo kholo","Photos");
    assert(!task_suggestion("xyz")&&!task_suggestion("zzz000zzz"));
    return 0;
}
