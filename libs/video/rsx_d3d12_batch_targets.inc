/* Private to rsx_d3d12_backend.c. Slots stay fixed after target allocation. */

static int batch_color_same_offsets(const D3D12DrawRecord* a, const D3D12DrawRecord* b)
{
    return a->rt_off == b->rt_off && a->rt_mrt[0] == b->rt_mrt[0] &&
           a->rt_mrt[1] == b->rt_mrt[1] && a->rt_mrt[2] == b->rt_mrt[2];
}

static int batch_color_same_request(const D3D12DrawRecord* a, const D3D12DrawRecord* b,
                                    const u32 off[4])
{
    if (!batch_color_same_offsets(a, b) || a->rt_w != b->rt_w ||
        a->rt_h != b->rt_h || a->rt_fmt != b->rt_fmt)
        return 0;
    for (unsigned t = 0; t < 4; t++)
        if (off[t] && a->cpu_pitch[t] != b->cpu_pitch[t]) return 0;
    return 1;
}

static void batch_color_targets_prepare(u32 count)
{
    /* The caller pins resident inputs and outputs first. Keep allocation and CPU
     * registration in draw order. Do not reuse a failed or aliased allocation. */
    const D3D12DrawRecord* prev = NULL;
    int slots[4];
    for (u32 d = 0; d < count; d++) {
        const D3D12DrawRecord* dr = &s_d3d.draws[d];
        if (!dr->is_vp) continue;
        const u32 off[4] = { dr->rt_off, dr->rt_mrt[0], dr->rt_mrt[1], dr->rt_mrt[2] };
        if (prev && batch_color_same_request(prev, dr, off)) {
            for (unsigned t = 0; t < 4; t++)
                if (off[t]) cpu_surface_bind(slots[t], dr, t);
            continue;
        }
        prev = dr;
        for (unsigned t = 0; t < 4; t++) {
            if (!off[t]) continue;
            int slot = off_rt_get(off[t], dr->rt_w, dr->rt_h, dr->rt_fmt, dr->cpu_pitch[t]);
            cpu_surface_bind(slot, dr, t);
            slots[t] = slot;
            if (slot < 0) prev = NULL;
            for (unsigned i = 0; i < t; i++)
                if (off[i] && (off[i] == off[t] || slots[i] == slot)) prev = NULL;
        }
    }

    /* A later allocation can replace an earlier surface. Prepare the final
     * slots once for texture feedback, pipeline formats and command replay. */
    prev = NULL;
    const int* previous = NULL;
    for (u32 d = 0; d < count; d++) {
        const D3D12DrawRecord* dr = &s_d3d.draws[d];
        if (!dr->is_vp) continue;
        int* result = s_batch_color_slots[d];
        if (prev && batch_color_same_offsets(prev, dr)) {
            memcpy(result, previous, sizeof s_batch_color_slots[d]);
            continue;
        }
        result[0] = off_rt_find(dr->rt_off);
        for (unsigned t = 0; t < 3; t++) result[t + 1] = off_rt_find(dr->rt_mrt[t]);
        prev = dr;
        previous = result;
    }
}
