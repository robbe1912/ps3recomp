/* Stale reads of listed CPU-read surfaces. The fake GPU timeline and the
 * scenario helpers are shared with the other CPU surface fixtures; the
 * production read path, fence helper and surface prefetch are injected
 * unchanged. */
#include "cpu_surface_fake_gpu.h"

/* PRODUCTION */
#undef getenv

#include "cpu_surface_fake_scenario.h"

static int run_config(const char *stale, const char *list) {
  fixture_prefetch_env = list;
  fixture_stale_env = stale;
  cpu_surface_prefetch_configure(list);
  cpu_surface_stale_configure(stale);
  cpu_surface_stale_attach();
  return 0;
}

int main(int argc, char **argv) {
#ifdef _WIN32
  _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
  static uint8_t memory[0x10000];
  vm_base = memory;
  if (argc >= 2 && !strcmp(argv[1], "config"))
    return run_config(argc >= 3 ? argv[2] : NULL, argc >= 4 ? argv[3] : "");
  if (argc == 2 && !strcmp(argv[1], "removed-land")) {
    boot("1F00", "1F00");
    OffRT *r = surface(0, 0x1F00, 0x1000);
    batch(r, 0x11);
    read_byte(r, 0);
    batch(r, 0x22);
    gpu_run();
    gpu_removed = 1;
    idle_batch();
    fprintf(stderr, "FAIL: device removal treated as a completed copy\n");
    return 1;
  }
  if (argc == 2 && !strcmp(argv[1], "switchoff")) {
    /* Case 3: the surface is prefetched but not listed. */
    boot("1F00", NULL);
    OffRT *r = surface(0, 0x1F00, 0x1000);
    batch(r, 0x11);
    read_byte(r, 0);
    batch(r, 0x22);
    CpuSurfacePrefetch *e = cpu_surface_prefetch_entry(r);
    REQUIRE(e && !e->stale && e->generation == 2, "prefetched, not listed");
    unsigned waits = host_waits;
    REQUIRE(read_byte(r, 8) == 0x22 && host_waits == waits + 1 && e->used == 1 &&
                e->kept == 0,
            "case 3: the switch is off, the read waits for the copy of the "
            "current generation");
    puts("PASS: stale surface reads off");
    return 0;
  }
  if (argc == 2 && !strcmp(argv[1], "noprefetch")) {
    /* Case 3 without the prefetch: the coherent path. */
    boot("", NULL);
    OffRT *r = surface(0, 0x1F00, 0x1000);
    batch(r, 0x11);
    read_byte(r, 0);
    batch(r, 0x22);
    unsigned waits = host_waits;
    REQUIRE(read_byte(r, 8) == 0x22 && host_waits == waits + 2 &&
                coherent_copies() == 2 && s_cpu_surface_prefetch_count == 0,
            "case 3: both lists are empty, the read waits for the GPU");
    puts("PASS: stale surface reads off");
    return 0;
  }
  if (argc == 2 && !strcmp(argv[1], "staleonly")) {
    /* The stale list names a surface that the prefetch list does not. */
    boot("", "1F00");
    OffRT *r = surface(0, 0x1F00, 0x1000);
    batch(r, 0x11);
    CpuSurfacePrefetch *e = cpu_surface_prefetch_entry(r);
    REQUIRE(e && e->stale && s_cpu_surface_prefetch_count == 1 &&
                s_cpu_surface_stale_count == 1,
            "the stale list alone creates the entry");
    REQUIRE(read_byte(r, 0) == 0x11 && coherent_copies() == 1,
            "the first read is coherent");
    batch(r, 0x22);
    REQUIRE(prefetch_copies() == 1, "the read asked for a copy of generation 2");
    unsigned waits = host_waits;
    REQUIRE(read_byte(r, 8) == 0x11 && host_waits == waits && e->kept == 1,
            "case 2: the read returns the previous copy at once");
    gpu_run();
    idle_batch();
    REQUIRE(e->landed == 1 && read_byte(r, 8) == 0x22 && host_waits == waits,
            "generation 2 lands and is read at once");
    puts("PASS: stale surface reads without the prefetch list");
    return 0;
  }

  /* 1. The list: each listed offset is a stale prefetch entry. */
  run_config(NULL, "");
  REQUIRE(s_cpu_surface_stale_count == 0 && s_cpu_surface_prefetch_count == 0,
          "unset list enables nothing");
  run_config("", "");
  REQUIRE(s_cpu_surface_stale_count == 0 && s_cpu_surface_prefetch_count == 0,
          "empty list enables nothing");
  run_config("02A30480,1f00", "");
  REQUIRE(s_cpu_surface_stale_count == 2 && s_cpu_surface_prefetch_count == 2 &&
              s_cpu_surface_prefetch[0].off == 0x02A30480u &&
              s_cpu_surface_prefetch[0].stale &&
              s_cpu_surface_prefetch[0].slot == -1 &&
              s_cpu_surface_prefetch[1].off == 0x1F00 &&
              s_cpu_surface_prefetch[1].stale,
          "a listed offset is a prefetch entry without the prefetch list");
  run_config("2F00,3F00,4F00", "1F00,2F00");
  REQUIRE(s_cpu_surface_stale_count == 3 && s_cpu_surface_prefetch_count == 4 &&
              s_cpu_surface_prefetch[0].off == 0x1F00 &&
              !s_cpu_surface_prefetch[0].stale &&
              s_cpu_surface_prefetch[1].off == 0x2F00 &&
              s_cpu_surface_prefetch[1].stale &&
              s_cpu_surface_prefetch[2].off == 0x3F00 &&
              s_cpu_surface_prefetch[2].stale &&
              s_cpu_surface_prefetch[3].off == 0x4F00 &&
              s_cpu_surface_prefetch[3].stale,
          "a listed offset that is prefetched keeps its entry; the others "
          "are appended");

  /* 2. Case 1: no completed copy, the read waits for the current
   *    generation. */
  boot("1F00,5000", "1F00");
  OffRT *r = surface(0, 0x1F00, 0x1000); /* listed */
  OffRT *u = surface(2, 0x5000, 0x3000); /* prefetched, not listed */
  batch(r, 0x11);
  CpuSurfacePrefetch *e = cpu_surface_prefetch_entry(r);
  CpuSurfacePrefetch *f = cpu_surface_prefetch_entry(u);
  REQUIRE(e && e->stale && f && !f->stale,
          "one listed entry and one prefetched entry");
  REQUIRE(prefetch_copies() == 0, "no copy before a read");
  unsigned waits = host_waits;
  REQUIRE(read_byte(r, 8) == 0x11 && coherent_copies() == 1 &&
              host_waits == waits + 2 && e->kept == 0,
          "case 1: a read before the first completed copy waits for the GPU");

  /* 3. Case 2: a copy of an older generation exists, and the copy of the
   *    current generation is on the GPU. */
  batch(r, 0x22);
  REQUIRE(prefetch_copies() == 1 && e->generation == 2 &&
              gpu_executed < gpu_submitted,
          "the first read asked for a copy of generation 2; it is on the GPU");
  waits = host_waits;
  REQUIRE(read_byte(r, 8) == 0x11 && read_byte(r, 0) == 0x11 &&
              read_byte(r, 63) == 0x11 && coherent_copies() == 1 &&
              host_waits == waits && e->kept == 3,
          "case 2: the read returns the previous copy at once");
  batch(r, 0x33);
  REQUIRE(e->landed == 0 && vm_base[r->cpu_address + 8] == 0x11 &&
              prefetch_copies() == 1 && host_waits == waits,
          "a copy still on the GPU does not land, and no fence is waited for");
  gpu_run();
  idle_batch();
  REQUIRE(e->landed == 1 && r->cpu_generation == 2 &&
              vm_base[r->cpu_address + 8] == 0x22 && host_waits == waits,
          "the completed copy lands at the next refresh");
  REQUIRE(prefetch_copies() == 2 && e->generation == 3,
          "the stale reads asked for a copy of generation 3");
  REQUIRE(read_byte(r, 8) == 0x22 && host_waits == waits && e->kept == 4,
          "the read returns generation 2 at once while the GPU holds 3");

  /* 4. Case 4: a surface that is not in the list waits for its current
   *    generation. */
  batch(u, 0x21);
  waits = host_waits;
  REQUIRE(read_byte(u, 8) == 0x21 && coherent_copies() == 2 &&
              host_waits == waits + 2 && f->kept == 0,
          "case 4: a read of the other surface waits for its first copy");
  gpu_run();
  idle_batch();
  REQUIRE(e->landed == 2 && r->cpu_generation == 3 &&
              vm_base[r->cpu_address + 8] == 0x33,
          "generation 3 lands");
  gpu_run();
  batch(u, 0x22);
  batch(r, 0x44);
  batch(u, 0x23);
  waits = host_waits;
  REQUIRE(read_byte(r, 8) == 0x33 && host_waits == waits && e->kept == 5,
          "the listed surface keeps its copy");
  REQUIRE(read_byte(u, 8) == 0x23 && coherent_copies() == 3 &&
              host_waits == waits + 2 && f->kept == 0,
          "case 4: the other surface waits for its current generation");

  /* 5. The land never replaces a newer copy that the guest bytes hold. */
  gpu_run();
  idle_batch();
  REQUIRE(e->landed == 3 && r->cpu_generation == 4, "generation 4 lands");
  gpu_run(); /* the copy of generation 4 is complete and is not needed */
  {
    Op op = {OP_WRITE, NULL, r->res, 0, 0x55, NULL, 0};
    gpu_push(op);
    r->gpu_generation++;
    cpu_surface_copy(r); /* a snapshot or a retirement copies coherently */
  }
  idle_batch();
  REQUIRE(r->cpu_generation == 5 && vm_base[r->cpu_address + 8] == 0x55 &&
              e->landed == 3,
          "an older completed copy never replaces a newer coherent copy");

  /* 6. A copy of another layout never lands. */
  gpu_run();
  idle_batch(); /* the guest bytes hold generation 5 already: nothing is owed */
  REQUIRE(e->landed == 3 && e->generation == 5 && r->cpu_generation == 5,
          "a copy of the generation the guest bytes hold does not land");
  REQUIRE(read_byte(r, 8) == 0x55, "the current generation is read");
  batch(r, 0x66); /* queues generation 6 */
  gpu_run();
  r->cpu_pitch = 64; /* cpu_surface_bind: a new pitch drops the guest copy */
  r->cpu_generation = 0;
  idle_batch();
  REQUIRE(r->cpu_generation == 0 && vm_base[r->cpu_address + 8] == 0x55 &&
              e->landed == 3,
          "a copy of another layout never lands");
  r->cpu_pitch = 32;
  r->cpu_generation = 5;
  idle_batch();
  REQUIRE(r->cpu_generation == 6 && vm_base[r->cpu_address + 8] == 0x66 &&
              e->landed == 4,
          "the copy lands once the layout is the layout of the copy again");
  cpu_surface_prefetch_shutdown();
  REQUIRE(s_cpu_surface_prefetch_count == 0 && s_cpu_surface_stale_count == 0,
          "shutdown clears both lists");
  puts("PASS: stale surface reads wait for no fence after the first copy");
  return 0;
}
