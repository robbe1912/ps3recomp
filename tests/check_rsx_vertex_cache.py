"""Compile and run synthetic behavioral tests against production RSX vertex cache."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def extract_between(text, start_marker, end_marker, include_end=False):
    start = text.index(start_marker)
    end = text.index(end_marker, start)
    if include_end:
        end += len(end_marker)
    return text[start:end]


def expand(source):
    record = extract_between(source, "typedef struct {", "} D3D12DrawRecord;", include_end=True)
    vc_io_decl = extract_between(source, "static struct { VPSlot* dst;", "\n", include_end=True)
    upload_tris_strip = extract_between(
        source,
        "static u32 upload_tris_vp_indexed(",
        "/* A compatible TRIANGLES continuation",
    )
    draw_callbacks = extract_between(
        source,
        "static int vp_triangle_can_merge(",
        "static void d3d12_bind_texture(",
    )
    vc_impl = extract_between(
        source,
        "enum { VC_ENTRY_COUNT = 1u << 18",
        "#else /* !_WIN32 */",
    )
    template = (ROOT / "tests/rsx_vertex_cache_fixture.c.in").read_text(encoding="utf-8")
    return (
        template.replace("@RECORD@", record)
        .replace("@UPLOAD_INDEXED@", vc_io_decl + "\n" + upload_tris_strip)
        .replace("@DRAW_CALLBACKS@", draw_callbacks)
        .replace("@VC_IMPL@", vc_impl)
    )


def find_windows_toolchain(cc_arg):
    env = os.environ.copy()
    if cc_arg:
        resolved = shutil.which(cc_arg, path=env.get("PATH"))
        if resolved:
            return resolved, env
        if Path(cc_arg).is_file():
            return cc_arg, env
    vswhere = Path(r"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe")
    if vswhere.is_file():
        vs_path = subprocess.check_output(
            [str(vswhere), "-latest", "-products", "*", "-property", "installationPath"],
            text=True,
        ).strip()
        if vs_path:
            vcvars = Path(vs_path) / r"VC\Auxiliary\Build\vcvars64.bat"
            if vcvars.is_file():
                out = subprocess.check_output(
                    f'cmd /s /c ""{vcvars}" >nul && set"', shell=True, text=True
                )
                for line in out.splitlines():
                    if "=" in line:
                        k, v = line.split("=", 1)
                        env[k] = v
            for extra in (
                r"C:\Program Files\LLVM\bin",
                str(Path(vs_path) / r"VC\Tools\Llvm\x64\bin"),
            ):
                if Path(extra).is_dir() and extra not in env.get("PATH", ""):
                    env["PATH"] = extra + ";" + env.get("PATH", "")
    for cand in (cc_arg, "clang-cl", "clang", "cl"):
        if not cand:
            continue
        resolved = shutil.which(cand, path=env.get("PATH"))
        if resolved:
            return resolved, env
    raise RuntimeError("No usable C compiler found for rsx_vertex_cache test")


def main():
    if os.name != "nt":
        print("SKIP rsx_vertex_cache (Windows D3D12 backend only)")
        return
    parser = argparse.ArgumentParser()
    parser.add_argument("--cc", default=os.environ.get("CC"))
    args = parser.parse_args()

    cc, env = find_windows_toolchain(args.cc)
    backend_src = (ROOT / "libs/video/rsx_d3d12_backend.c").read_text(encoding="utf-8")

    with tempfile.TemporaryDirectory(prefix="rsx-vertex-cache-") as tmpdir:
        out = Path(tmpdir)
        src = out / "test_rsx_vertex_cache.c"
        exe = out / "test_rsx_vertex_cache.exe"
        src.write_text(expand(backend_src), encoding="utf-8")

        sources = [
            str(src),
            str(ROOT / "runtime/memory/vm_watch.c"),
            str(ROOT / "libs/video/rsx_vertex_fetch.c"),
        ]
        includes = [
            str(ROOT / "include"),
            str(ROOT / "libs/video"),
            str(ROOT / "runtime/memory"),
        ]
        cc_name = Path(cc).name.lower()
        if cc_name in ("clang-cl", "clang-cl.exe", "cl", "cl.exe"):
            cmd = (
                [cc, "/nologo", "/std:c11", "/D_CRT_SECURE_NO_WARNINGS"]
                + ["/I" + p for p in includes]
                + sources
                + ["/Fe" + str(exe), "/Fo" + str(out) + os.sep]
            )
        else:
            cmd = (
                [cc, "-std=gnu11", "-D_CRT_SECURE_NO_WARNINGS"]
                + ["-I" + p for p in includes]
                + sources
                + ["-o", str(exe)]
            )
        build = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=120)
        if build.returncode != 0:
            sys.stderr.write(build.stdout + build.stderr)
            raise RuntimeError(f"Compilation failed with exit code {build.returncode}")

        modes = [
            ("off", {"RSX_VC_CACHE": None, "PS3RECOMP_VM_WRITE_WATCH": None}),
            ("no_watch", {"RSX_VC_CACHE": "1", "PS3RECOMP_VM_WRITE_WATCH": None}),
            ("on", {"RSX_VC_CACHE": "1", "PS3RECOMP_VM_WRITE_WATCH": "1", "RSX_VC_CACHE_MB": "16"}),
        ]
        for mode, overrides in modes:
            run_env = env.copy()
            for k, v in overrides.items():
                if v is None:
                    run_env.pop(k, None)
                else:
                    run_env[k] = v
            res = subprocess.run([str(exe), mode], env=run_env, capture_output=True, text=True, timeout=60)
            if res.returncode != 0 or f"PASS rsx_vertex_cache mode={mode}" not in res.stdout:
                sys.stderr.write(res.stdout + res.stderr)
                raise RuntimeError(f"rsx_vertex_cache mode={mode} failed (rc={res.returncode})")
            print(res.stdout.strip())


if __name__ == "__main__":
    main()
