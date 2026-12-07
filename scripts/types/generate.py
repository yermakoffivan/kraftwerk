#!/usr/bin/env python3
"""Generates Kraftwerk's type libraries (data/types/PLATFORM-ARCH.types).

    scripts/types/generate.py                     all available targets
    scripts/types/generate.py --only linux-x64    one target
    scripts/types/generate.py --headers stdio.h   a quick run on a few headers

Linux: glibc, OpenSSL, zlib and libcurl from /usr/include (x64; x86 needs
the 32-bit glibc headers, arm64 an aarch64 sysroot: --arm64-sysroot).
Windows: the Windows SDK and MSVC headers (--winsdk, --msvc), with
annotations from win32metadata (--winmd, see gen_win32.py).

The output is checked in; building Kraftwerk needs none of this.
"""

import argparse
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import gen_headers  # noqa: E402
import gen_win32  # noqa: E402
import linux_consts  # noqa: E402

LINUX_HEADERS = """
stdio.h stdlib.h string.h strings.h wchar.h wctype.h ctype.h math.h
time.h locale.h signal.h setjmp.h errno.h stdarg.h stddef.h stdint.h inttypes.h
unistd.h fcntl.h dirent.h dlfcn.h pthread.h sched.h semaphore.h
poll.h termios.h pwd.h grp.h glob.h fnmatch.h regex.h libgen.h getopt.h
netdb.h ifaddrs.h arpa/inet.h netinet/in.h netinet/tcp.h net/if.h
sys/types.h sys/stat.h sys/mman.h sys/socket.h sys/un.h sys/wait.h
sys/time.h sys/times.h sys/resource.h sys/ioctl.h sys/select.h
sys/epoll.h sys/eventfd.h sys/inotify.h sys/prctl.h sys/ptrace.h
sys/random.h sys/sendfile.h sys/syscall.h sys/sysinfo.h sys/uio.h
sys/utsname.h sys/xattr.h sys/statvfs.h sys/file.h sys/auxv.h sys/timerfd.h sys/signalfd.h
spawn.h iconv.h langinfo.h syslog.h utime.h elf.h link.h err.h malloc.h
zlib.h
openssl/ssl.h openssl/err.h openssl/evp.h openssl/rand.h openssl/sha.h openssl/md5.h
openssl/aes.h openssl/rsa.h openssl/bio.h openssl/pem.h openssl/x509.h openssl/hmac.h
openssl/bn.h openssl/ec.h openssl/crypto.h
curl/curl.h
"""

LINUX_INTERNAL = ("bits/", "gnu/", "asm/", "asm-generic/", "linux/", "sys/cdefs.h",
                  "features.h", "stdc-predef.h", "openssl/macros.h", "openssl/types.h",
                  "openssl/e_os2.h", "openssl/opensslconf.h", "openssl/configuration.h",
                  "curl/system.h", "zconf.h")


# Internal headers whose declarations belong to one public header, whatever
# translation unit brought them in first.
LINUX_PREFERRED = {
    "bits/struct_stat.h": "sys/stat.h", "bits/stat.h": "sys/stat.h",
    "bits/types/struct_timespec.h": "time.h", "bits/types/struct_timeval.h": "sys/time.h",
    "bits/types/FILE.h": "stdio.h", "bits/types/struct_FILE.h": "stdio.h",
    "bits/types/sigset_t.h": "signal.h", "bits/types/siginfo_t.h": "signal.h",
    "bits/sigaction.h": "signal.h", "bits/types/struct_tm.h": "time.h",
    "bits/socket.h": "sys/socket.h", "bits/sockaddr.h": "sys/socket.h",
    "bits/pthreadtypes.h": "pthread.h", "bits/dirent.h": "dirent.h",
    "bits/mman-linux.h": "sys/mman.h", "bits/mman.h": "sys/mman.h",
    "bits/fcntl-linux.h": "fcntl.h", "bits/fcntl.h": "fcntl.h",
}


def linux_target(arch, sysroot=None):
    res = gen_headers.resource_include()
    triple = {"x64": "x86_64-linux-gnu", "x86": "i686-linux-gnu", "arm64": "aarch64-linux-gnu"}[arch]
    inc = os.path.join(sysroot, "usr/include") if sysroot else "/usr/include"
    args = ["-target", triple, "-D_GNU_SOURCE", "-nostdinc", "-isystem", res, "-isystem", inc]
    if sysroot:
        args += ["--sysroot", sysroot]
    return gen_headers.Target(
        "linux", arch, 4 if arch == "x86" else 8, args, [inc, res], "stddef.h", LINUX_HEADERS,
        internal=LINUX_INTERNAL, preferred=LINUX_PREFERRED,
        sources=["glibc", "OpenSSL", "zlib", "libcurl"],
        strip_param_underscores=True)


WIN_HEADERS = """
winsock2.h ws2tcpip.h windows.h winternl.h ntsecapi.h
shellapi.h shlobj.h shlwapi.h commctrl.h commdlg.h richedit.h
winreg.h winsvc.h wincrypt.h bcrypt.h ncrypt.h wintrust.h softpub.h
wininet.h winhttp.h urlmon.h iphlpapi.h iphlpapi.h+icmpapi.h windns.h
psapi.h tlhelp32.h dbghelp.h imagehlp.h winver.h
userenv.h wtsapi32.h lmcons.h lmaccess.h lmcons.h+lmapibuf.h sddl.h aclapi.h
setupapi.h cfgmgr32.h devguid.h
ole2.h objbase.h oleauto.h
mmsystem.h dsound.h
winioctl.h powrprof.h shellscalingapi.h dwmapi.h uxtheme.h
d3d9.h d3d11.h dxgi.h
processthreadsapi.h memoryapi.h fileapi.h handleapi.h synchapi.h libloaderapi.h
debugapi.h errhandlingapi.h heapapi.h sysinfoapi.h securitybaseapi.h
stdio.h stdlib.h string.h wchar.h ctype.h wctype.h math.h float.h
time.h locale.h signal.h setjmp.h errno.h stdarg.h stddef.h
process.h io.h fcntl.h direct.h conio.h malloc.h memory.h mbstring.h
search.h share.h sys/stat.h sys/types.h sys/timeb.h sys/utime.h
"""

WIN_TRIPLE = {"x64": "x86_64-pc-windows-msvc", "x86": "i686-pc-windows-msvc",
              "arm64": "aarch64-pc-windows-msvc"}


def find_winsdk(root):
    """The newest SDK version under Windows Kits/10/Include with um headers."""
    inc = os.path.join(root, "Include")
    vers = sorted((v for v in os.listdir(inc) if os.path.isdir(os.path.join(inc, v, "um"))),
                  key=lambda v: [int(x) for x in v.split(".") if x.isdigit()])
    return os.path.join(inc, vers[-1]) if vers else None


def find_msvc(root):
    tools = os.path.join(root, "VC", "Tools", "MSVC")
    vers = sorted(os.listdir(tools), key=lambda v: [int(x) for x in v.split(".") if x.isdigit()])
    return os.path.join(tools, vers[-1], "include") if vers else None


def case_insensitive_overlay(dirs):
    """A clang VFS overlay that makes the header directories case-insensitive
    (the SDK spells its files Windows.h, WinBase.h, driverspecs.h and
    includes them as windows.h, winbase.h, DriverSpecs.h)."""
    import json
    import tempfile

    def tree(root):
        contents = []
        for e in sorted(os.listdir(root)):
            path = os.path.join(root, e)
            if os.path.isdir(path):
                contents.append({"type": "directory", "name": e, "contents": tree(path)})
            else:
                contents.append({"type": "file", "name": e, "external-contents": path})
        return contents

    roots = [{"type": "directory", "name": d, "contents": tree(d)} for d in dirs]
    overlay = {"version": 0, "case-sensitive": "false", "roots": roots}
    fd, path = tempfile.mkstemp(suffix=".yaml", prefix="kraftwerk-winsdk-")
    with os.fdopen(fd, "w") as f:
        json.dump(overlay, f)
    return path


# Declarations no SDK header has (MSVC runtime exports), parsed last.
EXTRA = os.path.join(HERE, "extra")
WIN_EXTRA = "msvc_runtime_exports.h"


def windows_target(arch, sdk, msvc):
    res = gen_headers.resource_include()
    dirs = [msvc] + [os.path.join(sdk, d) for d in ("ucrt", "shared", "um")]
    args = ["-ivfsoverlay", case_insensitive_overlay(dirs),"-target", WIN_TRIPLE[arch], "-fms-extensions", "-fms-compatibility",
            "-fms-compatibility-version=19.44", "-nostdinc", "-isystem", res,
            "-D_WIN32_WINNT=0x0A00", "-DNTDDI_VERSION=0x0A00000C", "-D_CRT_SECURE_NO_WARNINGS",
            "-Wno-everything"]
    for d in dirs:
        args += ["-isystem", d]
    args += ["-isystem", EXTRA]
    ver = os.path.basename(sdk)
    return gen_headers.Target(
        "windows", arch, 4 if arch == "x86" else 8, args, dirs + [res, EXTRA], "winsock2.h windows.h",
        WIN_HEADERS + " " + WIN_EXTRA, sources=[f"Windows SDK {ver}", "MSVC " + os.path.basename(os.path.dirname(msvc))],
        umbrellas=["windows.h"], case_insensitive=True, strip_param_underscores=True)


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("--out", default=os.path.join(HERE, "..", "..", "data", "types"))
    p.add_argument("--only", action="append", help="PLATFORM-ARCH (repeatable)")
    p.add_argument("--headers", help="parse only these headers (testing)")
    p.add_argument("--arm64-sysroot", help="aarch64 Linux sysroot (contains usr/include)")
    p.add_argument("--winsdk", default="/mnt/t705/Program Files (x86)/Windows Kits/10",
                   help="Windows Kits/10 directory")
    p.add_argument("--msvc", default="/mnt/t705/Program Files/Microsoft Visual Studio/2022/Professional",
                   help="Visual Studio installation (VC/Tools/MSVC/*/include)")
    p.add_argument("--winmd", default=os.path.join(HERE, "..", "..", "third_party", "win32metadata",
                                                   "Windows.Win32.winmd"),
                   help="win32metadata's Windows.Win32.winmd (NuGet Microsoft.Windows.SDK.Win32Metadata)")
    a = p.parse_args()

    targets = {"linux-x64": lambda: linux_target("x64")}
    if os.path.exists("/usr/include/gnu/stubs-32.h"):
        targets["linux-x86"] = lambda: linux_target("x86")
    if a.arm64_sysroot:
        targets["linux-arm64"] = lambda: linux_target("arm64", a.arm64_sysroot)
    if os.path.isdir(a.winsdk) and os.path.isdir(a.msvc):
        sdk, msvc = find_winsdk(a.winsdk), find_msvc(a.msvc)
        if sdk and msvc:
            for arch in ("x64", "x86", "arm64"):
                targets[f"windows-{arch}"] = (lambda arch=arch: windows_target(arch, sdk, msvc))

    meta = None
    for name in a.only or list(targets):
        if name not in targets:
            sys.exit(f"{name}: not available here (have: {', '.join(targets)})")
        t = targets[name]()
        if a.headers:
            t.headers = a.headers.split()
        lib = gen_headers.generate(t)
        if t.platform == "linux":
            linux_consts.apply(lib)
        elif t.platform == "windows":
            if not os.path.exists(a.winmd):
                sys.exit(f"{a.winmd}: missing (see --winmd)")
            meta = meta or gen_win32.Win32Metadata(a.winmd)
            gen_win32.annotate(lib, meta, sys.stderr)
            for f in lib.funcs.values():
                if f.get("header") == WIN_EXTRA:
                    del f["header"]
            for t in lib.types.values():
                if t["header"] == WIN_EXTRA:
                    t["header"] = None
        missing = lib.check()
        if missing:
            print(f"{name}: undefined types: {missing[:10]}", file=sys.stderr)
        print(lib.write(os.path.join(a.out, f"{name}.types")))


if __name__ == "__main__":
    main()
