/* When the legacy atlas texture (descriptor 0, R8) must be uploaded.
 *
 * Only a record without a vertex program samples it (textured, pipeline
 * state "tex"). A record with a vertex program samples its own descriptor
 * window, which vp_upload_tex_slot fills, also for a B8 texture. A bind of any
 * B8 texture marks the atlas dirty, so a title that draws with vertex programs
 * and binds one B8 texture per frame paid two resource creations and a full
 * copy per frame for a texture that no draw sampled.
 *
 * rsx_atlas_plan() gives what a batch does with the atlas:
 *   RSX_ATLAS_KEEP    nothing to do: not bound, or the texture is current
 *   RSX_ATLAS_UPLOAD  a record of the batch samples it, or no atlas resource
 *                    exists yet: create and copy
 *   RSX_ATLAS_SKIP    bound and out of date, a resource exists, but no record
 *                    samples it
 * After a skip the atlas stays dirty, and the caller sets `skipped`. The
 * upload then happens in the first batch that needs it, also when another
 * texture is bound by then. */
#ifndef RSX_D3D12_ATLAS_H
#define RSX_D3D12_ATLAS_H

enum { RSX_ATLAS_KEEP = 0, RSX_ATLAS_UPLOAD = 1, RSX_ATLAS_SKIP = 2 };

/* 1 when the atlas is out of date for a batch: the cheap test before the walk
 * over the records. */
static int rsx_atlas_stale(int bound, int ready, int dirty, int skipped)
{
    return (bound || skipped) && (!ready || dirty);
}

/* 1 when a record samples the atlas. */
static int rsx_atlas_sampled(int is_vp, int is_clear, int textured)
{
    return !is_vp && !is_clear && textured;
}

static int rsx_atlas_plan(int bound, int ready, int dirty, int skipped, int sampled)
{
    if (!rsx_atlas_stale(bound, ready, dirty, skipped)) return RSX_ATLAS_KEEP;
    /* A skip needs a ready atlas. The pipeline choice counts a skip as a present
     * atlas, so a draw must not run with a resource that does not exist. */
    if (!ready) return RSX_ATLAS_UPLOAD;
    return sampled ? RSX_ATLAS_UPLOAD : RSX_ATLAS_SKIP;
}

/* The fallback pipelines choose between the atlas and the colour pixel shader
 * by "an atlas is uploaded". A skipped upload counts, so the choice does not
 * change. */
static int rsx_atlas_present(int ready, int skipped)
{
    return ready || skipped;
}

/* The plan results of the process, for the [ATLASUPLOAD] line. Cumulative: a
 * new device does not clear them. */
struct rsx_atlas_counts { unsigned batches, skipped, uploaded, no_resource; };

/* Counts one plan result. `ready` is the atlas state before the batch. Returns
 * 1 when the line is due: at the first skip or upload, then at each 4096th
 * batch. A ride stops the process from outside, so no line waits for the
 * end. */
static int rsx_atlas_count(struct rsx_atlas_counts* c, int plan, int ready)
{
    c->batches++;
    if (plan == RSX_ATLAS_SKIP) c->skipped++;
    if (plan == RSX_ATLAS_UPLOAD) { c->uploaded++; if (!ready) c->no_resource++; }
    return (plan != RSX_ATLAS_KEEP && c->skipped + c->uploaded == 1) || c->batches % 4096 == 0;
}
#endif
