#!/usr/bin/env python3
"""Verify spu_ls_read128 / spu_ls_write128 semantics, inlining, and mutants.

Runs functional tests (SPU_LS_PROBES=0/1, SPU_SIMD=0/1), inspects generated
assembly at -O2 to confirm zero out-of-line calls to spu_ls_read128,
spu_ls_write128, spu_ls_load16, and spu_ls_store16, verifies clean -O0
compilation of an unused include, and rejects planted mutants.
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
#include "spu_context.h"

void lifted_ls_sample(spu_context* ctx)
{
    uint32_t sp = ctx->gpr[1]._u32[0];
    uint32_t base = ctx->gpr[2]._u32[0];
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t off = i * 64u;
        u128 a = spu_ls_read128(ctx, sp + off);
        u128 b = spu_ls_read128(ctx, sp + off + 16u);
        u128 c = spu_ls_read128(ctx, base + off);
        u128 d = spu_ls_read128(ctx, base + off + 16u);
        spu_ls_write128(ctx, sp + off + 32u, a);
        spu_ls_write128(ctx, sp + off + 48u, b);
        spu_ls_write128(ctx, base + off + 32u, c);
        spu_ls_write128(ctx, base + off + 48u, d);
    }
    spu_ls_write128(ctx, 0x2000u, ctx->gpr[3]);
    spu_ls_write128(ctx, 0x2010u, ctx->gpr[4]);
    spu_ls_write128(ctx, 0x2020u, ctx->gpr[5]);
    ctx->gpr[6] = spu_ls_read128(ctx, 0x2030u);
    ctx->gpr[7] = spu_ls_read128(ctx, 0x2040u);
}
"""

UNUSED_INCLUDE_SRC = r"""
#include "spu_context.h"

int unused_include_ok(void)
{
    return (int)sizeof(spu_context);
}
"""

CALL_HOT_RE = re.compile(
    r"\b(?:callq?|jmp|bl|b)\s+_?spu_ls_(?:write128|read128|load16|store16)\b"
)

# name -> (old_text, new_text, mode)
# mode: "func_probes0_scalar" | "func_probes1_scalar" | "asm_probes0"
MUTANTS = {
    "write-align-mask-dropped": (
        "    lsa &= SPU_LS_MASK & ~0xFu;\n    uint8_t* p = &ctx->ls[lsa];",
        "    lsa &= SPU_LS_MASK;\n    uint8_t* p = &ctx->ls[lsa];",
        "func_probes0_scalar",
    ),
    "read-wrap-mask-dropped": (
        "    return spu_ls_load16(&ctx->ls[lsa & SPU_LS_MASK & ~0xFu]);",
        "    return spu_ls_load16(&ctx->ls[lsa & 0x1FFF0u]);",
        "func_probes0_scalar",
    ),
    "load-bswap-dropped": (
        "    v._u32[0] = SPU_BSWAP32(w0); v._u32[1] = SPU_BSWAP32(w1);",
        "    v._u32[0] = w0; v._u32[1] = SPU_BSWAP32(w1);",
        "func_probes0_scalar",
    ),
    "store-bswap-dropped": (
        "    uint32_t w2 = SPU_BSWAP32(val._u32[2]), w3 = SPU_BSWAP32(val._u32[3]);",
        "    uint32_t w2 = SPU_BSWAP32(val._u32[2]), w3 = val._u32[3];",
        "func_probes0_scalar",
    ),
    "probes-gate-inverted": (
        "    if (__builtin_expect(g_spu_ls_gate != 0, 0))\n"
        "        spu_ls_write_probes(ctx, lsa, val, p);",
        "    if (__builtin_expect(g_spu_ls_gate == 0, 0))\n"
        "        spu_ls_write_probes(ctx, lsa, val, p);",
        "func_probes1_scalar",
    ),
    "write128-forced-noinline": (
        "SPU_ALWAYS_INLINE void spu_ls_write128(",
        "static SPU_NOINLINE_COLD void spu_ls_write128(",
        "asm_probes0",
    ),
    "read128-forced-noinline": (
        "SPU_ALWAYS_INLINE u128 spu_ls_read128(",
        "static SPU_NOINLINE_COLD u128 spu_ls_read128(",
        "asm_probes0",
    ),
}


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


def is_clang_cl_driver(cc):
    return Path(cc).name.lower() in ("clang-cl", "clang-cl.exe")


def run_cmd(cmd, env, cwd):
    res = subprocess.run(
        cmd, cwd=cwd, env=env, capture_output=True, text=True,
        errors="replace", timeout=120
    )
    if res.returncode != 0:
        raise RuntimeError(
            "command failed (%d): %s\n%s\n%s"
            % (res.returncode, " ".join(map(str, cmd)),
               res.stdout[-3000:], res.stderr[-3000:])
        )
    return res


def make_include_dirs(override_spu_dir=None):
    dirs = []
    if override_spu_dir is not None:
        dirs.append(override_spu_dir)
    dirs += [ROOT / "include", ROOT / "runtime/spu"]
    return dirs


def compile_and_run_fixture(cc, env, workdir, name, defines, extra_flags,
                            override_spu_dir=None):
    msvc = is_msvc_driver(cc)
    clang_cl = is_clang_cl_driver(cc)
    exe = workdir / (name + (".exe" if os.name == "nt" else ""))
    includes = make_include_dirs(override_spu_dir)
    src = ROOT / "runtime/spu/tests/test_spu_ls_inline.c"
    if msvc:
        obj_dir = workdir / (name + "_obj")
        obj_dir.mkdir(exist_ok=True)
        cmd = [cc, "/nologo", "/TC", "/O2", "/std:c11", "/D_CRT_SECURE_NO_WARNINGS"]
        if clang_cl:
            cmd += ["/clang:-Wall", "/clang:-Wextra", "/clang:-Werror"]
        else:
            cmd += ["/W4", "/WX"]
        cmd += ["/I" + str(p) for p in includes]
        cmd += ["/D" + d for d in defines]
        cmd += [("/clang:" + f if clang_cl and f.startswith("-") else f)
                for f in extra_flags]
        cmd += [str(src), "/Fe" + str(exe), "/Fo" + str(obj_dir) + os.sep]
    else:
        cmd = [cc, "-O2", "-std=c11", "-Wall", "-Wextra", "-Werror"]
        cmd += ["-I" + str(p) for p in includes]
        cmd += ["-D" + d for d in defines]
        cmd += list(extra_flags)
        cmd += [str(src), "-o", str(exe)]
    run_cmd(cmd, env, workdir)
    return run_cmd([str(exe)], env, workdir).stdout.strip()


def compile_asm(cc, env, workdir, name, defines, extra_flags,
                override_spu_dir=None, src_text=ASM_PROBE_SRC, opt="O2"):
    msvc = is_msvc_driver(cc)
    clang_cl = is_clang_cl_driver(cc)
    src = workdir / (name + ".c")
    src.write_text(src_text, encoding="utf-8")
    asm_path = workdir / (name + ".s")
    includes = make_include_dirs(override_spu_dir)
    if msvc:
        opt_flag = "/Od" if opt == "O0" else "/O2"
        cmd = [cc, "/nologo", "/TC", opt_flag, "/std:c11",
               "/D_CRT_SECURE_NO_WARNINGS", "/Fa" + str(asm_path), "/c"]
        if clang_cl:
            cmd += ["/clang:-Wall", "/clang:-Wextra", "/clang:-Werror"]
        else:
            cmd += ["/W4", "/WX"]
        cmd += ["/I" + str(p) for p in includes]
        cmd += ["/D" + d for d in defines]
        cmd += [("/clang:" + f if clang_cl and f.startswith("-") else f)
                for f in extra_flags]
        cmd += [str(src), "/Fo" + str(workdir / (name + ".obj"))]
    else:
        opt_flag = "-O0" if opt == "O0" else "-O2"
        cmd = [cc, opt_flag, "-std=c11", "-Wall", "-Wextra", "-Werror", "-S"]
        cmd += ["-I" + str(p) for p in includes]
        cmd += ["-D" + d for d in defines]
        cmd += list(extra_flags)
        cmd += [str(src), "-o", str(asm_path)]
    run_cmd(cmd, env, workdir)
    return asm_path.read_text(encoding="utf-8", errors="replace")

def extract_function_asm(asm_text, func_name):
    lines = asm_text.splitlines()
    start_re = re.compile(r"^_?" + re.escape(func_name) + r"(?:\.cold)?:\s*(?:[#;@].*)?$")
    stop_re = re.compile(
        r"^\s*(?:\.seh_endproc|\.cfi_endproc|\.size\s+_?" + re.escape(func_name)
        + r"(?:\.cold)?,|\.section\b|\.data\b|\.bss\b|# -- End function|; -- End function)"
    )
    chunks = []
    i = 0
    while i < len(lines):
        if start_re.match(lines[i]):
            chunk = [lines[i]]
            i += 1
            while i < len(lines) and not stop_re.match(lines[i]):
                chunk.append(lines[i])
                i += 1
            chunks.append("\n".join(chunk))
        else:
            i += 1
    if not chunks:
        raise RuntimeError("assembly missing function %s" % func_name)
    return "\n".join(chunks)


def check_asm_text(asm_text, probes):
    bad_calls = CALL_HOT_RE.findall(asm_text)
    if bad_calls:
        raise RuntimeError(
            "out-of-line call to hot LS helper in probes=%d asm: %s"
            % (probes, bad_calls[:5])
        )
    fn_body = extract_function_asm(asm_text, "lifted_ls_sample")
    if probes == 0:
        for sym in ("g_spu_ls_gate", "spu_ls_read_probes", "spu_ls_write_probes"):
            if sym in fn_body:
                raise RuntimeError(
                    "SPU_LS_PROBES=0 lifted_ls_sample unexpectedly references %s" % sym
                )
    else:
        for sym in ("spu_ls_read_probes", "spu_ls_write_probes"):
            if sym not in fn_body:
                raise RuntimeError(
                    "SPU_LS_PROBES=1 lifted_ls_sample missing call to %s" % sym
                )
            if not re.search(r"^_?" + re.escape(sym) + r"(?:\.[\w.]+)?:", asm_text, re.M):
                raise RuntimeError(
                    "SPU_LS_PROBES=1 asm missing out-of-line definition of %s" % sym
                )


def stage_mutant(workdir, name, old_text, new_text):
    spu_src = ROOT / "runtime/spu/spu_context.h"
    orig = spu_src.read_bytes().decode("utf-8").replace("\r\n", "\n")
    count = orig.count(old_text)
    if count != 1:
        raise RuntimeError(
            "mutant %s anchor occurred %d times in spu_context.h" % (name, count)
        )
    # Copy runtime/spu and include so relative ../../include resolves inside the mutant tree.
    mroot = workdir / ("tree_" + name)
    mspu = mroot / "runtime/spu"
    mspu.mkdir(parents=True)
    shutil.copytree(ROOT / "include", mroot / "include")
    (mspu / "spu_context.h").write_bytes(orig.replace(old_text, new_text, 1).encode("utf-8"))
    return mspu


def run_mutants(cc, env, workdir):
    x86_flags = ["-mssse3"] if is_x86() and (not is_msvc_driver(cc) or is_clang_cl_driver(cc)) else []
    survivors = []
    for name, (old_text, new_text, mode) in MUTANTS.items():
        mspu = stage_mutant(workdir, name, old_text, new_text)
        # First verify the mutant compiles cleanly; a syntax error is not a valid kill.
        if mode == "func_probes0_scalar":
            try:
                compile_and_run_fixture(
                    cc, env, workdir, "bin_" + name,
                    ["SPU_LS_PROBES=0", "SPU_SIMD=0"], [],
                    override_spu_dir=mspu,
                )
                survivors.append(name)
            except RuntimeError as exc:
                if "FAIL (" not in str(exc):
                    raise RuntimeError("mutant %s failed to build instead of failing test: %s" % (name, exc))
                print("mutant %-26s KILLED (func probes=0)" % name)
        elif mode == "func_probes1_scalar":
            try:
                compile_and_run_fixture(
                    cc, env, workdir, "bin_" + name,
                    ["SPU_LS_PROBES=1", "SPU_SIMD=0"], [],
                    override_spu_dir=mspu,
                )
                survivors.append(name)
            except RuntimeError as exc:
                if "FAIL (" not in str(exc):
                    raise RuntimeError("mutant %s failed to build instead of failing test: %s" % (name, exc))
                print("mutant %-26s KILLED (func probes=1)" % name)
        elif mode == "asm_probes0":
            asm = compile_asm(
                cc, env, workdir, "asm_" + name,
                ["SPU_LS_PROBES=0", "SPU_SIMD=1"], x86_flags,
                override_spu_dir=mspu,
            )
            try:
                check_asm_text(asm, 0)
                survivors.append(name)
            except RuntimeError:
                print("mutant %-26s KILLED (asm probes=0)" % name)
        else:
            raise RuntimeError("unknown mutant mode: %s" % mode)
    if survivors:
        raise RuntimeError("surviving mutants: %s" % ", ".join(survivors))
    print("mutants: PASS (%d/%d killed)" % (len(MUTANTS), len(MUTANTS)))


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--compiler", help="C compiler to test (default: MV_CLANG / CC / clang-cl / cc)")
    ap.add_argument("--no-mutants", action="store_true", help="skip mutant checks")
    args = ap.parse_args()

    env = msvc_env.environ()
    if os.name == "nt":
        vs_llvm = r"C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\Llvm\x64\bin"
        if os.path.isdir(vs_llvm) and vs_llvm.lower() not in env.get("PATH", "").lower():
            env["PATH"] = vs_llvm + os.pathsep + env.get("PATH", "")
        if not env.get("CL"):
            env["CL"] = "/D_ALLOW_COMPILER_AND_STL_VERSION_MISMATCH"
    cc = resolve_compiler(args.compiler, env)
    x86_flags = ["-mssse3"] if is_x86() and (not is_msvc_driver(cc) or is_clang_cl_driver(cc)) else []

    with tempfile.TemporaryDirectory(prefix="spu_ls_inline_") as tmp:
        workdir = Path(tmp)
        # 1. Functional runs across SPU_LS_PROBES={0,1} and SPU_SIMD={0,1}.
        configs = [
            ("probes0_scalar", ["SPU_LS_PROBES=0", "SPU_SIMD=0"], []),
            ("probes1_scalar", ["SPU_LS_PROBES=1", "SPU_SIMD=0"], []),
            ("probes0_simd",   ["SPU_LS_PROBES=0", "SPU_SIMD=1"], x86_flags),
            ("probes1_simd",   ["SPU_LS_PROBES=1", "SPU_SIMD=1"], x86_flags),
        ]
        for label, defines, flags in configs:
            out = compile_and_run_fixture(cc, env, workdir, label, defines, flags)
            print("%-16s %s" % (label + ":", out))
            if "failures=0" not in out:
                raise RuntimeError("unexpected output for %s: %s" % (label, out))

        # 2. Emitted-code checks at -O2.
        for probes in (0, 1):
            asm = compile_asm(
                cc, env, workdir, "asm_p%d" % probes,
                ["SPU_LS_PROBES=%d" % probes, "SPU_SIMD=1"], x86_flags,
            )
            check_asm_text(asm, probes)
        print("asm check:       PASS (zero out-of-line hot LS calls, probes=0/1 clean)")

        # 3. Clean -O0 compile with unused include.
        compile_asm(
            cc, env, workdir, "unused_o0",
            ["SPU_LS_PROBES=1", "SPU_SIMD=0"], [],
            src_text=UNUSED_INCLUDE_SRC, opt="O0",
        )
        print("unused -O0:      PASS")

        # 4. Mutant checks.
        if not args.no_mutants:
            run_mutants(cc, env, workdir)

    print("PASS: spu_ls_inline (%s)" % cc)


if __name__ == "__main__":
    main()
