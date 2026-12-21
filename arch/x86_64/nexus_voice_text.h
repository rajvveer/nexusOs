/* Extractive reading assistant. Rank sentences from one explicitly opened
 * local document. Nothing from the document enters the command parser. */
#include <math.h>
#define READING_BYTES (512u*1024u)
#define READING_ROWS 8192u
#define READING_TOKENS 90000u

struct passage { char *start; unsigned length,line,words; double score; bool chosen; };
struct term { const char *word; unsigned len,row; };

static int term_order(const void *a,const void *b){
    const struct term *x=a,*y=b;
    if(x->len!=y->len) return x->len<y->len?-1:1;
    int result=strncasecmp(x->word,y->word,x->len);
    if(result) return result;
    return x->row==y->row?0:x->row<y->row?-1:1;
}
static bool common_word(const char *word,unsigned len){
    static const char *stop[]={"the","a","an","is","to","are","has","was","this","can","as","it","of",
        "on","and","or","i","we","for","from","in","at","how","what","where","when","which","do","does",
        "be","you","your","my","about","with","will","that","there","by","but","have","please"};
    for(size_t i=0;i<sizeof(stop)/sizeof(stop[0]);i++)
        if(strlen(stop[i])==len&&!strncasecmp(stop[i],word,len)) return true;
    return false;
}
static int collect_terms(struct term *tokens,unsigned *count,const char *p,unsigned len,unsigned row){
    const char *end=p+len;
    while(p<end){
        if(!isalnum((unsigned char)*p)){p++;continue;}
        const char *start=p++;
        while(p<end&&isalnum((unsigned char)*p)) p++;
        unsigned n=(unsigned)(p-start);
        if(n>80||common_word(start,n)) continue;
        if(*count>=READING_TOKENS) return -1;
        tokens[(*count)++]=(struct term){start,n,row};
    }
    return 0;
}

/* Row zero is the query. Use BM25 for questions. For summaries, prefer
 * sentences with vocabulary shared by several passages and discount
 * terms already covered by earlier selections. */
static void score_terms(struct passage *rows,unsigned count,struct term *tokens,unsigned n,bool query){
    double avg=0;
    for(unsigned r=1;r<=count;r++){ avg+=rows[r].words;rows[r].score=0; }
    avg=avg/count+0.01;
    for(unsigned i=0;i<n;){
        unsigned end=i+1;
        while(end<n&&tokens[i].len==tokens[end].len&&
              !strncasecmp(tokens[i].word,tokens[end].word,tokens[i].len)) end++;
        unsigned df=0;
        bool covered=false;
        for(unsigned j=i;j<end;j++){
            unsigned r=tokens[j].row;
            if(r && (j==i||r!=tokens[j-1].row)) df++;
            if(rows[r].chosen) covered=true;
        }
        if(df && (!query||!tokens[i].row)){
            double weight=query?log(1+(count-df+0.5)/(df+0.5)):log(1+df)*sqrt(df);
            if(covered&&!query) weight*=0.08;
            for(unsigned j=i;j<end;){
                unsigned r=tokens[j].row,start=j++;
                while(j<end&&tokens[j].row==r) j++;
                double tf=j-start;
                if(r) rows[r].score+=weight*(2.2*tf)/(tf+1.2*(0.25+0.75*rows[r].words/avg));
            }
        }
        i=end;
    }
}
static int read_document(const char *path,const char *query){
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    if(fd<0){ perror(path);return 2; }
    int rc=2;
    struct stat st;
    char *text=NULL;
    struct passage *rows=NULL;
    struct term *tokens=NULL;
    if(fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_size<1||st.st_size>READING_BYTES) goto done;
    size_t bytes=st.st_size;
    text=malloc(bytes+1);rows=calloc(READING_ROWS+1,sizeof(*rows));tokens=malloc(READING_TOKENS*sizeof(*tokens));
    if(!text||!rows||!tokens) goto done;
    for(size_t off=0;off<bytes;){
        ssize_t got=read(fd,text+off,bytes-off);
        if(got<=0) goto done;
        off+=got;
    }
    text[bytes]=0;
    unsigned count=0,line=1,n=0;
    if(query && (strlen(query)>=WORDS_MAX||collect_terms(tokens,&n,query,strlen(query),0))) goto done;
    for(char *p=text;*p;){
        if(*p=='\n'){line++;p++;continue;}
        if(isspace((unsigned char)*p)){p++;continue;}
        char *start=p;
        while(*p&&*p!='\n'){
            unsigned char c=(unsigned char)*p++;
            if((c<32&&c!='\t'&&c!='\r')||c==127) goto done;
            if(c=='\t'||c=='\r') p[-1]=' ';
            if((c=='.'||c=='?'||c=='!')&&isspace((unsigned char)*p)) break;
        }
        if(count>=READING_ROWS) goto done;
        unsigned len=(unsigned)(p-start),prev=n;
        if(collect_terms(tokens,&n,start,len,count+1)) goto done;
        if(n>prev){ count++;rows[count]=(struct passage){start,len,line,n-prev,0,false}; }
    }
    if(!count||memchr(text,0,bytes)) goto done;
    qsort(tokens,n,sizeof(*tokens),term_order);
    rc=1;
    for(unsigned pick=0;pick<3;pick++){
        score_terms(rows,count,tokens,n,query!=NULL);
        unsigned best=0;
        for(unsigned r=1;r<=count;r++) if(!rows[r].chosen&&rows[r].score>rows[best].score) best=r;
        if(!best) break;
        rows[best].chosen=true;rc=0;
        if(query) printf("Line %u: %.*s\n",rows[best].line,(int)rows[best].length,rows[best].start);
    }
    if(!query) for(unsigned r=1;r<=count;r++)
        if(rows[r].chosen) printf("Line %u: %.*s\n",rows[r].line,(int)rows[r].length,rows[r].start);
    if(rc) fputs("No matching passage found.\n",stderr);
done:
    if(rc==2) fputs("Expected a local English text file of up to 512 KiB and 8192 sentences.\n",stderr);
    free(tokens);free(rows);free(text);close(fd);return rc;
}
