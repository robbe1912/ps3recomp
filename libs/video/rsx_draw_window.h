#ifndef PS3RECOMP_RSX_DRAW_WINDOW_H
#define PS3RECOMP_RSX_DRAW_WINDOW_H

#define RSX_DRAW_WINDOW_BATCHES 16u
typedef struct {
    unsigned remaining;
    int armed;
} rsx_draw_window;

/* The marker starts one window. Count every submitted batch, not just Presents. */
static inline int rsx_draw_window_take(rsx_draw_window* window, const char* path,
                                      int (*marker_ready)(const char*))
{
    if (!path || !*path) return 1;
    if (!window->armed) {
        if (!marker_ready(path)) return 0;
        window->armed = 1;
        window->remaining = RSX_DRAW_WINDOW_BATCHES;
    }
    if (!window->remaining) return 0;
    --window->remaining;
    return 1;
}
#endif
