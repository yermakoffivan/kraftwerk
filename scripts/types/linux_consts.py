"""Constant sets for Linux (glibc headers do not group their #defines): which
macros belong together, and which parameters take them. Maintained by hand.

Each set: "flags" (OR-able bits) or plain values; members by prefix (and an
optional exclusion list) among the library's integer constants; "params"
as "function.parameter".
"""

SETS = {
    "open_flags": {"flags": True, "prefix": ["O_"], "exclude": ["O_ACCMODE"],
                   "params": ["open.oflag", "open64.oflag", "openat.oflag", "openat64.oflag"]},
    "file_mode": {"flags": True, "prefix": ["S_IR", "S_IW", "S_IX", "S_ISUID", "S_ISGID", "S_ISVTX"],
                  "params": ["open.mode", "creat.mode", "mkdir.mode", "chmod.mode", "fchmod.mode",
                             "openat.mode", "mkdirat.mode", "fchmodat.mode", "umask.mask"]},
    "mmap_prot": {"flags": True, "prefix": ["PROT_"],
                  "params": ["mmap.prot", "mmap64.prot", "mprotect.prot"]},
    "mmap_flags": {"flags": True, "prefix": ["MAP_"], "exclude": ["MAP_FAILED", "MAP_TYPE"],
                   "params": ["mmap.flags", "mmap64.flags"]},
    "address_family": {"flags": False, "prefix": ["AF_"],
                       "params": ["socket.domain", "socketpair.domain", "inet_pton.af", "inet_ntop.af"]},
    "socket_type": {"flags": True, "prefix": ["SOCK_"],
                    "params": ["socket.type", "socketpair.type", "accept4.flags"]},
    "msg_flags": {"flags": True, "prefix": ["MSG_"],
                  "params": ["send.flags", "recv.flags", "sendto.flags", "recvfrom.flags",
                             "sendmsg.flags", "recvmsg.flags"]},
    "seek_whence": {"flags": False, "prefix": ["SEEK_"],
                    "params": ["lseek.whence", "lseek64.whence", "fseek.whence", "fseeko.whence"]},
    "signal_number": {"flags": False, "prefix": ["SIG"],
                      "exclude": ["SIG_DFL", "SIG_IGN", "SIG_ERR", "SIG_HOLD", "SIG_BLOCK",
                                  "SIG_UNBLOCK", "SIG_SETMASK", "SIGSTKSZ", "SIGEV_SIGNAL",
                                  "SIGEV_NONE", "SIGEV_THREAD", "SIGEV_THREAD_ID", "SIGSTKFLT"],
                      "params": ["signal.sig", "kill.sig", "raise.sig", "sigaction.sig",
                                 "pthread_kill.signo", "sigaddset.signo", "sigdelset.signo"]},
    "dlopen_mode": {"flags": True, "prefix": ["RTLD_"], "exclude": ["RTLD_NEXT", "RTLD_DEFAULT"],
                    "params": ["dlopen.mode"]},
    "fcntl_cmd": {"flags": False, "prefix": ["F_"],
                  "exclude": ["F_OK", "F_LOCK", "F_ULOCK", "F_TLOCK", "F_TEST"],
                  "params": ["fcntl.cmd", "fcntl64.cmd"]},
    "access_mode": {"flags": True, "prefix": ["R_OK", "W_OK", "X_OK", "F_OK"],
                    "params": ["access.type", "faccessat.type", "euidaccess.type"]},
    "clone_flags": {"flags": True, "prefix": ["CLONE_"], "params": ["clone.flags", "unshare.flags"]},
    "prctl_option": {"flags": False, "prefix": ["PR_"], "params": ["prctl.option"]},
    "ptrace_request": {"flags": False, "prefix": ["PTRACE_"], "params": ["ptrace.request"]},
    "wait_options": {"flags": True, "prefix": ["WNOHANG", "WUNTRACED", "WCONTINUED", "WEXITED",
                                               "WSTOPPED", "WNOWAIT"],
                     "params": ["waitpid.options", "waitid.options", "wait4.options"]},
    "epoll_ctl_op": {"flags": False, "prefix": ["EPOLL_CTL_"], "params": ["epoll_ctl.op"]},
    "clock_id": {"flags": False, "prefix": ["CLOCK_"],
                 "params": ["clock_gettime.clock_id", "clock_settime.clock_id", "clock_getres.clock_id",
                            "clock_nanosleep.clock_id", "timerfd_create.clockid"]},
}


def apply(lib):
    for name, s in SETS.items():
        members = []
        for c, rec in lib.const.items():
            if any(c.startswith(p) for p in s["prefix"]) and c not in s.get("exclude", ()):
                members.append([c, rec["value"]])
        if not members:
            continue
        members.sort(key=lambda m: (m[1], m[0]))
        lib.add_consts(name, {"flags": s["flags"], "type": "int", "values": members})
        for ref in s["params"]:
            fn, _, param = ref.partition(".")
            f = lib.funcs.get(fn)
            if not f:
                continue
            for prm in f["params"]:
                if prm["name"] == param:
                    prm["consts"] = name
