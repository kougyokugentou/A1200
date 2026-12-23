/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (c) 2026 kougyokugentou */

#define _XOPEN_SOURCE 700
#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <mntent.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t stopping;
static void stop(int sig) { (void)sig; stopping = 1; }

struct display {
    int fd;
    struct fb_fix_screeninfo f;
    struct fb_var_screeninfo v;
    unsigned char *map, *save;
    size_t first, row;
};

/* 5x7 uppercase bitmap font; rows use five low-order bits. */
static const unsigned char letters[26][7] = {
    {14,17,17,31,17,17,17}, {30,17,17,30,17,17,30},
    {14,17,16,16,16,17,14}, {30,17,17,17,17,17,30},
    {31,16,16,30,16,16,31}, {31,16,16,30,16,16,16},
    {14,17,16,23,17,17,15}, {17,17,17,31,17,17,17},
    {14,4,4,4,4,4,14}, {7,2,2,2,18,18,12},
    {17,18,20,24,20,18,17}, {16,16,16,16,16,16,31},
    {17,27,21,21,17,17,17}, {17,25,25,21,19,19,17},
    {14,17,17,17,17,17,14}, {30,17,17,30,16,16,16},
    {14,17,17,17,21,18,13}, {30,17,17,30,20,18,17},
    {15,16,16,14,1,1,30}, {31,4,4,4,4,4,4},
    {17,17,17,17,17,17,14}, {17,17,17,17,17,10,4},
    {17,17,17,21,21,27,17}, {17,17,10,4,10,17,17},
    {17,17,10,4,4,4,4}, {31,1,2,4,8,16,31}
};
static const unsigned char digits[10][7] = {
    {14,17,19,21,25,17,14}, {4,12,4,4,4,4,14},
    {14,17,1,2,4,8,31}, {30,1,1,14,1,1,30},
    {2,6,10,18,31,2,2}, {31,16,16,30,1,1,30},
    {14,16,16,30,17,17,14}, {31,1,2,4,8,8,8},
    {14,17,17,14,17,17,14}, {14,17,17,15,1,1,14}
};

static int field_ok(struct fb_bitfield f)
{
    return f.length <= 8 && f.offset < 32 &&
           f.length <= 32 - f.offset && !f.msb_right;
}
static uint32_t channel(unsigned n, struct fb_bitfield f)
{
    if (!f.length) return 0;
    return ((n * ((1u << f.length) - 1u) + 127u) / 255u) << f.offset;
}
static uint32_t rgb(const struct display *d, unsigned c)
{
    return channel((c >> 16) & 255, d->v.red) |
           channel((c >> 8) & 255, d->v.green) |
           channel(c & 255, d->v.blue) | channel(255, d->v.transp);
}

static int display_open(struct display *d, const char *device)
{
    uint64_t row, first, span;
    unsigned y;
    d->fd = open(device, O_RDWR | O_CLOEXEC);
    if (d->fd < 0) { perror(device); return -1; }
    if (ioctl(d->fd, FBIOGET_FSCREENINFO, &d->f) < 0 ||
        ioctl(d->fd, FBIOGET_VSCREENINFO, &d->v) < 0) {
        perror("framebuffer info"); return -1;
    }
    if (d->v.bits_per_pixel != 32 || d->v.grayscale ||
        d->f.type != FB_TYPE_PACKED_PIXELS ||
        d->f.visual != FB_VISUAL_TRUECOLOR ||
        !field_ok(d->v.red) || !field_ok(d->v.green) ||
        !field_ok(d->v.blue) || !field_ok(d->v.transp) ||
        !d->v.red.length || !d->v.green.length || !d->v.blue.length ||
        d->v.xres < 320 || d->v.yres < 180 ||
        !d->f.line_length || !d->f.smem_len ||
        (uint64_t)d->v.xoffset + d->v.xres > d->v.xres_virtual ||
        (uint64_t)d->v.yoffset + d->v.yres > d->v.yres_virtual) {
        fprintf(stderr, "Unsupported framebuffer format or geometry.\n");
        return -1;
    }
    row = (uint64_t)d->v.xres * 4;
    first = (uint64_t)d->v.yoffset * d->f.line_length +
            (uint64_t)d->v.xoffset * 4;
    span = (uint64_t)(d->v.yres - 1) * d->f.line_length;
    if ((uint64_t)d->v.xoffset * 4 + row > d->f.line_length ||
        first > d->f.smem_len || span > d->f.smem_len - first ||
        row > d->f.smem_len - first - span ||
        row * d->v.yres > SIZE_MAX) {
        fprintf(stderr, "Invalid framebuffer memory geometry.\n"); return -1;
    }
    d->row = (size_t)row; d->first = (size_t)first;
    d->map = mmap(NULL, d->f.smem_len, PROT_READ | PROT_WRITE,
                  MAP_SHARED, d->fd, 0);
    if (d->map == MAP_FAILED) { perror("mmap"); return -1; }
    d->save = malloc(d->row * d->v.yres);
    if (!d->save) { perror("malloc"); return -1; }
    for (y = 0; y < d->v.yres; ++y)
        memcpy(d->save + y * d->row,
               d->map + d->first + (size_t)y * d->f.line_length, d->row);
    return 0;
}

static void display_close(struct display *d)
{
    struct fb_var_screeninfo after;
    struct fb_fix_screeninfo f;
    unsigned y;
    if (d->save && d->map != MAP_FAILED) {
        if (ioctl(d->fd, FBIOGET_VSCREENINFO, &after) == 0 &&
            ioctl(d->fd, FBIOGET_FSCREENINFO, &f) == 0 &&
            after.xres == d->v.xres && after.yres == d->v.yres &&
            after.xoffset == d->v.xoffset && after.yoffset == d->v.yoffset &&
            after.bits_per_pixel == d->v.bits_per_pixel &&
            f.smem_len == d->f.smem_len && f.line_length == d->f.line_length) {
            for (y = 0; y < d->v.yres; ++y)
                memcpy(d->map + d->first + (size_t)y * d->f.line_length,
                       d->save + y * d->row, d->row);
        } else {
            fprintf(stderr, "Display geometry changed; snapshot not restored.\n");
        }
    }
    free(d->save);
    if (d->map != MAP_FAILED) munmap(d->map, d->f.smem_len);
    if (d->fd >= 0) close(d->fd);
}

/* Draw in a 640x360 logical coordinate system, scaled to the actual display. */
static void rect(struct display *d, unsigned x, unsigned y,
                 unsigned w, unsigned h, unsigned color)
{
    unsigned x0 = (unsigned)((uint64_t)x * d->v.xres / 640);
    unsigned x1 = (unsigned)((uint64_t)(x+w) * d->v.xres / 640);
    unsigned y0 = (unsigned)((uint64_t)y * d->v.yres / 360);
    unsigned y1 = (unsigned)((uint64_t)(y+h) * d->v.yres / 360);
    unsigned i, j;
    uint32_t p = rgb(d,color);
    if (x1 > d->v.xres) x1 = d->v.xres;
    if (y1 > d->v.yres) y1 = d->v.yres;
    for (j = y0; j < y1; ++j) {
        unsigned char *row = d->map + d->first + (size_t)j * d->f.line_length;
        for (i = x0; i < x1; ++i) memcpy(row + (size_t)i*4, &p, 4);
    }
}
static void label(struct display *d, unsigned x, unsigned y, unsigned scale,
                  const char *s, unsigned color)
{
    static const unsigned char dot[7]={0,0,0,0,0,6,6};
    static const unsigned char dash[7]={0,0,0,31,0,0,0};
    static const unsigned char colon[7]={0,6,6,0,6,6,0};
    static const unsigned char slash[7]={1,2,2,4,8,8,16};
    static const unsigned char plus[7]={0,4,4,31,4,4,0};
    for (; *s && x + 5 * scale <= 604; ++s, x += 6 * scale) {
        const unsigned char *glyph = NULL;
        unsigned i,j;
        if (*s >= 'A' && *s <= 'Z') glyph = letters[*s-'A'];
        if (*s >= '0' && *s <= '9') glyph = digits[*s-'0'];
        if (*s=='.') glyph=dot;
        if (*s=='-') glyph=dash;
        if (*s==':') glyph=colon;
        if (*s=='/') glyph=slash;
        if (*s=='+') glyph=plus;
        if (!glyph) continue;
        for (j=0;j<7;++j)
            for (i=0;i<5;++i)
                if (glyph[j] & (1u << (4-i)))
                    rect(d,x+i*scale,y+j*scale,scale,scale,color);
    }
}
#define MAX_TITLES 64
#define MAX_ARGS 16
#define ARG_SIZE 512

struct title {
    char name[256];
    char description[256];
    char source[32];
    char root[PATH_MAX];
    char path[PATH_MAX];
    int folder;
};

static struct title titles[MAX_TITLES];
static int count;

static int join(char *out, size_t cap, const char *base, const char *name)
{
    int n=snprintf(out,cap,"%s/%s",base,name);
    return n>=0 && (size_t)n<cap ? 0 : -1;
}

/* Only standalone, regular, little-endian ELF32 ARM files qualify as titles. */
static int is_arm_elf(const char *path)
{
    struct stat st;
    unsigned char h[20];
    int fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    ssize_t n;
    if (fd<0) return 0;
    if (fstat(fd,&st)<0 || !S_ISREG(st.st_mode)) { close(fd); return 0; }
    n=read(fd,h,sizeof(h));
    close(fd);
    return n==(ssize_t)sizeof(h) &&
           h[0]==0x7f && h[1]=='E' && h[2]=='L' && h[3]=='F' &&
           h[4]==1 && h[5]==1 && h[18]==40 && h[19]==0;
}
static int title_compare(const void *a, const void *b)
{
    const struct title *x=a,*y=b;
    int n=strcasecmp(x->name,y->name);
    return n?n:strcmp(x->path,y->path);
}
static void display_name(char *out, size_t size, const char *name)
{
    size_t i;
    for (i=0;i+1<size && name[i];++i) {
        unsigned char c=(unsigned char)name[i];
        out[i]=(char)((c<128 && (isalnum(c) || strchr(".-:/+",c)))?
                      toupper(c):' ');
    }
    out[i]=0;
}
/* Optional flat-title sidecar: fb_test.ini.
 * Title directory: metadata.ini. No shell syntax or executable metadata. */
static char *trim(char *s)
{
    char *end;
    while (*s && isspace((unsigned char)*s)) ++s;
    end=s+strlen(s);
    while (end>s && isspace((unsigned char)end[-1])) --end;
    *end=0;
    return s;
}

static void read_metadata(struct title *t)
{
    char path[PATH_MAX], line[1024];
    struct stat st;
    int fd, n;
    FILE *fp;
    if (t->folder) {
        if (join(path,sizeof(path),t->path,"metadata.ini")<0) return;
    } else {
        n=snprintf(path,sizeof(path),"%s.ini",t->path);
        if (n<0 || (size_t)n>=sizeof(path)) return;
    }
    fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if (fd<0) {
        if (errno!=ENOENT) perror(path);
        return;
    }
    if (fstat(fd,&st)<0 || !S_ISREG(st.st_mode) || st.st_size>4096) {
        close(fd); return;
    }
    fp=fdopen(fd,"r");
    if (!fp) { close(fd); return; }
    while (fgets(line,sizeof(line),fp)) {
        char *key,*value,*eq;
        if (!strchr(line,'\n') && !feof(fp)) {
            int c;
            while ((c=fgetc(fp))!=EOF && c!='\n') {}
            continue;
        }
        key=trim(line);
        if (!*key || *key=='#' || *key==';' || *key=='[') continue;
        eq=strchr(key,'=');
        if (!eq) continue;
        *eq=0;
        key=trim(key);
        value=trim(eq+1);
        if (!strcasecmp(key,"title") && *value)
            display_name(t->name,sizeof(t->name),value);
        else if (!strcasecmp(key,"description"))
            display_name(t->description,sizeof(t->description),value);
    }
    fclose(fp);
}

static void scan_root(const char *root, const char *source)
{
    DIR *dir=opendir(root);
    struct dirent *ent;
    if (!dir) {
        if (errno!=ENOENT && errno!=ENOTDIR) perror(root);
        return;
    }
    while (count<MAX_TITLES && (ent=readdir(dir))) {
        struct title *t=&titles[count];
        struct stat st;
        char entry[PATH_MAX];
        if (ent->d_name[0]=='.' ||
            join(t->path,sizeof(t->path),root,ent->d_name)<0 ||
            lstat(t->path,&st)<0) continue;
        t->folder=S_ISDIR(st.st_mode);
        if (t->folder) {
            if (join(entry,sizeof(entry),t->path,"launch")<0 ||
                !is_arm_elf(entry)) continue;
        } else if (!S_ISREG(st.st_mode) || !is_arm_elf(t->path)) continue;
        if (strlen(root)>=sizeof(t->root)) continue;
        memcpy(t->root,root,strlen(root)+1);
        display_name(t->source,sizeof(t->source),source);
        display_name(t->name,sizeof(t->name),ent->d_name);
        t->description[0]=0;
        read_metadata(t);
        ++count;
    }
    closedir(dir);
}

/* Only actual mounts matching THE A1200's /tmp/mnt/usbN naming scheme.
 * Do not treat the mount number as a physical USB port number. */
static int usb_mount(const char *path)
{
    static const char prefix[]="/tmp/mnt/usb";
    const char *n;
    if (strncmp(path,prefix,strlen(prefix))) return 0;
    n=path+strlen(prefix);
    if (!*n) return 0;
    for (; *n; ++n)
        if (*n<'0'||*n>'9') return 0;
    return 1;
}
/* Mount only USB-backed MBR partitions using the supported filesystems.
 * Existing stock mounts are never unmounted by this launcher. */
#define MAX_USB_MOUNTS 32
static char owned_mounts[MAX_USB_MOUNTS][64];
static int owned_count;

static uint16_t le16(const unsigned char *b)
{
    return (uint16_t)b[0] | ((uint16_t)b[1]<<8);
}
static uint32_t le32(const unsigned char *b)
{
    return (uint32_t)b[0] | ((uint32_t)b[1]<<8) |
           ((uint32_t)b[2]<<16) | ((uint32_t)b[3]<<24);
}
static int read_sector(const char *device, unsigned char sector[512])
{
    struct stat st;
    int fd=open(device,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    size_t total=0;
    if (fd<0) return -1;
    if (fstat(fd,&st)<0 || !S_ISBLK(st.st_mode)) { close(fd); return -1; }
    while (total<512) {
        ssize_t n=read(fd,sector+total,512-total);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) { close(fd); return -1; }
        total+=(size_t)n;
    }
    close(fd);
    return 0;
}
static int is_mbr(const unsigned char b[512])
{
    int valid=0;
    if (b[510]!=0x55 || b[511]!=0xaa) return 0;
    for (unsigned i=0;i<4;++i) {
        const unsigned char *entry=b+446+16*i;
        if (entry[4]==0xee) return 0; /* GPT protective MBR */
        if (entry[4] && le32(entry+8) && le32(entry+12)) valid=1;
    }
    return valid;
}
static const char *filesystem(const unsigned char b[512])
{
    unsigned bytes,cluster;
    if (b[510]!=0x55 || b[511]!=0xaa) return NULL;
    if (memcmp(b+3,"EXFAT   ",8)==0) return "exfat";
    /* FAT32 BPB: no fixed root directory and no 16-bit FAT size. */
    bytes=le16(b+11); cluster=b[13];
    if ((bytes==512||bytes==1024||bytes==2048||bytes==4096) &&
        cluster && !(cluster&(cluster-1)) && le16(b+14) &&
        b[16] && !le16(b+17) && !le16(b+22) &&
        le32(b+36) && le32(b+44)>=2)
        return "vfat";
    return NULL;
}
static int usb_backed(const char *path)
{
    const char *p=path;
    while ((p=strstr(p,"/usb"))!=NULL) {
        const char *n=p+4;
        if (*n>='0' && *n<='9') {
            do { ++n; } while (*n>='0' && *n<='9');
            if (*n=='/') return 1;
        }
        p+=4;
    }
    return 0;
}
/* Require a partition (not a whole disk), backed by a USB device.
 * Confirm the parent disk actually has a non-GPT MBR. */
static int supported_partition(const char *name, char *device,
                               size_t cap, const char **fstype)
{
    char sys[PATH_MAX], attr[PATH_MAX], resolved[PATH_MAX], disk[PATH_MAX];
    unsigned char b[512];
    char *p;
    if (strncmp(name,"sd",2) || join(sys,sizeof(sys),"/sys/class/block",name)<0 ||
        join(attr,sizeof(attr),sys,"partition")<0 || access(attr,F_OK)<0 ||
        !realpath(sys,resolved) || !usb_backed(resolved)) return 0;
    p=strrchr(resolved,'/');
    if (!p) return 0;
    *p=0;
    p=strrchr(resolved,'/');
    if (!p || join(disk,sizeof(disk),"/dev",p+1)<0 ||
        read_sector(disk,b)<0 || !is_mbr(b)) return 0;
    if (join(device,cap,"/dev",name)<0 ||
        read_sector(device,b)<0) return 0;
    *fstype=filesystem(b);
    return *fstype!=NULL;
}
/* Return 1 if mounted, 0 if free, -1 if the mount table is unavailable.
 * Match aliases to the same block device by its device number. */
static int already_mounted(const char *device,const char *target)
{
    FILE *fp=setmntent("/proc/mounts","r");
    struct mntent *m;
    struct stat dev,other;
    int have_dev=device && stat(device,&dev)==0 && S_ISBLK(dev.st_mode);
    int result=0;
    if (!fp) return -1;
    while ((m=getmntent(fp))!=NULL) {
        if ((target&&!strcmp(target,m->mnt_dir)) ||
            (device&&!strcmp(device,m->mnt_fsname)) ||
            (have_dev && !strncmp(m->mnt_fsname,"/dev/",5) &&
             stat(m->mnt_fsname,&other)==0 && S_ISBLK(other.st_mode) &&
             other.st_rdev==dev.st_rdev)) {
            result=1; break;
        }
    }
    endmntent(fp);
    return result;
}
static int ensure_dir(const char *path)
{
    struct stat st;
    if (mkdir(path,0755)<0 && errno!=EEXIST) return -1;
    return lstat(path,&st)==0 && S_ISDIR(st.st_mode)?0:-1;
}
static void release_owned_mounts(void)
{
    int retained=0;
    for (int i=0;i<owned_count;++i) {
        if (umount(owned_mounts[i])<0 && errno!=EINVAL && errno!=ENOENT) {
            perror(owned_mounts[i]);
            if (retained!=i)
                memcpy(owned_mounts[retained],owned_mounts[i],
                       sizeof(owned_mounts[0]));
            ++retained;
        } else {
            rmdir(owned_mounts[i]); /* only an empty mount directory */
        }
    }
    owned_count=retained;
}
static void mount_usb_partitions(void)
{
    DIR *dir;
    struct dirent *ent;
    /* Refresh our own mounts, including disconnected or reinserted media.
     * Leave all mounts created by Manhattan untouched. */
    release_owned_mounts();
    if (stopping || ensure_dir("/tmp/mnt")<0) return;
    dir=opendir("/sys/class/block");
    if (!dir) { perror("/sys/class/block"); return; }
    while (!stopping && owned_count<MAX_USB_MOUNTS && (ent=readdir(dir))) {
        char dev[PATH_MAX], target[64];
        const char *type;
        int found=0;
        if (!supported_partition(ent->d_name,dev,sizeof(dev),&type) ||
            already_mounted(dev,NULL)!=0) continue;
        for (int i=0;i<MAX_USB_MOUNTS;++i) {
            snprintf(target,sizeof(target),"/tmp/mnt/usb%d",i);
            if (already_mounted(NULL,target)==0 &&
                ensure_dir(target)==0) { found=1; break; }
        }
        if (!found) continue;
        if (mount(dev,target,type,
                  MS_RDONLY|MS_NOSUID|MS_NODEV|MS_NOEXEC|MS_NOATIME,
                  NULL)<0) {
            perror(dev); rmdir(target); continue;
        }
        snprintf(owned_mounts[owned_count++],sizeof(owned_mounts[0]),
                 "%s",target);
        printf("Mounted %s (%s) on %s [read-only]\n",dev,type,target);
        fflush(stdout);
    }
    closedir(dir);
}

static void scan(const char *override)
{
    count=0;
    if (override) {
        scan_root(override,"CUSTOM");
    } else {
        mount_usb_partitions();
        FILE *mounts=setmntent("/proc/mounts","r");
        struct mntent *m;
        char seen[MAX_TITLES][32];
        int num_seen=0;
        if (!mounts) perror("/proc/mounts");
        else {
            while ((m=getmntent(mounts))!=NULL && count<MAX_TITLES) {
                char root[PATH_MAX];
                const char *source;
                int duplicate=0;
                if (!usb_mount(m->mnt_dir) ||
                    (strcmp(m->mnt_type,"exfat") && strcmp(m->mnt_type,"vfat")))
                    continue;
                source=strrchr(m->mnt_dir,'/')+1;
                if (strlen(source)>=sizeof(seen[0])) continue;
                for (int i=0;i<num_seen;++i)
                    if (!strcmp(seen[i],source)) duplicate=1;
                if (duplicate || num_seen>=MAX_TITLES) continue;
                memcpy(seen[num_seen++],source,strlen(source)+1);
                if (join(root,sizeof(root),m->mnt_dir,"homebrew")<0) continue;
                scan_root(root,source);
            }
            endmntent(mounts);
        }
    }
    qsort(titles,(size_t)count,sizeof(titles[0]),title_compare);
    printf("Discovered %d USB homebrew title(s)\n",count);
    for (int i=0;i<count;++i)
        printf("  %s [%s]%s%s\n",titles[i].name,titles[i].source,
               titles[i].description[0]?" - ":"",titles[i].description);
}

static const char *menu_title(int index,char *out,size_t cap)
{
    const struct title *t=&titles[index];
    int duplicate=(index>0&&!strcasecmp(t->name,titles[index-1].name))||
                  (index+1<count&&!strcasecmp(t->name,titles[index+1].name));
    if (!duplicate) return t->name;
    /* Keep the source visible even for a long title. */
    snprintf(out,cap,"%.20s / %.7s",t->name,t->source);
    return out;
}

/* Wrap descriptions into two card lines (45 glyphs at scale 2). */
static void description(struct display *d, unsigned y, const char *s)
{
    char line[46];
    size_t len, take;
    for (unsigned row=0;row<2 && *s;++row) {
        while (*s==' ') ++s;
        len=strlen(s);
        if (!len) break;
        take=len<45?len:45;
        if (len>45 && row==0) {
            size_t split=take;
            while (split>0 && s[split]!=' ') --split;
            if (split>0) take=split;
        }
        if (len>45 && row==1) {
            take=42;
            memcpy(line,s,take);
            memcpy(line+take,"...",4);
        } else {
            memcpy(line,s,take);
            line[take]=0;
        }
        label(d,56,y+15*row,2,line,0xb4c9ce);
        s+=take;
    }
}

static void menu(struct display *d, int selected, int failed)
{
    int start=selected>=3?selected-2:0;
    rect(d,0,0,640,360,0x14202a);
    rect(d,36,26,8,36,0x65d8c4);
    label(d,56,26,5,"A1200",0xf0f5f5);
    label(d,56,69,2,"HOMEBREW LAUNCHER",0xa3b6bf);
    for (int i=0;i<3 && start+i<=count;++i) {
        int item=start+i;
        char disambiguated[64];
        unsigned y=100+68u*(unsigned)i;
        rect(d,36,y,568,65,item==selected?0x65d8c4:0x3a4b58);
        rect(d,39,y+3,562,59,item==selected?0x253f49:0x202e39);
        label(d,56,y+7,3,item==0?"AMIGA":menu_title(item-1,disambiguated,sizeof(disambiguated)),0xffffff);
        description(d,y+30,item==0?"RETURN TO STOCK CAROUSEL":titles[item-1].description);
    }
    if (!count)
        label(d,36,185,2,"NO USB HOMEBREW TITLES FOUND",0xb4c9ce);
    label(d,36,325,2,failed?"TITLE FAILED  SEE SERIAL CONSOLE":
          "UP DOWN  ENTER  F5 REFRESH  ESC BACK",failed?0xff9477:0xc0d0d4);
}

static int copy_executable(const char *source, const char *dest)
{
    unsigned char buf[16384];
    int in=-1,out=-1,rc=-1;
    struct stat st;
    ssize_t n;
    size_t total=0;
    in=open(source,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if (in<0) { perror(source); goto end; }
    if (fstat(in,&st)<0 || !S_ISREG(st.st_mode) || st.st_size<=0 ||
        st.st_size>128*1024*1024) {
        fprintf(stderr,"Title is not a regular file or exceeds the 128 MiB limit.\n");
        goto end;
    }
    out=open(dest,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0700);
    if (out<0) { perror(dest); goto end; }
    while ((n=read(in,buf,sizeof(buf)))!=0) {
        ssize_t offset=0,w;
        if (n<0) { if (errno==EINTR) continue; perror("read title"); goto end; }
        total+=(size_t)n;
        if (total>128*1024*1024) goto end;
        while (offset<n) {
            w=write(out,buf+offset,(size_t)(n-offset));
            if (w<0 && errno==EINTR) continue;
            if (w<=0) { perror("write staged title"); goto end; }
            offset+=w;
        }
    }
    if (fchmod(out,0700)<0) { perror("fchmod"); goto end; }
    rc=0;
end:
    if (in>=0) close(in);
    if (out>=0 && close(out)<0) { perror("close staged title"); rc=-1; }
    if (rc && out>=0) unlink(dest);
    return rc;
}

/* Arguments are literal, one per line. No shell evaluation or command strings. */
static int read_args(const char *path, char storage[MAX_ARGS][ARG_SIZE],
                     char **argv)
{
    char line[ARG_SIZE+2];
    int fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK), n=0;
    FILE *fp;
    struct stat st;
    if (fd<0) {
        if (errno==ENOENT) { argv[1]=NULL; return 0; }
        perror(path); return -1;
    }
    if (fstat(fd,&st)<0 || !S_ISREG(st.st_mode)) { close(fd); return -1; }
    fp=fdopen(fd,"r");
    if (!fp) { close(fd); return -1; }
    while (fgets(line,sizeof(line),fp)) {
        size_t len=strcspn(line,"\r\n");
        if (len>=ARG_SIZE || (!strchr(line,'\n') && !feof(fp))) {
            fprintf(stderr,"Argument line too long: %s\n",path); fclose(fp); return -1;
        }
        line[len]=0;
        if (!len || line[0]=='#') continue;
        if (n>=MAX_ARGS) { fprintf(stderr,"Too many title arguments.\n"); fclose(fp); return -1; }
        memcpy(storage[n],line,len+1);
        argv[n+1]=storage[n]; ++n;
    }
    if (ferror(fp)) { fclose(fp); return -1; }
    fclose(fp);
    argv[n+1]=NULL;
    return 0;
}
static int display_unchanged(const struct display *d)
{
    struct fb_var_screeninfo v;
    struct fb_fix_screeninfo f;
    return ioctl(d->fd, FBIOGET_VSCREENINFO, &v)==0 &&
           ioctl(d->fd, FBIOGET_FSCREENINFO, &f)==0 &&
           v.xres==d->v.xres && v.yres==d->v.yres &&
           v.xoffset==d->v.xoffset && v.yoffset==d->v.yoffset &&
           v.bits_per_pixel==d->v.bits_per_pixel &&
           f.smem_len==d->f.smem_len && f.line_length==d->f.line_length;
}

static int run_title(const struct title *t)
{
    char staged_dir[]="/tmp/a1200-title-XXXXXX";
    char exe[PATH_MAX], argsfile[PATH_MAX], staged[PATH_MAX];
    char arg_storage[MAX_ARGS][ARG_SIZE];
    char *args[MAX_ARGS+2];
    const char *cwd=t->folder?t->path:t->root;
    int status,rc=-1,n;
    pid_t child;
    if (t->folder) {
        if (join(exe,sizeof(exe),t->path,"launch")<0 ||
            join(argsfile,sizeof(argsfile),t->path,"args.txt")<0) return -1;
    } else {
        n=snprintf(exe,sizeof(exe),"%s",t->path);
        if (n<0 || (size_t)n>=sizeof(exe)) return -1;
        n=snprintf(argsfile,sizeof(argsfile),"%s.args",t->path);
        if (n<0 || (size_t)n>=sizeof(argsfile)) return -1;
    }
    if (!is_arm_elf(exe) || read_args(argsfile,arg_storage,args)<0) return -1;
    if (!mkdtemp(staged_dir)) { perror("mkdtemp"); return -1; }
    if (join(staged,sizeof(staged),staged_dir,"launch")<0) {
        rmdir(staged_dir); return -1;
    }
    if (copy_executable(exe,staged)<0 || !is_arm_elf(staged)) goto done;
    if (stopping) goto done;
    args[0]=staged;
    printf("Launching %s from %s\n",t->name,cwd);
    fflush(stdout);
    child=fork();
    if (child<0) { perror("fork"); goto done; }
    if (child==0) {
        if (chdir(cwd)<0) { perror(cwd); _exit(126); }
        execv(staged,args);
        perror(staged);
        _exit(127);
    }
    for (;;) {
        if (stopping) kill(child,SIGTERM);
        if (waitpid(child,&status,0)==child) break;
        if (errno!=EINTR) { perror("waitpid"); goto done; }
    }
    rc=WIFEXITED(status)&&WEXITSTATUS(status)==0?0:-1;
done:
    unlink(staged);
    rmdir(staged_dir);
    return rc;
}

int main(int argc, char **argv)
{
    const char *device="/dev/fb0", *input="/dev/input/event0";
    const char *root=NULL; /* NULL: discover all mounted USB drives */
    struct display d={.fd=-1,.map=MAP_FAILED};
    struct sigaction sa={0};
    struct pollfd pfd;
    struct input_event ev;
    int keyboard=-1,grabbed=0,selected=0,failed=0,rc=1;
    if (argc>4) {
        fprintf(stderr,"Usage: launcher [homebrew-directory [framebuffer [keyboard]]]\n");
        return 1;
    }
    if (argc>1) root=argv[1];
    if (argc>2) device=argv[2];
    if (argc>3) input=argv[3];
    sa.sa_handler=stop; sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT,&sa,NULL)<0 || sigaction(SIGTERM,&sa,NULL)<0 ||
        sigaction(SIGHUP,&sa,NULL)<0) { perror("sigaction"); return 1; }
    keyboard=open(input,O_RDONLY|O_NONBLOCK|O_CLOEXEC);
    if (keyboard<0) { perror(input); goto out; }
    if (ioctl(keyboard,EVIOCGRAB,1)<0) { perror("EVIOCGRAB"); goto out; }
    grabbed=1;
    if (display_open(&d,device)<0) goto out;
    scan(root);
    printf("Launcher active; ESC returns to carousel.\n");
    pfd.fd=keyboard; pfd.events=POLLIN;
    menu(&d,selected,failed);
    rc=0;
    while (!stopping) {
        int n=poll(&pfd,1,250);
        if (n<0) { if (errno==EINTR) continue; perror("poll"); rc=1; break; }
        if (!n) continue;
        if (pfd.revents&(POLLERR|POLLHUP|POLLNVAL)) { rc=1; break; }
        if (!(pfd.revents&POLLIN)) continue;
        ssize_t nr=read(keyboard,&ev,sizeof(ev));
        if (nr<0 && (errno==EAGAIN||errno==EINTR)) continue;
        if (nr!=(ssize_t)sizeof(ev)) { rc=1; break; }
        if (ev.type!=EV_KEY||ev.value!=1) continue;
        if (ev.code==KEY_ESC) break;
        if (ev.code==KEY_F5) {
            scan(root); selected=0; failed=0; menu(&d,selected,failed);
        } else if (ev.code==KEY_UP||ev.code==KEY_DOWN) {
            selected=(selected+(ev.code==KEY_UP?count:1))%(count+1);
            failed=0; menu(&d,selected,failed);
        } else if (ev.code==KEY_ENTER||ev.code==KEY_KPENTER) {
            if (!selected) break;
            /* Release the grab so the title can receive native input. */
            if (ioctl(keyboard,EVIOCGRAB,0)<0) { perror("release keyboard"); rc=1; break; }
            grabbed=0;
            failed=run_title(&titles[selected-1])<0;
            if (stopping) break;
            if (!display_unchanged(&d)) {
                fprintf(stderr,"Title changed framebuffer geometry; returning to carousel.\n");
                rc=1; break;
            }
            if (ioctl(keyboard,EVIOCGRAB,1)<0) { perror("re-grab keyboard"); rc=1; break; }
            grabbed=1;
            while (read(keyboard,&ev,sizeof(ev))==(ssize_t)sizeof(ev)) {}
            menu(&d,selected,failed);
        }
    }
out:
    release_owned_mounts();
    display_close(&d);
    if (grabbed) ioctl(keyboard,EVIOCGRAB,0);
    if (keyboard>=0) close(keyboard);
    return rc;
}
