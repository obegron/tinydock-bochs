#define _GNU_SOURCE
#include <sys/mman.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
/* page 0: jmp to its next page. A has page 1 after it, B has page 2. */
int main(void){ int fd=memfd_create("x",0); ftruncate(fd,3*4096); uint8_t*w=mmap(0,3*4096,3,MAP_SHARED,fd,0);
 uint8_t j[5]={0xe9}; int d=4096-5; memcpy(j+1,&d,4); memcpy(w,j,5);
 for(int i=1;i<3;i++){uint8_t c[6]={0xb8,(uint8_t)i,0,0,0,0xc3}; memcpy(w+i*4096,c,6);}
 uint8_t*a=mmap(0,8192,5,MAP_SHARED,fd,0),*b=mmap(0,8192,5,MAP_SHARED,fd,0); 
 mmap(b+4096,4096,5,MAP_SHARED|MAP_FIXED,fd,8192);
 int bad=0; for(int i=0;i<2000000;i++){ if(((int(*)(void))a)()!=1) bad++; if(((int(*)(void))b)()!=2) bad++; } printf("wrong results: %d\n",bad); return !!bad; }
