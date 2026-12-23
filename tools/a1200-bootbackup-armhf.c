/* THEA1200 bootloader backup utility, ARMHF (32-bit user space).
 * Compile using the configured Buildroot toolchain, without -static/-nostdlib.
 * Run as root from the USB backup directory. Only read ioctls are issued.
 */
/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (c) 2026 kougyokugentou */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

typedef uint8_t u8;
typedef uint32_t u32;
#define MAX (8u*1024*1024)
#define PROBE (16u*1024)
#define TAIL (32u*1024)
#define BOOT0 0x767d
#define BOOT1 0x767e
#ifndef HOST_SYNTAX_CHECK
_Static_assert(sizeof(void *)==4, "Build for 32-bit ARMHF, not AArch64");
#endif
static u8 a[MAX], b[MAX];
static u8 header[PROBE];
static int nandfd;
static int write_all(int fd, const void *p, u32 len) {
    const u8 *v=p;
    while(len) {
        ssize_t n=write(fd,v,len);
        if(n<0 && errno==EINTR) continue;
        if(n<=0 || (size_t)n>len) return 0;
        v+=n; len-=(u32)n;
    }
    return 1;
}
static void say(const char *s) {fputs(s,stdout);}
static void hex(u32 x) {printf("0x%08x\n",(unsigned)x);}
static u32 word(const u8 *p) {return (u32)p[0]|(u32)p[1]<<8|(u32)p[2]<<16|(u32)p[3]<<24;}
static int same(const u8 *p,const u8 *q,u32 n) {for(u32 i=0;i<n;i++) if(p[i]!=q[i]) return 0;return 1;}
static int check(const u8 *p,u32 n,u32 field,u32 stamp) {
    if(n<field+4 || (n&3)) return 0;
    u32 sum=stamp;
    for(u32 i=0;i<n;i+=4) if(i!=field) sum+=word(p+i);
    return sum==word(p+field);
}
static u32 align_up(u32 n,u32 page) {return (n+page-1)&~(page-1);}
static int read_nand(u32 stage,u8 *buf,u32 len) {
    /* The driver's compat handler copies an 8-byte structure:
       32-bit user pointer followed by 32-bit length. */
    if((stage!=BOOT0 && stage!=BOOT1) || len==0 || len>=MAX || (len&1023)) return 0;
    u32 arg[2]={(u32)(uintptr_t)buf,len};
    memset(buf,0,len);
    int r=ioctl(nandfd,stage,arg);
    if(r!=0) {
        if(r<0) fprintf(stderr,"NAND read ioctl 0x%x failed: %s (errno %d)\n",stage,strerror(errno),errno);
        else fprintf(stderr,"NAND read ioctl 0x%x returned %d\n",stage,r);
        return 0;
    }
    return 1;
}
static int save(const char *name,const u8 *p,u32 len) {
    /* Exclusive creation protects previous backups from accidental overwrite. */
    int fd=open(name,O_WRONLY|O_CREAT|O_EXCL,0600);
    if(fd<0) {perror(name);return 0;}
    int ok=write_all(fd,p,len);
    if(fsync(fd)<0) ok=0;
    if(close(fd)<0) ok=0;
    if(!ok) {say("Output write failed; do not trust partial file: ");say(name);say("\n");return 0;}
    printf("VERIFIED AND SAVED: %s; bytes: %u\n",name,len);return 1;
}
static int probe(u32 stage) {
    if(!read_nand(stage,a,PROBE)||!read_nand(stage,b,PROBE)||!same(a,b,PROBE)) {
        say("Header reads failed or differed; stopping this stage.\n");return 0;
    }
    for(u32 i=0;i<PROBE;i++) header[i]=a[i];
    return 1;
}
static int boot0(void) {
    say("Reading Boot0...\n");
    if(!probe(BOOT0)) return 0;
    if(!same(header+4,(const u8*)"eGON.BT0",8)) {say("Unexpected Boot0 magic (first 16 bytes): ");for(u32 i=0;i<16;i++) printf("%02x ",header[i]);say("\n");return 0;}
    u32 n=word(header+16);
    say("Boot0 declared length: ");hex(n);
    if(n<4096 || n>128u*1024 || (n&3)) {say("Unexpected Boot0 length.\n");return 0;}
    u32 req=align_up(n,4096);
    if(!read_nand(BOOT0,a,req)||!read_nand(BOOT0,b,req)||!same(a,b,n)||!same(a,header,n<PROBE?n:PROBE)||!check(a,n,12,0x5f0a6c39)) {
        say("Boot0 validation failed; no image saved.\n");return 0;
    }
    return save("boot0-verified.bin",a,n);
}
static int boot1(void) {
    say("Reading Boot1 (TOC1 + physical-info tail)...\n");
    if(!probe(BOOT1)) return 0;
    if(word(header+16)!=0x89119800) {say("Unexpected TOC1 magic.\n");return 0;}
    u32 n=word(header+36);
    say("TOC1 declared length: ");hex(n);
    if(n<PROBE || n>=MAX-TAIL-16384 || (n&3)) {say("Unexpected TOC1 length.\n");return 0;}
    u32 prev=0;
    for(u32 pg=2048;pg<=16384;pg*=2) {
        u32 off=align_up(n,pg), req=off+TAIL;
        if(req==prev) continue;
        prev=req;
        say("Trying aligned read length: ");hex(req);
        if(!read_nand(BOOT1,a,req)||!read_nand(BOOT1,b,req)) continue;
        if(!same(a,b,req)) {say("Repeated Boot1 reads differ.\n");continue;}
        if(!same(a,header,PROBE)) {say("Boot1 header differs from probe.\n");continue;}
        if(!check(a,n,20,0x5f0a6c39)) {say("TOC1 checksum mismatch.\n");continue;}
        if(word(a+off)!=0xaa55a5a5 || word(a+off+4)!=TAIL || !check(a+off,TAIL,8,0xae15bc34)) {say("NAND physical-info tail missing or invalid.\n");continue;}
        return save("boot1-verified.bin",a,req);
    }
    say("Boot1 validation failed (TOC1 or geometry tail). No image saved.\n");
    return 0;
}
int main(void) {
    setvbuf(stdout,NULL,_IONBF,0);
    say("THEA1200 read-only NAND boot backup (ARMHF)\n");
    nandfd=open("/dev/nanda",O_RDONLY);
    int ok=0;
    if(nandfd<0) perror("Cannot open /dev/nanda read-only");
    else {
        int x=boot0();
        int y=boot1();
        ok=x&&y;
        close(nandfd);
    }
    say(ok?"Both boot images verified.\n":"Backup incomplete. Do not treat as a full recovery image.\n");
    return ok?0:1;
}
