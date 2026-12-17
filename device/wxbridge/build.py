# -*- coding: utf-8 -*-
"""Build local mqtt_handle replacement with Zig + uClibc SDK."""
import os, subprocess, sys, glob

ROOT = os.path.dirname(os.path.abspath(__file__))
TD = os.environ.get("OPENCODE_TMP", r"C:\Users\Administrator\AppData\Local\Temp\opencode")
ZIG = os.path.join(TD, r"zig-0.13.0\zig-windows-x86_64-0.13.0\zig.exe")
SDK = os.path.join(TD, r"uclibc_sdk\arm-buildroot-linux-uclibcgnueabi_sdk-buildroot")
SYS = os.path.join(SDK, r"arm-buildroot-linux-uclibcgnueabi\sysroot")
GCCLIB = os.path.join(SDK, r"lib\gcc\arm-buildroot-linux-uclibcgnueabi\7.4.0\libgcc.a")
BUILD = os.path.join(TD, "wxbridge_build")
os.makedirs(os.path.join(BUILD, "stubs"), exist_ok=True)

cflags = [
    "-target", "arm-linux-gnueabi", "-mcpu=cortex_a5", "-mfloat-abi=softfp", "-mfpu=vfpv4", "-marm",
    "--sysroot=" + SYS, "-Wall", "-Os", "-g0", "-fPIC",
    "-D_GNU_SOURCE", "-Wno-error=implicit-function-declaration",
]

obj = os.path.join(BUILD, "mqtt_handle.o")
r = subprocess.run([ZIG, "cc"] + cflags + ["-c", os.path.join(ROOT, "mqtt_handle.c"), "-o", obj],
                   capture_output=True, text=True, encoding="utf-8", errors="replace")
if r.returncode != 0:
    print(r.stdout[-4000:]); print(r.stderr[-4000:]); sys.exit(1)
if r.stderr.strip():
    print("\n".join([l for l in r.stderr.splitlines() if "warning:" in l or "error:" in l][:20]))

empty_c = os.path.join(BUILD, "empty.c")
open(empty_c, "w").write("int __stub_symbol(void){return 0;}\n")
stub_dir = os.path.join(BUILD, "stubs")
for lib in ["applib", "apconfig", "configpart", "audio_service_api", "audio_recorder", "dds", "media_navi_api"]:
    so = os.path.join(stub_dir, "lib%s.so" % lib)
    r = subprocess.run([ZIG, "cc", "-target", "arm-linux-gnueabi", "-mcpu=cortex_a5", "-mfloat-abi=softfp",
                        "-mfpu=vfpv4", "-marm", "--sysroot=" + SYS, "-nostdlib", "-shared",
                        "-Wl,-soname,lib%s.so" % lib, empty_c, "-o", so],
                       capture_output=True, text=True)
    if r.returncode != 0:
        print("stub fail", lib, r.stderr[-1000:]); sys.exit(1)

out = os.path.join(ROOT, "prebuilt", "mqtt_handle")
os.makedirs(os.path.dirname(out), exist_ok=True)
link = [
    ZIG, "ld.lld", "-m", "armelf_linux_eabi", "--sysroot=" + SYS,
    "-dynamic-linker", "/lib/ld-uClibc.so.0",
    "--no-as-needed", "--export-dynamic", "--strip-all", "--unresolved-symbols=ignore-all",
    "--allow-shlib-undefined", "-o", out,
    os.path.join(SYS, r"usr\lib\crt1.o"), os.path.join(SYS, r"usr\lib\crti.o"),
    obj,
    "-L" + stub_dir, "-L" + os.path.join(SYS, "usr", "lib"), "-L" + os.path.join(SYS, "lib"),
    "-lpthread", "-lrt", "-ldl", "-lm",
    "-lapplib", "-lapconfig", "-lconfigpart", "-laudio_service_api", "-ldds",
    "-lmedia_navi_api", "-laudio_recorder",
    "-lc", GCCLIB, os.path.join(SYS, r"usr\lib\crtn.o"),
    "-rpath-link", os.path.join(SYS, "lib") + ":" + os.path.join(SYS, "usr", "lib"),
]
r = subprocess.run(link, capture_output=True, text=True)
if r.returncode != 0:
    print(r.stdout[-4000:]); print(r.stderr[-4000:]); sys.exit(1)
print("OK", out, os.path.getsize(out))
