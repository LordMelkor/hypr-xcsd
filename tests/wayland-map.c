// Stop between the initial configure and the first buffer commit.
// Toolkits commit again on focus/resize, masking a missed map decision.
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "xdg-shell.h"
#include "xdg-decoration.h"

static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct xdg_wm_base *shell;
static struct zxdg_decoration_manager_v1 *decorations;

static void global(void *data, struct wl_registry *registry, uint32_t id, const char *name, uint32_t version) {
    if (!strcmp(name, "wl_compositor"))
        compositor = wl_registry_bind(registry, id, &wl_compositor_interface, 1);
    else if (!strcmp(name, "wl_shm"))
        shm = wl_registry_bind(registry, id, &wl_shm_interface, 1);
    else if (!strcmp(name, "xdg_wm_base"))
        shell = wl_registry_bind(registry, id, &xdg_wm_base_interface, 5);
    else if (!strcmp(name, "zxdg_decoration_manager_v1"))
        decorations = wl_registry_bind(registry, id, &zxdg_decoration_manager_v1_interface, 1);
}

static void configure(void *data, struct xdg_surface *surface, uint32_t serial) {
    xdg_surface_ack_configure(surface, serial);
    *(int *)data = 1;
}

int main(int argc, char **argv) {
    struct wl_display *display = wl_display_connect(NULL);
    if (!display || argc != 3)
        return 1;
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &(struct wl_registry_listener){.global = global}, NULL);
    if (wl_display_roundtrip(display) < 0 || !compositor || !shm || !shell || !decorations)
        return 1;

    struct wl_surface *surface = wl_compositor_create_surface(compositor);
    struct xdg_surface *xdg = xdg_wm_base_get_xdg_surface(shell, surface);
    int configured = 0;
    xdg_surface_add_listener(xdg, &(struct xdg_surface_listener){.configure = configure}, &configured);
    struct xdg_toplevel *top = xdg_surface_get_toplevel(xdg);
    xdg_toplevel_set_title(top, argv[1]);
    struct zxdg_toplevel_decoration_v1 *deco = zxdg_decoration_manager_v1_get_toplevel_decoration(decorations, top);
    zxdg_toplevel_decoration_v1_set_mode(deco, !strcmp(argv[2], "client") ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE
                                                                         : ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    wl_surface_commit(surface);
    // The driver waits for ack_configure in WAYLAND_DEBUG, then loads the
    // plugin and releases us. Drain any capability configure before mapping.
    while (!configured)
        if (wl_display_dispatch(display) < 0)
            return 1;
    if (getchar() == EOF || wl_display_roundtrip(display) < 0)
        return 1;

    // Asymmetric opaque red margins make sampling the wrong origin
    // visible even when the configure and xdg geometry are both correct.
    enum { X = 32, Y = 24, W = 844, H = 600, BYTES = W * H * 4 };
    const int length = 2 * BYTES;
    int fd = memfd_create("frame", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, length) < 0)
        return 1;
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, length);
    uint32_t *pixels = mmap(NULL, length, PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (pixels == MAP_FAILED)
        return 1;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            pixels[y * W + x] = x >= X && x < X + 800 && y >= Y && y < Y + 560 ? 0x00ff00 : 0xff0000;
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, W, H, W * 4, WL_SHM_FORMAT_XRGB8888);
    xdg_surface_set_window_geometry(xdg, X, Y, 800, 560);
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage(surface, 0, 0, W, H);
    wl_surface_commit(surface);
    // No second commit until the driver has checked map and the first draw.
    if (wl_display_roundtrip(display) < 0 || wl_display_roundtrip(display) < 0 || getchar() == EOF)
        return 1;
    // Drain full map damage, then change only a square whose surface
    // coordinates are beyond the layout width and height.
    wl_surface_damage(surface, 0, 0, W, H);
    wl_surface_commit(surface);
    if (wl_display_roundtrip(display) < 0)
        return 1;
    uint32_t *next = pixels + W * H;
    memcpy(next, pixels, BYTES);
    for (int y = Y + 540; y < Y + 550; y++)
        for (int x = X + 780; x < X + 790; x++)
            next[y * W + x] = 0x0000ff;
    buffer = wl_shm_pool_create_buffer(pool, BYTES, W, H, W * 4, WL_SHM_FORMAT_XRGB8888);
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage(surface, X + 780, Y + 540, 10, 10);
    wl_surface_commit(surface);
    while (wl_display_dispatch(display) >= 0) {}
    return 0;
}
