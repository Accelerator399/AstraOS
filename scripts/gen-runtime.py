#!/usr/bin/env python3
"""
Build-time generator for AstraOS Runtime VFS assets:
  1. Target-architecture stripped libgcc_s.so.1 (from cross-GCC, GCC Runtime Exception 3.1)
     for glibc dynamic pthread_cancel / _Unwind_ForcedUnwind support.
  2. Standard POSIX C.utf8 locale files (from /usr/lib/locale/C.utf8 if available)
     for glibc UTF-8 multibyte / wide-character locale support.
Outputs a generated C file into build/{rv,la}/runtime_data.c (never committed to Git).
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile


def rle_lz_compress(data: bytes) -> bytes:
    """Simple, ultra-fast byte-token LZSS compressor (20-line C decoder):
    Token byte t:
      - 0x00..0x7F: literal run of (t + 1) raw bytes follow
      - 0x80..0xFF: backreference of length ((t & 0x7F) + 3), followed by 2-byte LE distance (1..65535)
    """
    n = len(data)
    out = bytearray()
    lit = bytearray()
    i = 0
    # Hash table: 3-byte prefix -> most recent offset
    ht = {}

    def flush_lit():
        pos = 0
        while pos < len(lit):
            chunk = min(128, len(lit) - pos)
            out.append(chunk - 1)
            out.extend(lit[pos:pos + chunk])
            pos += chunk
        lit.clear()

    while i < n:
        best_len = 0
        best_dist = 0
        if i + 3 <= n:
            key = data[i:i + 3]
            prev = ht.get(key)
            ht[key] = i
            if prev is not None and 0 < (i - prev) <= 65535:
                dist = i - prev
                ml = 3
                max_ml = min(130, n - i)
                while ml < max_ml and data[prev + ml] == data[i + ml]:
                    ml += 1
                best_len = ml
                best_dist = dist
        if best_len >= 4:
            flush_lit()
            out.append(0x80 | (best_len - 3))
            out.extend(struct.pack("<H", best_dist))
            # Index skipped positions moderately for better ratio
            end = i + best_len
            i += 1
            while i < end and i + 3 <= n:
                ht[data[i:i + 3]] = i
                i += 1
            i = end
        else:
            lit.append(data[i])
            i += 1
            if len(lit) >= 128:
                flush_lit()
    flush_lit()
    return bytes(out)


def find_and_strip_libgcc(cross_prefix: str) -> bytes:
    try:
        p = subprocess.check_output(
            [f"{cross_prefix}gcc", "-print-file-name=libgcc_s.so.1"],
            text=True,
            stderr=subprocess.DEVNULL,
        ).strip()
        if not p or not os.path.isfile(p):
            return b""
        # Verify it links against glibc libc.so.6
        dyn = subprocess.check_output(
            [f"{cross_prefix}readelf", "-d", p],
            text=True,
            stderr=subprocess.DEVNULL,
        )
        if "[libc.so.6]" not in dyn:
            return b""
        with tempfile.TemporaryDirectory() as td:
            dst = os.path.join(td, "libgcc_s.so.1")
            shutil.copyfile(p, dst)
            subprocess.run(
                [f"{cross_prefix}strip", "--strip-unneeded", dst],
                check=False,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            return open(dst, "rb").read()
    except Exception:
        return b""


def build_la64_sched_compat(cross_prefix: str) -> bytes:
    """Build tiny PIC shared library bridging sched_{get,set}{param,scheduler} to Linux syscalls
    on LoongArch64 (needed because upstream musl hardcodes -ENOSYS for these 4 POSIX wrappers)."""
    if "loongarch64" not in cross_prefix:
        return b""
    src = r"""
extern int *__errno_location(void) __attribute__((weak));

static inline long raw_sc3(long nr, long a0, long a1, long a2) {
    register long r7 asm("$a7") = nr;
    register long r0 asm("$a0") = a0;
    register long r1 asm("$a1") = a1;
    register long r2 asm("$a2") = a2;
    asm volatile("syscall 0"
                 : "+r"(r0)
                 : "r"(r7), "r"(r1), "r"(r2)
                 : "memory", "$t0", "$t1", "$t2", "$t3", "$t4", "$t5", "$t6", "$t7", "$t8");
    return r0;
}

static int fix_ret(long r) {
    if (r < 0 && r >= -4095) {
        if (__errno_location) *__errno_location() = (int)(-r);
        return -1;
    }
    return (int)r;
}

int sched_setparam(int pid, const void *param) {
    return fix_ret(raw_sc3(118, pid, (long)param, 0));
}

int sched_setscheduler(int pid, int policy, const void *param) {
    return fix_ret(raw_sc3(119, pid, policy, (long)param));
}

int sched_getscheduler(int pid) {
    return fix_ret(raw_sc3(120, pid, 0, 0));
}

int sched_getparam(int pid, void *param) {
    return fix_ret(raw_sc3(121, pid, (long)param, 0));
}
"""
    try:
        with tempfile.TemporaryDirectory() as td:
            cpath = os.path.join(td, "sched_compat.c")
            sopath = os.path.join(td, "libastra_sched.so")
            with open(cpath, "w") as cf:
                cf.write(src)
            subprocess.run(
                [
                    f"{cross_prefix}gcc", "-shared", "-fPIC", "-O2", "-nostdlib",
                    "-Wl,-soname,libastra_sched.so", "-Wl,--hash-style=both",
                    "-o", sopath, cpath,
                ],
                check=True,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
            )
            subprocess.run(
                [f"{cross_prefix}strip", "--strip-unneeded", sopath],
                check=False,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            return open(sopath, "rb").read()
    except Exception as e:
        sys.stderr.write(f"[gen-runtime] WARNING: failed to build libastra_sched.so: {e}\n")
        return b""


def collect_c_utf8_locale() -> list[tuple[str, bytes]]:
    base = "/usr/lib/locale/C.utf8"
    if not os.path.isdir(base):
        base = "/usr/lib/locale/C.UTF-8"
    if not os.path.isdir(base):
        return []
    entries = []
    for root, _, files in os.walk(base):
        for fn in sorted(files):
            full = os.path.join(root, fn)
            rel = os.path.relpath(full, base).replace(os.sep, "/")
            entries.append((rel, open(full, "rb").read()))
    return entries


def emit_byte_array(f, name: str, data: bytes):
    f.write(f"static const uint8_t {name}[{max(1, len(data))}] = {{\n")
    if not data:
        f.write("    0\n")
    else:
        for i in range(0, len(data), 16):
            row = ", ".join(f"0x{b:02x}" for b in data[i:i + 16])
            f.write(f"    {row},\n")
    f.write("};\n\n")


def main():
    if len(sys.argv) != 3:
        sys.stderr.write("Usage: gen-runtime.py <cross_prefix> <output.c>\n")
        sys.exit(1)
    cross = sys.argv[1]
    out_path = sys.argv[2]

    libgcc_raw = find_and_strip_libgcc(cross)
    libgcc_cmp = rle_lz_compress(libgcc_raw) if libgcc_raw else b""
    sched_raw = build_la64_sched_compat(cross)
    sched_cmp = rle_lz_compress(sched_raw) if sched_raw else b""
    locale_files = collect_c_utf8_locale()

    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    with open(out_path, "w") as f:
        f.write("/* Auto-generated at build time by scripts/gen-runtime.py — DO NOT COMMIT */\n")
        f.write('#include "types.h"\n\n')
        f.write("typedef struct rt_blob {\n")
        f.write("    const char    *name;\n")
        f.write("    const uint8_t *cmp_data;\n")
        f.write("    size_t         cmp_len;\n")
        f.write("    size_t         raw_len;\n")
        f.write("} rt_blob_t;\n\n")

        emit_byte_array(f, "rt_libgcc_cmp", libgcc_cmp)
        f.write(f"const rt_blob_t g_rt_libgcc = {{\n")
        f.write(f'    "libgcc_s.so.1", rt_libgcc_cmp, {len(libgcc_cmp)}ULL, {len(libgcc_raw)}ULL\n')
        f.write("};\n\n")

        emit_byte_array(f, "rt_sched_compat_cmp", sched_cmp)
        f.write(f"const rt_blob_t g_rt_sched_compat = {{\n")
        f.write(f'    "libastra_sched.so", rt_sched_compat_cmp, {len(sched_cmp)}ULL, {len(sched_raw)}ULL\n')
        f.write("};\n\n")

        cmp_blobs = []
        for idx, (rel, raw) in enumerate(locale_files):
            cmp = rle_lz_compress(raw)
            sym = f"rt_loc_{idx}"
            emit_byte_array(f, sym, cmp)
            cmp_blobs.append((rel, sym, len(cmp), len(raw)))

        f.write("const rt_blob_t g_rt_locale_files[] = {\n")
        for rel, sym, clen, rlen in cmp_blobs:
            f.write(f'    {{ "{rel}", {sym}, {clen}ULL, {rlen}ULL }},\n')
        f.write("    { NULL, NULL, 0, 0 }\n")
        f.write("};\n")
        f.write(f"const size_t g_rt_locale_count = {len(cmp_blobs)}ULL;\n")


if __name__ == "__main__":
    main()
