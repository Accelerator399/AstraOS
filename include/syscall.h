#ifndef ASTRA_SYSCALL_H
#define ASTRA_SYSCALL_H

#include "types.h"
#include "arch.h"
#include "fs.h"

/* Linux asm-generic/unistd.h syscall numbers (identical for RISC-V64 and LoongArch64!) */
#define SYS_setxattr        5
#define SYS_lsetxattr       6
#define SYS_fsetxattr       7
#define SYS_getxattr        8
#define SYS_lgetxattr       9
#define SYS_fgetxattr       10
#define SYS_listxattr       11
#define SYS_llistxattr      12
#define SYS_flistxattr      13
#define SYS_removexattr     14
#define SYS_lremovexattr    15
#define SYS_fremovexattr    16
#define SYS_getcwd          17
#define SYS_eventfd2        19
#define SYS_epoll_create1   20
#define SYS_epoll_ctl       21
#define SYS_epoll_pwait     22
#define SYS_dup             23
#define SYS_dup3            24
#define SYS_fcntl           25
#define SYS_inotify_init1   26
#define SYS_inotify_add_watch 27
#define SYS_inotify_rm_watch  28
#define SYS_ioctl           29
#define SYS_flock           32
#define SYS_mknodat         33
#define SYS_mkdirat         34
#define SYS_unlinkat        35
#define SYS_symlinkat       36
#define SYS_linkat          37
#define SYS_renameat        38
#define SYS_umount2         39
#define SYS_mount           40
#define SYS_statfs          43
#define SYS_fstatfs         44
#define SYS_truncate        45
#define SYS_ftruncate       46
#define SYS_fallocate       47
#define SYS_faccessat       48
#define SYS_chdir           49
#define SYS_fchdir          50
#define SYS_chroot          51
#define SYS_fchmod          52
#define SYS_fchmodat        53
#define SYS_fchownat        54
#define SYS_fchown          55
#define SYS_openat          56
#define SYS_close           57
#define SYS_pipe2           59
#define SYS_getdents64      61
#define SYS_lseek           62
#define SYS_read            63
#define SYS_write           64
#define SYS_readv           65
#define SYS_writev          66
#define SYS_pread64         67
#define SYS_pwrite64        68
#define SYS_preadv          69
#define SYS_pwritev         70
#define SYS_sendfile        71
#define SYS_pselect6        72
#define SYS_ppoll           73
#define SYS_signalfd4       74
#define SYS_vmsplice        75
#define SYS_splice          76
#define SYS_tee             77
#define SYS_readlinkat      78
#define SYS_fstatat         79
#define SYS_fstat           80
#define SYS_sync            81
#define SYS_fsync           82
#define SYS_fdatasync       83
#define SYS_timerfd_create  85
#define SYS_timerfd_settime 86
#define SYS_timerfd_gettime 87
#define SYS_utimensat       88
#define SYS_capget          90
#define SYS_capset          91
#define SYS_personality     92
#define SYS_exit            93
#define SYS_exit_group      94
#define SYS_waitid          95
#define SYS_set_tid_address 96
#define SYS_unshare         97
#define SYS_futex           98
#define SYS_set_robust_list 99
#define SYS_get_robust_list 100
#define SYS_nanosleep       101
#define SYS_getitimer       102
#define SYS_setitimer       103
#define SYS_timer_create    107
#define SYS_timer_gettime   108
#define SYS_timer_getoverrun 109
#define SYS_timer_settime   110
#define SYS_timer_delete    111
#define SYS_clock_settime   112
#define SYS_clock_gettime   113
#define SYS_clock_getres    114
#define SYS_clock_nanosleep 115
#define SYS_syslog          116
#define SYS_ptrace          117
#define SYS_sched_setparam  118
#define SYS_sched_setscheduler 119
#define SYS_sched_getscheduler 120
#define SYS_sched_getparam  121
#define SYS_sched_setaffinity 122
#define SYS_sched_getaffinity 123
#define SYS_sched_yield     124
#define SYS_sched_get_priority_max 125
#define SYS_sched_get_priority_min 126
#define SYS_sched_rr_get_interval  127
#define SYS_kill            129
#define SYS_tkill           130
#define SYS_tgkill          131
#define SYS_sigaltstack     132
#define SYS_rt_sigsuspend   133
#define SYS_rt_sigaction    134
#define SYS_rt_sigprocmask  135
#define SYS_rt_sigpending   136
#define SYS_rt_sigtimedwait 137
#define SYS_rt_sigreturn    139
#define SYS_setpriority     140
#define SYS_getpriority     141
#define SYS_setregid        143
#define SYS_setgid          144
#define SYS_setreuid        145
#define SYS_setuid          146
#define SYS_setresuid       147
#define SYS_getresuid       148
#define SYS_setresgid       149
#define SYS_getresgid       150
#define SYS_setfsuid        151
#define SYS_setfsgid        152
#define SYS_times           153
#define SYS_setpgid         154
#define SYS_getpgid         155
#define SYS_getsid          156
#define SYS_setsid          157
#define SYS_getgroups       158
#define SYS_setgroups       159
#define SYS_uname           160
#define SYS_sethostname     161
#define SYS_setdomainname   162
#define SYS_getrlimit       163
#define SYS_setrlimit       164
#define SYS_getrusage       165
#define SYS_umask           166
#define SYS_prctl           167
#define SYS_gettimeofday    169
#define SYS_adjtimex        171
#define SYS_getpid          172
#define SYS_getppid         173
#define SYS_getuid          174
#define SYS_geteuid         175
#define SYS_getgid          176
#define SYS_getegid         177
#define SYS_gettid          178
#define SYS_sysinfo         179
#define SYS_mq_open         180
#define SYS_mq_unlink       181
#define SYS_mq_timedsend    182
#define SYS_mq_timedreceive 183
#define SYS_mq_notify       184
#define SYS_mq_getsetattr   185
#define SYS_msgget          186
#define SYS_msgctl          187
#define SYS_msgrcv          188
#define SYS_msgsnd          189
#define SYS_semget          190
#define SYS_semctl          191
#define SYS_semtimedop      192
#define SYS_semop           193
#define SYS_shmget          194
#define SYS_shmctl          195
#define SYS_shmat           196
#define SYS_shmdt           197
#define SYS_socket          198
#define SYS_socketpair      199
#define SYS_bind            200
#define SYS_listen          201
#define SYS_accept          202
#define SYS_connect         203
#define SYS_getsockname     204
#define SYS_getpeername     205
#define SYS_sendto          206
#define SYS_recvfrom        207
#define SYS_setsockopt      208
#define SYS_getsockopt      209
#define SYS_shutdown        210
#define SYS_sendmsg         211
#define SYS_recvmsg         212
#define SYS_brk             214
#define SYS_munmap          215
#define SYS_mremap          216
#define SYS_clone           220
#define SYS_execve          221
#define SYS_mmap            222
#define SYS_fadvise64       223
#define SYS_mprotect        226
#define SYS_msync           227
#define SYS_mlock           228
#define SYS_munlock         229
#define SYS_mlockall        230
#define SYS_munlockall      231
#define SYS_mincore         232
#define SYS_madvise         233
#define SYS_remap_file_pages 234
#define SYS_accept4         242
#define SYS_recvmmsg        243
#define SYS_wait4           260
#define SYS_prlimit64       261
#define SYS_name_to_handle_at 264
#define SYS_open_by_handle_at 265
#define SYS_clock_adjtime   266
#define SYS_sendmmsg        269
#define SYS_kcmp            272
#define SYS_sched_setattr   274
#define SYS_sched_getattr   275
#define SYS_renameat2       276
#define SYS_getrandom       278
#define SYS_memfd_create    279
#define SYS_execveat        281
#define SYS_membarrier      283
#define SYS_mlock2          284
#define SYS_copy_file_range 285
#define SYS_preadv2         286
#define SYS_pwritev2        287
#define SYS_statx           291
#define SYS_rseq            293
#define SYS_pidfd_send_signal 424
#define SYS_open_tree       428
#define SYS_move_mount      429
#define SYS_fsopen          430
#define SYS_fsconfig        431
#define SYS_fsmount         432
#define SYS_fspick          433
#define SYS_pidfd_open      434
#define SYS_clone3          435
#define SYS_close_range     436
#define SYS_pidfd_getfd     438
#define SYS_faccessat2      439
#define SYS_epoll_pwait2    441
#define SYS_mount_setattr   442

#define FAST_SYSCALL_FALLBACK ((int64_t)0x7FFFFFFFFFFFFFFELL)
extern const uint8_t g_fast_syscall_tbl[296];
int64_t fast_syscall_dispatch(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                              uint64_t a4, uint64_t a5, uint64_t _unused, uint64_t nr);
int64_t fast_sys_fs_handle(struct proc *p, uint64_t nr, uint64_t a0, uint64_t a1,
                           uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);
int64_t fast_sys_time_handle(uint64_t nr, uint64_t a0, uint64_t a1);
int64_t fast_sys_mm_handle(struct proc *p, uint64_t nr, uint64_t a0, uint64_t a1,
                           uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);
int64_t fast_sys_futex(struct proc *p, vaddr_t uaddr, int op, uint32_t val, vaddr_t timeout_ptr);
int64_t fast_sys_net_handle(struct proc *p, uint64_t nr, uint64_t a0, uint64_t a1,
                            uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);

void syscall_dispatch(trapframe_t *tf);
uint64_t clock_realtime_ns(void);
int64_t  clock_realtime_sec(void);
extern bool     g_rt_sec_valid;
extern int64_t  g_rt_sec_cached;
extern uint64_t g_rt_next_sec_ticks;
void     clock_realtime_adjust_ns(int64_t delta_ns);
void     clock_reset_realtime(void);

/* Subsystem syscall handlers */
int64_t sys_fs_dispatch(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                        uint64_t a3, uint64_t a4, uint64_t a5, bool *handled);
int64_t sys_mm_dispatch(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                        uint64_t a3, uint64_t a4, uint64_t a5, bool *handled);
int64_t sys_ipc_dispatch(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                         uint64_t a3, uint64_t a4, uint64_t a5, bool *handled);
int64_t sys_proc_dispatch(trapframe_t *tf, uint64_t nr, uint64_t a0, uint64_t a1,
                          uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, bool *handled);
int64_t sys_net_dispatch(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                         uint64_t a3, uint64_t a4, uint64_t a5, bool *handled);
int64_t sys_posix_dispatch(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                           uint64_t a3, uint64_t a4, uint64_t a5, bool *handled);

/* POSIX MQ, Timers, Inotify, Xattrs, Pidfd, UTS helpers */
#define IN_ACCESS        0x00000001U
#define IN_MODIFY        0x00000002U
#define IN_ATTRIB        0x00000004U
#define IN_CLOSE_WRITE   0x00000008U
#define IN_CLOSE_NOWRITE 0x00000010U
#define IN_OPEN          0x00000020U
#define IN_MOVED_FROM    0x00000040U
#define IN_MOVED_TO      0x00000080U
#define IN_CREATE        0x00000100U
#define IN_DELETE        0x00000200U
#define IN_DELETE_SELF   0x00000400U
#define IN_MOVE_SELF     0x00000800U
#define IN_UNMOUNT       0x00002000U
#define IN_Q_OVERFLOW    0x00004000U
#define IN_IGNORED       0x00008000U
#define IN_ISDIR         0x40000000U

extern char     g_hostname[65];
extern char     g_domainname[65];
extern uint32_t g_inotify_active;
extern uint32_t g_mq_msg_max;
extern uint32_t g_mq_msgsize_max;
extern uint32_t g_mq_queues_max;
extern uint32_t g_inotify_max_watches;
extern uint32_t g_inotify_max_instances;
extern uint32_t g_inotify_max_queued;

void     posix_cleanup_all(void);
void     posix_timers_check(uint64_t mono_now_ns);
uint64_t posix_timers_next_expire_ns(uint64_t mono_now_ns);
void     posix_timers_cleanup_tgid(pid_t tgid);
void     mqueue_close(kmqueue_t *mq);
ssize_t  mqueue_read(file_t *f, void *buf, size_t len);
uint32_t mqueue_poll_mask(file_t *f);
void    *mqueue_wait_chan(file_t *f);
void     inotify_close(kinotify_t *in);
ssize_t  inotify_read(file_t *f, void *buf, size_t len);
uint32_t inotify_poll_mask(file_t *f);
int32_t  inotify_fionread(kinotify_t *in);
size_t   inotify_fdinfo(kinotify_t *in, char *buf, size_t cap);
void     inotify_emit(dev_t dev, ino_t ino, uint32_t mask, uint32_t cookie, const char *name);
void     inotify_emit_path(const char *path, vnode_t *vn, uint32_t mask);
uint32_t inotify_next_cookie(void);
extern uint32_t g_xattr_count;
void     xattr_purge_inode(dev_t dev, ino_t ino);
bool     xattr_has_entries(void);
uint32_t pidfd_poll_mask(file_t *f);
void    *pidfd_wait_chan(void);
void     pidfd_wake_all(void);

/* SysV IPC helpers */
void    ipc_cleanup_all(void);
void    ipc_proc_exit(pid_t tgid);
size_t  procfs_dump_sysvipc_shm(char *buf, size_t cap);
size_t  procfs_dump_sysvipc_sem(char *buf, size_t cap);
size_t  procfs_dump_sysvipc_msg(char *buf, size_t cap);

/* Loopback socket helpers */
ssize_t ksocket_read(ksocket_t *s, void *buf, size_t len);
ssize_t ksocket_write(ksocket_t *s, const void *buf, size_t len);
ssize_t ksocket_read_user(ksocket_t *s, vaddr_t ubuf, size_t len);
ssize_t ksocket_write_user(ksocket_t *s, vaddr_t ubuf, size_t len);
bool    ksocket_is_dgram(ksocket_t *s);
void    ksocket_close(ksocket_t *s);
bool    ksocket_can_read(ksocket_t *s);
bool    ksocket_can_write(ksocket_t *s);
void    ksocket_set_nonblock(ksocket_t *s, bool nonblock);
int32_t ksocket_fionread(ksocket_t *s);
bool    ksocket_is_netlink(ksocket_t *s);
bool    ksocket_is_connected(ksocket_t *s);
int     ksocket_netlink_inject(ksocket_t *s, const void *data, size_t len);
int64_t ksocket_ioctl(ksocket_t *s, uint64_t req, uint64_t arg);

#endif /* ASTRA_SYSCALL_H */
