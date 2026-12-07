"""Compile the production stale CPU surface reads, the fence helper and the
surface prefetch against a fake D3D12 GPU timeline; check the four read cases,
stopping cases, wiring and mutants."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
START = "typedef struct CpuSurfaceRequest {"
STOP = "static void cpu_surface_snapshot_trace("
PREFETCH = "/* Prefetched copies of opted-in surfaces."
FENCE = "/* GPU fence completion."
STALE = "/* Stale reads of listed surfaces."
FAIL_STOP = "[CPUSURFACE] "


def exe_name():
    return "check.exe" if os.name == "nt" else "check"


def section(text, start, end):
    i = text.index(start)
    return text[i : text.index(end, i)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler")
    args = parser.parse_args()
    source = (ROOT / "libs/video/rsx_cpu_surface.inc").read_text(encoding="utf-8")
    for marker in (START, STOP, PREFETCH, FENCE, STALE):
        assert source.count(marker) == 1, marker
    assert (
        source.index(START)
        < source.index(FENCE)
        < source.index(PREFETCH)
        < source.index(STALE)
        < source.index("static void cpu_surface_copy(OffRT *r)")
        < source.index(STOP)
    )
    region = source[source.index(START) : source.index(STOP)]
    inputs = [
        "libs/video/rsx_cpu_surface.inc",
        "libs/video/rsx_d3d12_backend.c",
        "libs/video/tests/test_cpu_surface_stale.c",
        "libs/video/tests/cpu_surface_fake_gpu.h",
        "libs/video/tests/cpu_surface_fake_scenario.h",
        "tools/test_cpu_surface_stale.py",
    ]
    # Wiring that the compiled scenario cannot show.
    configure = section(
        region,
        "static void cpu_surface_prefetch_configure(",
        "static void cpu_surface_prefetch_untrack(",
    )
    assert configure.index("static void cpu_surface_stale_configure(") < configure.index(
        "static void cpu_surface_stale_attach("
    ), "the stale list is parsed, then attached to prefetch entries"
    land = section(
        region,
        "static void cpu_surface_stale_land(",
        "static void cpu_surface_prefetch_print(",
    )
    assert (
        land.index("e->generation<=r->cpu_generation")
        < land.index("cpu_surface_fence_reached(")
        < land.index("cpu_surface_prefetch_pack(")
    ), "the land packs a completed copy that is newer than the guest copy"
    assert "cpu_surface_fence_block" not in land, "the land never waits"
    refresh = section(
        region,
        "static void cpu_surface_prefetch_refresh(",
        "static void cpu_surface_prefetch_retire(",
    )
    assert refresh.index("cpu_surface_stale_land(e,r)") < refresh.index(
        "cpu_surface_prefetch_issue("
    ), "the land runs before the next copies take the allocator"
    read = section(source, "static void cpu_surface_read(", STOP)
    assert (
        read.index("cpu_surface_prefetch_note(r);")
        < read.index("if(cpu_surface_stale_keep(r))continue;")
        < read.index("cpu_surface_copy(r);")
    ), "a kept read is noted, so the refresh copies the current generation"
    init = section(
        region,
        "static void cpu_surface_prefetch_init(",
        "static void cpu_surface_prefetch_shutdown(",
    )
    assert (
        init.index('cpu_surface_prefetch_configure(getenv("RSX_CPU_SURFACE_PREFETCH"));')
        < init.index('cpu_surface_stale_configure(getenv("RSX_CPU_SURFACE_STALE"));')
        < init.index("cpu_surface_stale_attach();")
        < init.index("if(!s_cpu_surface_prefetch_count)return;")
    ), "the stale list is attached after both lists are parsed"
    snapshot = section(
        source, "static int cpu_surface_snapshot(", "static void cpu_surface_service("
    )
    assert "cpu_surface_copy(" in snapshot and "cpu_surface_stale_keep(" not in snapshot, (
        "a snapshot stays coherent"
    )
    retire = section(
        source, "static void cpu_surface_retire(", "static void cpu_surface_shutdown("
    )
    assert "cpu_surface_stale_keep(" not in retire, "the copy at retirement stays coherent"
    shutdown = section(
        source, "static void cpu_surface_shutdown(", "static void cpu_surface_capture("
    )
    assert shutdown.index("cpu_surface_prefetch_shutdown();") < shutdown.index(
        "cpu_surface_retire("
    )
    backend = (ROOT / "libs/video/rsx_d3d12_backend.c").read_text(encoding="utf-8")
    body = backend[backend.index("static void render_frame(void)\n{") :]
    body = body[: body.index("\nstatic ")]
    assert body.count("cpu_surface_prefetch_refresh();") == 1
    assert (
        body.index("submit_recorded_commands();")
        < body.index("cpu_surface_prefetch_refresh();")
        < body.index("cpu_surface_frame_complete();")
    ), "copies land after their batch is submitted"

    out = ROOT / "build/cpu-surface-stale-tests"
    out.mkdir(parents=True, exist_ok=True)
    fixture = (ROOT / "libs/video/tests/test_cpu_surface_stale.c").read_text(
        encoding="utf-8"
    )
    report = {
        "qualification": "Production bodies against an authored GPU model. Actual D3D12 coverage runs separately on Windows.",
        "inputs_sha256": {
            name: hashlib.sha256((ROOT / name).read_bytes()).hexdigest() for name in inputs
        },
        "commands": [],
        "mutants_rejected": [],
    }

    def save():
        (out / "result.json").write_text(json.dumps(report, indent=2), encoding="utf-8")

    assert fixture.count("/* PRODUCTION */") == 1
    compiler = (
        args.compiler
        or os.environ.get("MV_CLANG")
        or os.environ.get("CC")
        or ("clang-cl" if os.name == "nt" else "cc")
    )

    def build(name, text):
        folder = out / name
        folder.mkdir(exist_ok=True)
        c = folder / "check.c"
        c.write_text(fixture.replace("/* PRODUCTION */", text), encoding="utf-8")
        exe = folder / exe_name()
        if Path(compiler).name.lower() in ("cl", "cl.exe", "clang-cl", "clang-cl.exe"):
            cmd = [
                compiler,
                "/nologo",
                "/O2",
                "/UNDEBUG",
                "/std:c11",
                "/I" + str(ROOT / "libs/video"),
                "/I" + str(ROOT / "libs/video/tests"),
                str(c),
                "/Fo" + str(folder) + os.sep,
                "/Fe" + str(exe),
            ]
        else:
            cmd = [
                compiler,
                "-std=c11",
                "-O2",
                "-UNDEBUG",
                "-Wall",
                "-Wextra",
                "-Wno-unused-function",
                "-Wno-unused-parameter",
                "-I" + str(ROOT / "libs/video"),
                "-I" + str(ROOT / "libs/video/tests"),
                str(c),
                "-o",
                str(exe),
            ]
        r = subprocess.run(cmd, capture_output=True, text=True)
        (folder / "build.log").write_text(r.stdout + r.stderr, encoding="utf-8")
        report["commands"].append(
            {"command": cmd, "returncode": r.returncode, "kind": "build"}
        )
        save()
        assert r.returncode == 0, r.stdout + r.stderr
        return exe

    def run(exe, *args):
        r = subprocess.run(
            [str(exe), *args], capture_output=True, text=True, timeout=60
        )
        number = len(report["commands"])
        (out / f"run-{number:04d}.log").write_text(
            r.stdout + r.stderr, encoding="utf-8"
        )
        report["commands"].append(
            {"command": [str(exe), *args], "returncode": r.returncode, "kind": "run"}
        )
        save()
        return r

    def stops(r, message):
        return (
            r.returncode not in (0, 1)
            and FAIL_STOP + message in r.stderr
            and "FAIL:" not in r.stderr
        )

    MODES = ["switchoff", "noprefetch", "staleonly"]
    STOPS = [("removed-land", "GPU fence (device removed) failed")]
    BAD_CONFIGS = [
        "zz",
        "1,",
        ",1",
        "1,,2",
        "1F00,1f00",
        "100000000",
        "1,2,3,4,5",
        " 1",
        "0x1F00",
        "1F00 ",
        "-1",
    ]
# A fifth offset fails while the list is parsed, before it is attached; the
    # parse message tells that failure from the union bound of the two lists.
    PARSE = "RSX_CPU_SURFACE_STALE ("
    LIST_FULL = "RSX_CPU_SURFACE_STALE (up to 4 comma-separated hex offsets)"
    # The prefetch list holds four offsets; a fifth distinct one does not fit.
    CROWDED = ("5F00", "1F00,2F00,3F00,4F00")

    def full_pass(exe):
        for mode in [None, *MODES]:
            r = run(exe, *([mode] if mode else []))
            if r.returncode != 0 or "PASS" not in r.stdout:
                return (mode or "scenario") + ": " + (
                    r.stderr.strip().splitlines() or ["exit %d" % r.returncode]
                )[-1]
        for mode, message in STOPS:
            if not stops(run(exe, mode), message):
                return "stop " + mode
        for bad in BAD_CONFIGS:
            message = LIST_FULL if bad == "1,2,3,4,5" else PARSE
            if not stops(run(exe, "config", bad, ""), message):
                return "config %r accepted" % bad
        if not stops(run(exe, "config", *CROWDED), PARSE):
            return "config %r accepted" % (CROWDED,)
        return None

    exe = build("actual", region)
    failure = full_pass(exe)
    assert failure is None, failure
    print(run(exe).stdout.strip())
    print(
        "PASS stops: "
        + ", ".join(m for m, _ in STOPS)
        + "; "
        + str(len(BAD_CONFIGS) + 1)
        + " malformed lists rejected"
    )
    mutants = [
        (
            "keep-ignores-list",
            "    if(!e || !e->stale || !r->cpu_generation || r->cpu_generation==r->gpu_generation)return 0;\n",
            "    if(!e || !r->cpu_generation || r->cpu_generation==r->gpu_generation)return 0;\n",
        ),
        (
            "land-skips-fence",
            "    if(!cpu_surface_fence_reached(s_cpu_surface_prefetch_fence,e->fence))return;\n",
            "",
        ),
        (
            "land-blocks",
            "    if(!cpu_surface_fence_reached(s_cpu_surface_prefetch_fence,e->fence))return;\n",
            '    if(!cpu_surface_fence_reached(s_cpu_surface_prefetch_fence,e->fence))cpu_surface_fence_block(s_cpu_surface_prefetch_fence,s_cpu_surface_prefetch_event,e->fence,"prefetch GPU fence wait");\n',
        ),
        (
            "land-ignores-layout",
            " || cpu_surface_prefetch_moved(e,r,cpu_surface_prefetch_width(r)))return;\n",
            ")return;\n",
        ),
        (
            "land-replaces-newer-copy",
            "    if(!e->generation || e->generation<=r->cpu_generation || ",
            "    if(!e->generation || ",
        ),
        (
            "stale-reads-never-noted",
            "            cpu_surface_prefetch_note(r);\n            if(cpu_surface_stale_keep(r))continue;\n",
            "            if(cpu_surface_stale_keep(r))continue;\n            cpu_surface_prefetch_note(r);\n",
        ),
        (
            "attach-ignores-offset",
            "        s_cpu_surface_prefetch[j].stale=1;\n",
            "        s_cpu_surface_prefetch[0].stale=1;\n",
        ),
        (
            "attach-skips-new-entry",
            "        if(j==s_cpu_surface_prefetch_count) {\n"
            "            CpuSurfacePrefetch *e=&s_cpu_surface_prefetch[s_cpu_surface_prefetch_count++];\n"
            "            memset(e,0,sizeof *e);e->off=off;e->slot=-1;\n"
            "        }\n",
            "",
        ),
        (
            "stale-list-unbounded",
            "s_cpu_surface_stale_count==CPU_SURFACE_STALE_MAX)",
            "0)",
        ),
        (
            "stale-duplicate-offsets",
            "            if(s_cpu_surface_stale[i]==(u32)off)cpu_surface_fail",
            "            if(0)cpu_surface_fail",
        ),
    ]
    for name, before, after in mutants:
        assert region.count(before) == 1, (name, before)
        bad = build(name, region.replace(before, after))
        failure = full_pass(bad)
        assert failure is not None, "mutant survived: " + name
        report["mutants_rejected"].append(name)
        save()
        print("PASS mutant " + name + " rejected: " + failure)
    report["passed"] = True
    save()
    print(
        "PASS: stale CPU surface reads and wiring ("
        + str(len(mutants))
        + " mutants rejected)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
