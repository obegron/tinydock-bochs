#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec*1e-9;}
static void movsb(void*d,const void*s,size_t n){asm volatile("rep movsb":"+D"(d),"+S"(s),"+c"(n)::"memory");}
static void movsq(void*d,const void*s,size_t n){n/=8;asm volatile("rep movsq":"+D"(d),"+S"(s),"+c"(n)::"memory");}
static void stosb(void*d,size_t n){asm volatile("rep stosb":"+D"(d),"+c"(n):"a"(7):"memory");}
static void stosq(void*d,size_t n){n/=8;asm volatile("rep stosq":"+D"(d),"+c"(n):"a"(7L):"memory");}
static unsigned x=1; static unsigned rnd(void){x^=x<<13;x^=x>>17;x^=x<<5;return x;}
int main(int c,char**v){
  static unsigned char a[40000],b[40000]; // correctness against a plain loop, all kinds of overlap
  long bad=0,N=c>1?atol(v[1]):100000;
  for(long k=0;k<N;k++){int g=1<<(rnd()%4),n=rnd()%(rnd()%2?100:9000)/g; int s=8000+rnd()%9000,d=rnd()%3?s-300+rnd()%600:8000+rnd()%9000; if(k%64==0)for(int i=0;i<40000;i++)a[i]=b[i]=rnd(); 
    for(int i=0;i<n;i++){unsigned char t[8];memcpy(t,a+s+i*g,g);for(int j=0;j<g;j++)((volatile unsigned char*)a)[d+i*g+j]=t[j];}
    void*D=b+d;const void*S=b+s;long C=n; if(g==1)asm volatile("rep movsb":"+D"(D),"+S"(S),"+c"(C)::"memory");else if(g==2)asm volatile("rep movsw":"+D"(D),"+S"(S),"+c"(C)::"memory");else if(g==4)asm volatile("rep movsl":"+D"(D),"+S"(S),"+c"(C)::"memory");else asm volatile("rep movsq":"+D"(D),"+S"(S),"+c"(C)::"memory");
    if(memcmp(a,b,40000)||C||(char*)D!=(char*)b+d+(long)n*g){bad++;memcpy(b,a,40000);}}
  printf("%ld of %ld copies differ\n",bad,N);
  bad=0; for(long k=0;k<N;k++){int g=1<<(rnd()%4),n=rnd()%(rnd()%2?100:9000)/g,d=8000+rnd()%9000,df=rnd()%4==0; if(df)d+=9000; unsigned long val=rnd()%2?(rnd()&255)*0x0101010101010101UL:((unsigned long)rnd()<<32|rnd()); if(k%64==0)for(int i=0;i<40000;i++)a[i]=b[i]=rnd();
    for(int i=0;i<n;i++)for(int j=0;j<g;j++)((volatile unsigned char*)a)[(long)d+(df?-1L:1L)*i*g+j]=val>>8*j;
    void*D=b+d;long C=n; if(df)asm volatile("std"); if(g==1)asm volatile("rep stosb":"+D"(D),"+c"(C):"a"(val):"memory");else if(g==2)asm volatile("rep stosw":"+D"(D),"+c"(C):"a"(val):"memory");else if(g==4)asm volatile("rep stosl":"+D"(D),"+c"(C):"a"(val):"memory");else asm volatile("rep stosq":"+D"(D),"+c"(C):"a"(val):"memory"); asm volatile("cld");
    if(memcmp(a,b,40000)||C||(char*)D!=(char*)b+d+(df?-1L:1L)*n*g){bad++;memcpy(b,a,40000);}}
  printf("%ld of %ld fills differ\n",bad,N);
  unsigned char*p=aligned_alloc(4096,1<<24),*q=aligned_alloc(4096,1<<24);memset(p,1,1<<24);memset(q,2,1<<24);
  size_t Z[]={16,64,256,1024,4096,65536};
  for(int i=0;i<6;i++){double r[4];for(int m=0;m<4;m++){long k=0;double t=now(),e;do{for(int j=0;j<200;j++,k++){size_t o=(k*Z[i])&((1<<20)-1)&~63;if(m==0)movsb(p+o,q+o,Z[i]);if(m==1)movsq(p+o,q+o,Z[i]);if(m==2)stosb(p+o,Z[i]);if(m==3)stosq(p+o,Z[i]);}e=now()-t;}while(e<.25);r[m]=k*Z[i]/e/1e6;}
    printf("%6zu bytes: movsb %6.0f movsq %6.0f stosb %6.0f stosq %6.0f MB/s\n",Z[i],r[0],r[1],r[2],r[3]);}
  int f[2];pipe(f);double t=now();long k=0;while(now()-t<.5){write(f[1],p,65536);read(f[0],q,65536);k++;}printf("pipe 64K: %.0f MB/s\n",k*65536/(now()-t)/1e6);
  t=now();k=0;while(now()-t<.5){void*m=mmap(0,1<<20,3,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);for(int i=0;i<1<<20;i+=4096)((char*)m)[i]=1;munmap(m,1<<20);k++;}printf("new pages: %.0f per ms\n",k*256/(now()-t)/1e3);
}
