#define _GNU_SOURCE
#include <linux/io_uring.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
struct reg { unsigned long long ring_addr; unsigned ring_entries; unsigned short bgid, flags; unsigned long long resv[3]; };
int main(void){ unsigned fl[]={0,(1u<<12)|(1u<<13)};
 for(int f=0;f<2;f++) for(unsigned n=1;n<=32768;n*=2) for(int shared=0;shared<2;shared++){
  struct io_uring_params p; memset(&p,0,sizeof p); p.flags=fl[f]; int fd=syscall(SYS_io_uring_setup,64,&p);
  void*m=mmap(0,n*16<4096?4096:n*16,PROT_READ|PROT_WRITE,MAP_ANONYMOUS|(shared?MAP_SHARED:MAP_PRIVATE),-1,0);
  struct reg r; memset(&r,0,sizeof r); r.ring_addr=(unsigned long)m; r.ring_entries=n; r.bgid=0;
  int a=syscall(SYS_io_uring_register,fd,22,&r,1); int e=errno;
  memset(&r,0,sizeof r); r.ring_entries=n; r.bgid=1; r.flags=1; int b=syscall(SYS_io_uring_register,fd,22,&r,1); int e2=errno;
  printf("PROBE fd=%d setup=%x entries=%u %s: user memory %s, kernel memory %s\n",fd,fl[f],n,shared?"shared":"private",a?strerror(e):"ok",b?strerror(e2):"ok"); close(fd); } }
