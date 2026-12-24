/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (c) 2026 kougyokugentou */

/* Recognize an explicitly selected Return to Homebrew ADF in the stock
 * carousel. No stock binary, emulator configuration or NAND write is needed
 * at runtime. Only the dedicated blank ADF session may be terminated. */
#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LAUNCHER "/usr/local/bin/hblauncher"
#define LOCKFILE "/tmp/hbsupervisor.lock"
#define CMD_MAX 16384
#define TRIGGER_SIZE 901120

static volatile sig_atomic_t stopping;
static void stop(int sig) { (void)sig; stopping=1; }

struct process {
    pid_t pid, ppid;
    unsigned long long start;
    char state;
};
enum role { OTHER, MANHATTAN, HELPER, AMIBERRY, LAUNCHER_ROLE };

static void sleep_ms(long ms)
{
    struct timespec delay={ms/1000,(ms%1000)*1000000};
    while (!stopping && nanosleep(&delay,&delay)<0 && errno==EINTR) {}
}

/* Bounded reads; reject truncated /proc data instead of interpreting it. */
static int read_proc(pid_t pid, const char *name, char *out, size_t cap)
{
    char path[128];
    size_t len=0;
    int fd;
    if (pid<=1 || cap<2) return -1;
    snprintf(path,sizeof(path),"/proc/%ld/%s",(long)pid,name);
    fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if (fd<0) return -1;
    while (len<cap-1) {
        ssize_t n=read(fd,out+len,cap-1-len);
        if (n<0 && errno==EINTR) continue;
        if (n<0) { close(fd); return -1; }
        if (!n) break;
        len+=(size_t)n;
    }
    if (len==cap-1) {
        char extra;
        ssize_t n;
        do { n=read(fd,&extra,1); } while (n<0 && errno==EINTR);
        if (n!=0) { close(fd); return -1; }
    }
    close(fd);
    out[len]=0;
    return (int)len;
}

static int read_process(pid_t pid, struct process *p)
{
    char buf[4096],*end,*save,*token;
    long parent;
    if (read_proc(pid,"stat",buf,sizeof(buf))<=0) return 0;
    end=strrchr(buf,')'); /* comm may itself contain spaces or parentheses */
    if (!end || end[1]!=' ' || !end[2] || end[3]!=' ') return 0;
    p->pid=pid; p->state=end[2];
    token=strtok_r(end+4," ",&save);
    if (!token) return 0;
    errno=0; parent=strtol(token,&end,10);
    if (errno || *end || parent<0 || parent>INT_MAX) return 0;
    p->ppid=(pid_t)parent;
    for (int field=5;field<=22;++field) {
        token=strtok_r(NULL," ",&save);
        if (!token) return 0;
    }
    errno=0; p->start=strtoull(token,&end,10);
    return !errno && !*end && p->start!=0;
}

static enum role process_role(pid_t pid)
{
    char link[64],exe[PATH_MAX];
    struct stat st;
    ssize_t n;
    if (pid<=1) return OTHER;
    snprintf(link,sizeof(link),"/proc/%ld",(long)pid);
    if (stat(link,&st)<0 || st.st_uid!=0) return OTHER;
    snprintf(link,sizeof(link),"/proc/%ld/exe",(long)pid);
    n=readlink(link,exe,sizeof(exe)-1);
    if (n<=0 || n==(ssize_t)sizeof(exe)-1) return OTHER;
    exe[n]=0;
    if (!strcmp(exe,"/usr/bin/manhattan")) return MANHATTAN;
    if (!strcmp(exe,"/usr/bin/privhelperd")) return HELPER;
    if (!strcmp(exe,"/usr/bin/amiberry") ||
        !strcmp(exe,"/emulator/usr/bin/amiberry")) return AMIBERRY;
    if (!strcmp(exe,LAUNCHER)) return LAUNCHER_ROLE;
    return OTHER;
}

static int alive(const struct process *p, struct process *now)
{
    return read_process(p->pid,now) && now->start==p->start &&
           now->state!='Z' && now->state!='X';
}

static int matches(const struct process *p, enum role role)
{
    struct process now;
    return alive(p,&now) && process_role(p->pid)==role;
}

static int is_number(const char *s)
{
    if (!*s) return 0;
    for (;*s;++s) if (*s<'0' || *s>'9') return 0;
    return 1;
}

/* Return a unique live process of the requested role. Fail closed when
 * procfs cannot be inspected or more than one candidate exists. */
static int find_unique(enum role role, struct process *result)
{
    DIR *dir=opendir("/proc");
    struct dirent *ent;
    int count=0;
    if (!dir) return -1;
    for (;;) {
        struct process p;
        long value;
        errno=0;
        ent=readdir(dir);
        if (!ent) {
            if (errno) count=-1;
            break;
        }
        if (!is_number(ent->d_name)) continue;
        errno=0; value=strtol(ent->d_name,NULL,10);
        if (errno || value<=1 || value>INT_MAX) continue;
        if (process_role((pid_t)value)!=role ||
            !read_process((pid_t)value,&p) || p.state=='Z' || p.state=='X')
            continue;
        if (++count==1) *result=p;
        else break;
    }
    closedir(dir);
    return count;
}

static int trigger_path(const char *s)
{
    static const char prefix[]="/tmp/mnt/usb";
    const char *p;
    if (strncmp(s,prefix,sizeof(prefix)-1)) return 0;
    p=s+sizeof(prefix)-1;
    if (*p<'0' || *p>'9') return 0;
    do { ++p; } while (*p>='0' && *p<='9');
    return !strcmp(p,"/Programs/Return to Homebrew.adf");
}

/* /proc/PID/cmdline contains NUL-separated arguments, not shell text.
 * Match the verified ADF argument and corresponding --config pair exactly.
 * No shell, substring matching or filenames interpreted as commands. */
static int parse_trigger(const char *buf, size_t len, char *out, size_t cap)
{
    const char *adf=NULL,*cfg=NULL,*p=buf,*end=buf+len,*nul;
    size_t stem;
    if (!len || buf[len-1]!=0) return 0;
    nul=memchr(p,0,(size_t)(end-p));
    if (!nul || strcmp(p,"/usr/bin/amiberry")) return 0;
    p=nul+1;
    while (p<end) {
        const char *arg=p;
        nul=memchr(p,0,(size_t)(end-p));
        if (!nul) return 0;
        p=nul+1;
        if (!strcmp(arg,"--autoload")) return 0;
        if (!strcmp(arg,"-0") || !strcmp(arg,"--config")) {
            if (p>=end) return 0;
            nul=memchr(p,0,(size_t)(end-p));
            if (!nul) return 0;
            if (!strcmp(arg,"-0")) {
                if (adf) return 0;
                adf=p;
            } else {
                if (cfg) return 0;
                cfg=p;
            }
            p=nul+1;
        }
    }
    if (!adf || !cfg || !trigger_path(adf)) return 0;
    stem=strlen(adf)-4;
    if (strncmp(adf,cfg,stem) || strcmp(cfg+stem,".uae")) return 0;
    if (strlen(adf)>=cap) return 0;
    memcpy(out,adf,strlen(adf)+1);
    return 1;
}

struct request {
    struct process manhattan, helper, emulator;
    char path[PATH_MAX];
};

static int read_trigger(pid_t pid, char *path, size_t cap)
{
    char buf[CMD_MAX];
    struct stat st;
    int n=read_proc(pid,"cmdline",buf,sizeof(buf));
    if (n<=0 || !parse_trigger(buf,(size_t)n,path,cap)) return 0;
    /* A dedicated 880 KiB ADF, not an arbitrary path or symlink. */
    return lstat(path,&st)==0 && S_ISREG(st.st_mode) &&
           st.st_size==TRIGGER_SIZE;
}

static int find_request(struct request *r)
{
    return find_unique(AMIBERRY,&r->emulator)==1 &&
           read_trigger(r->emulator.pid,r->path,sizeof(r->path)) &&
           read_process(r->emulator.ppid,&r->helper) &&
           matches(&r->helper,HELPER) &&
           find_unique(MANHATTAN,&r->manhattan)==1 &&
           r->helper.ppid==r->manhattan.pid;
}

static int same(const struct process *a,const struct process *b)
{
    return a->pid==b->pid && a->start==b->start;
}

static int request_still_valid(const struct request *r)
{
    struct request current;
    return find_request(&current) &&
           same(&r->emulator,&current.emulator) &&
           same(&r->helper,&current.helper) &&
           same(&r->manhattan,&current.manhattan) &&
           !strcmp(r->path,current.path);
}

static int has_framebuffer(pid_t pid)
{
    char path[128],target[PATH_MAX];
    DIR *dir;
    struct dirent *ent;
    int found=0;
    snprintf(path,sizeof(path),"/proc/%ld/fd",(long)pid);
    dir=opendir(path);
    if (!dir) return 0;
    while ((ent=readdir(dir))) {
        ssize_t n;
        if (!is_number(ent->d_name)) continue;
        n=readlinkat(dirfd(dir),ent->d_name,target,sizeof(target)-1);
        if (n<0) continue;
        target[n]=0;
        if (!strcmp(target,"/dev/fb0")) { found=1; break; }
    }
    closedir(dir);
    return found;
}

static int signal_process(const struct process *p,enum role role,int sig)
{
    if (!matches(p,role)) return -1;
    return kill(p->pid,sig);
}

/* Wait until both the emulator and its helper have exited. No SIGKILL
 * escalation: a timeout leaves the stock interface in control. */
static int wait_for_exit(const struct request *r)
{
    struct process now;
    for (int i=0;i<100 && !stopping;++i) {
        if (!alive(&r->emulator,&now) && !alive(&r->helper,&now)) return 0;
        sleep_ms(100);
    }
    return -1;
}

static int no_active_sessions(void)
{
    struct process ignored;
    return find_unique(AMIBERRY,&ignored)==0 &&
           find_unique(HELPER,&ignored)==0 &&
           find_unique(LAUNCHER_ROLE,&ignored)==0;
}

static int handoff(const struct process *manhattan)
{
    struct process current,unique;
    pid_t child=-1;
    int rc=-1, status=0, sent_term=0, stopped=0, ready=0;
    if (stopping || !no_active_sessions() ||
        find_unique(MANHATTAN,&unique)!=1 || !same(manhattan,&unique) ||
        !alive(manhattan,&current) || current.state=='T' ||
        current.state=='t' || !has_framebuffer(manhattan->pid)) {
        fprintf(stderr,"Cannot safely hand off: stock carousel not ready.\n");
        return -1;
    }
    if (signal_process(manhattan,MANHATTAN,SIGSTOP)<0) {
        perror("Suspend Manhattan"); return -1;
    }
    stopped=1;
    for (int i=0;i<20 && !stopping;++i) {
        if (!alive(manhattan,&current)) break;
        if (current.state=='T' || current.state=='t') { ready=1; break; }
        sleep_ms(50);
    }
    if (!ready || stopping || !no_active_sessions()) goto done;
    child=fork();
    if (child<0) { perror("fork hblauncher"); goto done; }
    if (!child) {
        struct sigaction sa={0};
        sa.sa_handler=SIG_DFL; sigemptyset(&sa.sa_mask);
        sigaction(SIGINT,&sa,NULL); sigaction(SIGTERM,&sa,NULL);
        sigaction(SIGHUP,&sa,NULL);
        execl(LAUNCHER,LAUNCHER,(char *)NULL);
        perror(LAUNCHER);
        _exit(127);
    }
    printf("Homebrew Launcher started (PID %ld).\n",(long)child);
    fflush(stdout);
    for (;;) {
        pid_t w=waitpid(child,&status,WNOHANG);
        if (w==child) {
            rc=WIFEXITED(status)&&WEXITSTATUS(status)==0?0:-1;
            break;
        }
        if (w<0 && errno!=EINTR) { perror("waitpid hblauncher"); break; }
        if (stopping && !sent_term) {
            kill(child,SIGTERM);
            sent_term=1;
        }
        sleep_ms(100);
        /* On shutdown sleep_ms returns immediately; avoid busy-looping while
         * hblauncher handles its termination and restores the framebuffer. */
        if (stopping) {
            struct timespec delay={0,100000000};
            nanosleep(&delay,NULL);
        }
    }
done:
    if (stopped) {
        if (signal_process(manhattan,MANHATTAN,SIGCONT)<0) {
            fprintf(stderr,"Could not resume Manhattan; check carousel.\n");
            rc=-1;
        } else {
            printf("Manhattan resumed.\n");
            fflush(stdout);
        }
    }
    return rc;
}

static int acquire_lock(void)
{
    struct stat st;
    int fd=open(LOCKFILE,O_RDWR|O_CREAT|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK,0600);
    if (fd<0) return -1;
    if (fstat(fd,&st)<0 || !S_ISREG(st.st_mode) || st.st_uid!=0 ||
        st.st_nlink!=1 || flock(fd,LOCK_EX|LOCK_NB)<0) {
        close(fd); return -1;
    }
    return fd;
}

/* Preserve the original init script's startup behavior: wait for Manhattan
 * to own the framebuffer and the keyboard to appear, then allow five more
 * seconds for initialization. On failure, leave the stock carousel alone. */
static int boot_handoff(void)
{
    struct process manhattan;
    struct stat st;
    printf("Waiting for the stock carousel to initialize.\n");
    fflush(stdout);
    for (int tries=0;tries<30 && !stopping;++tries) {
        if (find_unique(MANHATTAN,&manhattan)==1 &&
            stat("/dev/input/event0",&st)==0 && S_ISCHR(st.st_mode) &&
            has_framebuffer(manhattan.pid) && no_active_sessions()) {
            sleep_ms(5000);
            return stopping?-1:handoff(&manhattan);
        }
        sleep_ms(1000);
    }
    if (!stopping) fprintf(stderr,"Stock carousel not ready at boot; monitoring only.\n");
    return -1;
}

int main(int argc,char **argv)
{
    int once=0,dry=0,boot=0,lockfd,rc=0;
    struct sigaction sa={0};
    struct process last={0};
    for (int i=1;i<argc;++i) {
        if (!strcmp(argv[i],"--once")) once=1;
        else if (!strcmp(argv[i],"--dry-run")) dry=1;
        else if (!strcmp(argv[i],"--boot")) boot=1;
        else {
            fprintf(stderr,"Usage: hbsupervisor [--boot | --once | --dry-run]\n");
            return 2;
        }
    }
    if (boot && (once || dry)) {
        fprintf(stderr,"--boot cannot be combined with --once or --dry-run.\n");
        return 2;
    }
    if (geteuid()!=0) { fprintf(stderr,"Root required.\n"); return 1; }
    if (!dry && access(LAUNCHER,X_OK)<0) { perror(LAUNCHER); return 1; }
    lockfd=acquire_lock();
    if (lockfd<0) {
        fprintf(stderr,"Cannot acquire supervisor lock: another instance or unsafe lock file.\n");
        return 1;
    }
    sa.sa_handler=stop; sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT,&sa,NULL)<0 || sigaction(SIGTERM,&sa,NULL)<0 ||
        sigaction(SIGHUP,&sa,NULL)<0) { perror("sigaction"); close(lockfd); return 1; }
    if (boot && boot_handoff()<0 && !stopping)
        fprintf(stderr,"Initial Homebrew launch was unsuccessful; monitoring only.\n");
    printf("Watching for Programs/Return to Homebrew.adf%s.\n",dry?" (dry run)":"");
    fflush(stdout);
    while (!stopping) {
        struct request r;
        if (!find_request(&r) || same(&last,&r.emulator)) {
            sleep_ms(250); continue;
        }
        last=r.emulator;
        printf("Return request: %s\nManhattan=%ld helper=%ld Amiberry=%ld\n",
               r.path,(long)r.manhattan.pid,(long)r.helper.pid,(long)r.emulator.pid);
        fflush(stdout);
        if (dry) break;
        {
            struct process active,now;
            if (!request_still_valid(&r) ||
                !alive(&r.manhattan,&now) ||
                now.state=='T' || now.state=='t' ||
                !has_framebuffer(r.manhattan.pid) ||
                find_unique(LAUNCHER_ROLE,&active)!=0 ||
                signal_process(&r.emulator,AMIBERRY,SIGTERM)<0) {
                fprintf(stderr,"Return request changed or carousel not ready; no handoff.\n");
                rc=1;
            } else if (wait_for_exit(&r)<0) {
                fprintf(stderr,"Emulator/helper did not exit; no handoff.\n");
                rc=1;
            } else {
                /* Give Manhattan a moment to finish restoring its display. */
                sleep_ms(500);
                rc=handoff(&r.manhattan)<0?1:0;
            }
        }
        if (once) break;
    }
    close(lockfd);
    return rc;
}
