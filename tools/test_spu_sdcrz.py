#!/usr/bin/env python3
"""Verify SDCRZ storage controls using synthetic data and real channels."""
import os
import shlex
import subprocess
import tempfile
from pathlib import Path

if os.name == "nt":
    print("SKIP: SDCRZ fixture currently requires a POSIX C compiler")
    raise SystemExit(0)
root = Path(__file__).resolve().parents[1]
spu = root / "runtime/spu"
common = ["spu_drain.c", "spu_lockstep.c", "spu_coherency.c", "spu_workload.c",
          "spurs_policy.c", "spurs_job.c", "spu_tsp_weak.c", "spu_vm_pagemap.c",
          "spurs_policy_blob_weak.c", "spu_interp.c", "spu_float_simd.c", "spu_task_lifecycle.c"]
env = {k: v for k, v in os.environ.items()
       if not k.startswith(("SPU_", "SPURS_", "YDKJ_", "LBP_", "GH3_"))}
with tempfile.TemporaryDirectory(prefix="spu-sdcrz-") as tmp:
    binary = Path(tmp) / "fixture"
    subprocess.run([os.environ.get("CC", "cc"), "-std=gnu17", "-O1", "-UNDEBUG",
                    *shlex.split(os.environ.get("CFLAGS", "")), "-pthread",
                    "-I" + str(root / "include"), "-I" + str(spu),
                    "-I" + str(root / "runtime/platform"),
                    str(spu / "tests/test_spu_sdcrz.c"),
                    *[str(spu / name) for name in common],
                    str(root / "runtime/platform/win32_compat.c"),
                    str(root / "runtime/memory/guest_read_sync.c"), "-lm",
                    "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True, timeout=10, env=env, cwd=tmp)
    subprocess.run([str(binary), "repeat-ownership"], check=True, timeout=10,
                   # The merged limiter also gates the halt on SPU_DMA_REPEAT_SECS; zero keeps this case on the count.
                   env={**env, "SPU_DMA_REPEAT_LIMIT": "4", "SPU_DMA_REPEAT_SECS": "0"}, cwd=tmp)
    subprocess.run([str(binary), "ipm-sdcrz"], check=True, timeout=10,
                   env={**env, "SPU_INPLACE_MERGE": "1",
                        "SPU_INPLACE_MERGE_IMAGES": "211"}, cwd=tmp)
    subprocess.run([str(binary), "ipm-atomic"], check=True, timeout=10,
                   env={**env, "SPU_INPLACE_MERGE": "1",
                        "SPU_INPLACE_MERGE_IMAGES": "211"}, cwd=tmp)
    subprocess.run([str(binary), "ipm-list"], check=True, timeout=10,
                   env={**env, "SPU_INPLACE_MERGE": "1",
                        "SPU_INPLACE_MERGE_IMAGES": "211"}, cwd=tmp)
