#!/usr/bin/env python3
"""Verify SPU_HOST_FLOAT=0 (bit-exact) and SPU_HOST_FLOAT=1 (direct host SIMD).

Builds and runs runtime/spu/tests/test_spu_host_float.c for default/0 and 1
modes, and inspects generated x86 assembly to confirm SPU_HOST_FLOAT=1 emits
direct SSE/FMA instructions with no volatile probe or cold fixup calls.
"""
import argparse
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import msvc_env

ASM_PROBE_SRC = r"""
#include "spu_helpers.h"

u128 probe_fa(u128 a, u128 b) { return spu_fa(a, b); }
u128 probe_fs(u128 a, u128 b) { return spu_fs(a, b); }
u128 probe_fm(u128 a, u128 b) { return spu_fm(a, b); }
u128 probe_fma(u128 a, u128 b, u128 c) { return spu_fma(a, b, c); }
u128 probe_fms(u128 a, u128 b, u128 c) { return spu_fms(a, b, c); }
u128 probe_fnms(u128 a, u128 b, u128 c) { return spu_fnms(a, b, c); }
"""

FORBIDDEN_IN_HOST_FLOAT = (
    "spu_sf_probe",
    "g_spu_sf_simd_scope",
    "spu__fa_fix",
    "spu__fs_fix",
    "spu__fm_fix",
    "spu__fma_fix",
    "spu__fms_fix",
    "spu__fnms_fix",
    "spu__fa_slow",
    "spu__fs_slow",
    "spu__fm_slow",
    "spu__fma_slow",
    "spu__fms_slow",
    "spu__fnms_slow",
    "spu_sf_simd_fused",
    "stmxcsr",
    "ldmxcsr",
)


def is_x86():
    return platform.machine().lower() in ("x86_64", "amd64", "i386", "i686", "x86")


def resolve_compiler(compiler_arg, env):
    cc = compiler_arg or env.get("MV_CLANG") or env.get("CC")
    if not cc:
        cc = "clang-cl" if os.name == "nt" else "cc"
    found = shutil.which(cc, path=env.get("PATH"))
    return found or cc


def is_msvc_driver(cc):
    return Path(cc).name.lower() in ("cl", "cl.exe", "clang-cl", "clang-cl.exe")


def run_cmd(cmd, env, cwd):
    res = subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True, errors="replace", timeout=120)
    if res.returncode != 0:
        raise RuntimeError(
            "command failed (%d): %s\n%s\n%s"
            % (res.returncode, " ".join(map(str, cmd)), res.stdout[-3000:], res.stderr[-3000:])
        )
    return res


def compile_and_run(cc, env, workdir, name, defines, extra_flags):
    msvc = is_msvc_driver(cc)
    is_clang_cl = Path(cc).name.lower() in ("clang-cl", "clang-cl.exe")
    exe = workdir / (name + (".exe" if os.name == "nt" else ""))
    includes = [ROOT, ROOT / "include", ROOT / "runtime/spu"]
    sources = [
        ROOT / "runtime/spu/tests/test_spu_host_float.c",
        ROOT / "runtime/spu/spu_float_simd.c",
        ROOT / "runtime/spu/tests/spu_ls_watch_state.c",
    ]
    if msvc:
        cmd = [cc, "/nologo", "/O2", "/std:c11", "/D_CRT_SECURE_NO_WARNINGS"]
        if is_clang_cl:
            cmd += ["/clang:-ffp-contract=off", "/clang:-Wall", "/clang:-Wextra", "/clang:-Werror"]
        else:
            cmd += ["/fp:strict", "/W3", "/WX"]
        cmd += ["/I" + str(p) for p in includes]
        cmd += ["/D" + d for d in defines]
        cmd += [("/clang:" + f if is_clang_cl and f.startswith("-") else f) for f in extra_flags]
        cmd += [str(s) for s in sources]
        cmd += ["/Fe" + str(exe), "/Fo" + str(workdir / (name + "_")) + os.sep]
        (workdir / (name + "_")).mkdir(exist_ok=True)
    else:
        cmd = [cc, "-O2", "-std=c11", "-ffp-contract=off", "-Wall", "-Wextra", "-Werror"]
        cmd += ["-I" + str(p) for p in includes]
        cmd += ["-D" + d for d in defines]
        cmd += list(extra_flags)
        cmd += [str(s) for s in sources]
        cmd += ["-lm", "-o", str(exe)]
    run_cmd(cmd, env, workdir)
    res = run_cmd([str(exe)], env, workdir)
    return res.stdout.strip()


def compile_asm(cc, env, workdir, name, defines, extra_flags):
    msvc = is_msvc_driver(cc)
    is_clang_cl = Path(cc).name.lower() in ("clang-cl", "clang-cl.exe")
    src = workdir / "probe_asm.c"
    if not src.exists():
        src.write_text(ASM_PROBE_SRC, encoding="utf-8")
    asm_path = workdir / (name + ".s")
    includes = [ROOT, ROOT / "include", ROOT / "runtime/spu"]
    if msvc:
        cmd = [cc, "/nologo", "/O2", "/std:c11", "/D_CRT_SECURE_NO_WARNINGS", "/Fa" + str(asm_path), "/c"]
        if is_clang_cl:
            cmd += ["/clang:-ffp-contract=off", "/clang:-Wall", "/clang:-Wextra", "/clang:-Werror"]
        cmd += ["/I" + str(p) for p in includes]
        cmd += ["/D" + d for d in defines]
        cmd += [("/clang:" + f if is_clang_cl and f.startswith("-") else f) for f in extra_flags]
        cmd += [str(src), "/Fo" + str(workdir / (name + ".obj"))]
    else:
        cmd = [cc, "-O2", "-std=c11", "-ffp-contract=off", "-Wall", "-Wextra", "-Werror", "-S"]
        cmd += ["-I" + str(p) for p in includes]
        cmd += ["-D" + d for d in defines]
        cmd += list(extra_flags)
        cmd += [str(src), "-o", str(asm_path)]
    run_cmd(cmd, env, workdir)
    return asm_path.read_text(encoding="utf-8", errors="replace")


def check_asm(cc, env, workdir):
    if not is_x86():
        print("asm check: skipped on non-x86 (%s)" % platform.machine())
        return
    asm_default = compile_asm(cc, env, workdir, "probe_default", [], [])
    if "g_spu_sf_simd_scope" not in asm_default:
        raise RuntimeError("default mode assembly missing g_spu_sf_simd_scope; asm probe invalid")

    asm_host = compile_asm(cc, env, workdir, "probe_host_sse2", ["SPU_HOST_FLOAT=1"], [])
    for bad in FORBIDDEN_IN_HOST_FLOAT:
        if bad in asm_host:
            raise RuntimeError("SPU_HOST_FLOAT=1 SSE2 assembly contains forbidden symbol/op: %s" % bad)
    for mnemonic in (r"\bv?addps\b", r"\bv?subps\b", r"\bv?mulps\b"):
        if not re.search(mnemonic, asm_host):
            raise RuntimeError("SPU_HOST_FLOAT=1 SSE2 assembly missing expected op matching %s" % mnemonic)

    msvc = is_msvc_driver(cc)
    is_clang_cl = Path(cc).name.lower() in ("clang-cl", "clang-cl.exe")
    if (not msvc) or is_clang_cl:
        asm_fma = compile_asm(cc, env, workdir, "probe_host_fma", ["SPU_HOST_FLOAT=1"], ["-mfma"])
        for bad in FORBIDDEN_IN_HOST_FLOAT:
            if bad in asm_fma:
                raise RuntimeError("SPU_HOST_FLOAT=1 FMA assembly contains forbidden symbol/op: %s" % bad)
        for mnemonic in (r"\bvfmadd\d+ps\b", r"\bvfmsub\d+ps\b", r"\bvfnmadd\d+ps\b"):
            if not re.search(mnemonic, asm_fma):
                raise RuntimeError("SPU_HOST_FLOAT=1 FMA assembly missing expected op matching %s" % mnemonic)
    print("asm check: PASS (default scoped, host-float SSE2 + FMA clean)")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--compiler", help="C compiler to test (default: MV_CLANG / CC / clang-cl / cc)")
    args = ap.parse_args()

    env = msvc_env.environ()
    if os.name == "nt":
        # Prefer Visual Studio's bundled LLVM clang-cl when available.
        vs_llvm = r"C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\Llvm\x64\bin"
        if os.path.isdir(vs_llvm) and vs_llvm.lower() not in env.get("PATH", "").lower():
            env["PATH"] = vs_llvm + os.pathsep + env.get("PATH", "")
        if not env.get("CL"):
            env["CL"] = "/D_ALLOW_COMPILER_AND_STL_VERSION_MISMATCH"
    cc = resolve_compiler(args.compiler, env)

    with tempfile.TemporaryDirectory(prefix="spu_host_float_") as tmp:
        workdir = Path(tmp)
        out_def = compile_and_run(cc, env, workdir, "default", [], [])
        print("default:      %s" % out_def)
        if "host_float=0 " not in out_def or "failures=0" not in out_def:
            raise RuntimeError("unexpected default output: %s" % out_def)

        out_zero = compile_and_run(cc, env, workdir, "zero", ["SPU_HOST_FLOAT=0"], [])
        print("host_float=0: %s" % out_zero)
        if "host_float=0 " not in out_zero or "failures=0" not in out_zero:
            raise RuntimeError("unexpected SPU_HOST_FLOAT=0 output: %s" % out_zero)

        out_one = compile_and_run(cc, env, workdir, "one_sse2", ["SPU_HOST_FLOAT=1"], [])
        print("host_float=1: %s" % out_one)
        want_hf = "host_float=1 " if is_x86() else "host_float=0 "
        if want_hf not in out_one or "failures=0" not in out_one:
            raise RuntimeError("unexpected SPU_HOST_FLOAT=1 output: %s" % out_one)

        msvc = is_msvc_driver(cc)
        is_clang_cl = Path(cc).name.lower() in ("clang-cl", "clang-cl.exe")
        if is_x86() and ((not msvc) or is_clang_cl):
            # Test FMA execution when CPU supports FMA (skip exec only on pre-FMA CPUs).
            try:
                out_fma = compile_and_run(cc, env, workdir, "one_fma", ["SPU_HOST_FLOAT=1"], ["-mfma"])
                print("host_float=1+fma: %s" % out_fma)
                if "host_float=1 " not in out_fma or "failures=0" not in out_fma:
                    raise RuntimeError("unexpected SPU_HOST_FLOAT=1 -mfma output: %s" % out_fma)
            except RuntimeError as exc:
                if "SIGILL" not in str(exc):
                    raise
                print("host_float=1+fma exec skipped (host CPU lacks FMA)")

        check_asm(cc, env, workdir)
    print("PASS: spu_host_float (%s)" % cc)


if __name__ == "__main__":
    main()
