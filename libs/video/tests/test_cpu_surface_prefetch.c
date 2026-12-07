/* Coherent prefetch of listed CPU-read surfaces. The fake GPU timeline and
 * the scenario helpers are shared with the other CPU surface fixtures; the
 * production coherent path, fence helper and surface prefetch are injected
 * unchanged. */
#include "cpu_surface_fake_gpu.h"

/* PRODUCTION */
#undef getenv

#include "cpu_surface_fake_scenario.h"

static int run_config(const char *list) {
  fixture_prefetch_env = list;
  cpu_surface_prefetch_configure(list);
  return 0;
}

int main(int argc, char **argv) {
#ifdef _WIN32
  _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
  static uint8_t memory[0x10000];
  vm_base = memory;
  if (argc == 3 && !strcmp(argv[1], "config"))
    return run_config(argv[2]);
  if (argc == 2 && !strcmp(argv[1], "removed-prefetch")) {
    boot("1F00",NULL);
    OffRT *r = surface(0, 0x1F00, 0x1000);
    idle_batch();
    read_byte(r, 0);
    batch(r, 0x11);
    REQUIRE(prefetch_copies() == 1, "copy queued");
    gpu_removed = 1;
    read_byte(r, 0);
    fprintf(stderr, "FAIL: device removal treated as a completed prefetch\n");
    return 1;
  }
  if (argc == 2 && !strcmp(argv[1], "removed-refresh")) {
    boot("1F00",NULL);
    OffRT *r = surface(0, 0x1F00, 0x1000);
    idle_batch();
    read_byte(r, 0);
    batch(r, 0x11);
    cpu_surface_prefetch_note(r);
    gpu_removed = 1;
    batch(r, 0x22);
    fprintf(stderr, "FAIL: device removal treated as a completed prefetch\n");
    return 1;
  }
  if (argc == 2 && !strcmp(argv[1], "removed-coherent")) {
    boot("",NULL);
    OffRT *r = surface(0, 0x1F00, 0x1000);
    batch(r, 0x11);
    gpu_removed = 1;
    read_byte(r, 0);
    fprintf(stderr,
            "FAIL: device removal treated as a completed coherent copy\n");
    return 1;
  }
  if (argc == 2 && !strcmp(argv[1], "removed-while-waiting")) {
    boot("1F00",NULL);
    OffRT *r = surface(0, 0x1F00, 0x1000);
    idle_batch();
    read_byte(r, 0);
    batch(r, 0x11);
    remove_on_wait = 1;
    read_byte(r, 0);
    fprintf(
        stderr,
        "FAIL: device removed during the prefetch wait treated as completed\n");
    return 1;
  }
  if (argc == 2 && !strcmp(argv[1], "recording")) {
    boot("1F00",NULL);
    s_cpu_surface_recording = 1;
    cpu_surface_prefetch_refresh();
    return 0;
  }
  /* Parsing (the stopping cases run in their own processes). */
  run_config("");
  REQUIRE(s_cpu_surface_prefetch_count == 0, "empty list enables nothing");
  run_config(NULL);
  REQUIRE(s_cpu_surface_prefetch_count == 0, "unset enables nothing");
  run_config("02A30480,1f00,FFFFFFFF");
  REQUIRE(s_cpu_surface_prefetch_count == 3 &&
              s_cpu_surface_prefetch[0].off == 0x02A30480 &&
              s_cpu_surface_prefetch[1].off == 0x1F00 &&
              s_cpu_surface_prefetch[2].off == 0xFFFFFFFFu &&
              s_cpu_surface_prefetch[0].slot == -1,
          "three hex offsets parsed");

  boot("1F00",NULL);
  OffRT *r = surface(0, 0x1F00, 0x1000);
  /* Generation 1 written; nothing read yet, so nothing prefetched. */
  batch(r, 0x11);
  REQUIRE(prefetch_copies() == 0, "no prefetch before the surface is read");
  REQUIRE(read_byte(r, 8) == 0x11 && coherent_copies() == 1,
          "first read is a coherent copy of generation 1");
  REQUIRE(read_byte(r, 8) == 0x11 && coherent_copies() == 1,
          "same generation is a hit");
  /* The read asked for the next generation to be copied ahead. */
  batch(r, 0x22);
  REQUIRE(prefetch_copies() == 1 && entry0()->generation == 2,
          "generation 2 prefetched behind its batch");
  gpu_run();
  unsigned waits = host_waits;
  REQUIRE(read_byte(r, 8) == 0x22 && coherent_copies() == 1 &&
              host_waits == waits,
          "completed prefetch serves generation 2 without a copy or a wait");
  REQUIRE(entry0()->used == 1 && entry0()->waited == 0,
          "prefetch counted as used");
  REQUIRE(read_byte(r, 0) == 0x22 && read_byte(r, 63) == 0x22,
          "every byte of the surface packed");
  /* Review reproduction: a newer generation completes after the prefetched
   * one. The read must observe it, exactly like the coherent control. */
  batch(r, 0x33);
  REQUIRE(prefetch_copies() == 2,
          "generation 3 prefetched (read since the last copy)");
  gpu_run();
  batch(r, 0x44);
  REQUIRE(prefetch_copies() == 2,
          "generation 4 not prefetched (no read since)");
  gpu_run();
  unsigned long long missed = entry0()->missed;
  REQUIRE(read_byte(r, 8) == 0x44, "read after generation 4 completed observes "
                                   "generation 4, never the prefetched 3");
  REQUIRE(coherent_copies() == 2 && entry0()->missed == missed + 1,
          "older prefetch falls back to a coherent copy");
  /* Prefetch still on the GPU: the read waits for that copy only. */
  batch(r, 0x55);
  REQUIRE(prefetch_copies() == 3, "generation 5 prefetched");
  waits = host_waits;
  REQUIRE(read_byte(r, 8) == 0x55 && coherent_copies() == 2 &&
              host_waits == waits + 1 && entry0()->waited == 1,
          "in-flight prefetch waited for, then served");
  /* Writes submitted after the prefetch was queued make it stale. */
  batch(r, 0x66);
  gpu_run();
  REQUIRE(prefetch_copies() == 4, "generation 6 prefetched");
  Op op = {OP_WRITE, NULL, r->res, 0, 0x77, NULL, 0};
  gpu_push(op);
  r->gpu_generation++;
  REQUIRE(read_byte(r, 8) == 0x77 && coherent_copies() == 3,
          "write after the prefetch: coherent copy of generation 7");
  /* The allocator is reset only once its previous copies finished. */
  batch(r, 0x88);
  REQUIRE(prefetch_copies() == 5, "generation 8 prefetched");
  REQUIRE(read_byte(r, 8) == 0x88, "generation 8 served (after waiting)");
  gpu_run();
  batch(r, 0x99);
  REQUIRE(prefetch_copies() == 6, "generation 9 prefetched");
  /* The GPU has not reached that copy; a read since wants the next one. */
  cpu_surface_prefetch_note(r);
  batch(r, 0xA1);
  REQUIRE(prefetch_copies() == 6,
          "no new copy while the allocator still backs the last one");
  REQUIRE(read_byte(r, 8) == 0xA1 && coherent_copies() == 4,
          "read still sees the newest generation, coherently");
  /* A changed layout never uses the old copy. */
  gpu_run();
  batch(r, 0xB1);
  gpu_run();
  REQUIRE(prefetch_copies() == 7, "generation B1 prefetched");
  r->cpu_pitch = 64;
  unsigned coherent = coherent_copies();
  REQUIRE(read_byte(r, 8) == 0xB1 && coherent_copies() == coherent + 1,
          "changed pitch takes the coherent copy");
  r->cpu_pitch = 32;
  r->cpu_generation = 0;
  REQUIRE(read_byte(r, 8) == 0xB1 && coherent_copies() == coherent + 1,
          "original layout served from the prefetch again");
  /* Retirement waits for a copy in flight and forgets it. */
  batch(r, 0xC1);
  REQUIRE(entry0()->generation == r->gpu_generation,
          "copy in flight before retirement");
  u64 old_generation = entry0()->generation;
  unsigned retire_waits = host_waits;
  cpu_surface_prefetch_retire(r);
  REQUIRE(host_waits == retire_waits + 1 && entry0()->slot == -1 &&
              entry0()->generation == 0,
          "retire waits for the copy and untracks");
  /* A new surface in the same slot restarts its generations: never serve the
   * old copy. */
  OffRT *n = surface(0, 0x1F00, 0x1000);
  {
    Op w = {OP_WRITE, NULL, n->res, 0, 0xD1, NULL, 0};
    gpu_push(w);
    n->gpu_generation = old_generation;
  }
  coherent = coherent_copies();
  REQUIRE(read_byte(n, 8) == 0xD1 && coherent_copies() == coherent + 1,
          "new surface with a reused generation number read coherently");
  /* Unlisted surfaces are never prefetched. */
  OffRT *u = surface(2, 0x5000, 0x3000);
  unsigned listed = prefetch_copies();
  batch(u, 0xE1);
  read_byte(u, 0);
  batch(u, 0xE2);
  REQUIRE(prefetch_copies() == listed && read_byte(u, 0) == 0xE2,
          "unlisted surface stays coherent and unprefetched");
  cpu_surface_prefetch_shutdown();
  REQUIRE(s_cpu_surface_prefetch_count == 0, "shutdown clears the list");
  puts("PASS: coherent surface prefetch, fence failure and retirement");
  return 0;
}
