// WAYLAND_DEBUG prints only the byte length of xdg_toplevel.configure's
// array. Observe its contents on the disposable compositor's display.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-core.h>

static void log_message(void *data, enum wl_protocol_logger_type direction,
                        const struct wl_protocol_logger_message *msg) {
    if (direction != WL_PROTOCOL_LOGGER_EVENT || strcmp(msg->message->name, "configure") ||
        strcmp(wl_resource_get_class(msg->resource), "xdg_toplevel"))
        return;

    pid_t pid;
    wl_client_get_credentials(wl_resource_get_client(msg->resource), &pid, NULL, NULL);
    FILE *log = data;
    fprintf(log, "%d %u", pid, wl_resource_get_id(msg->resource));
    uint32_t *state;
    wl_array_for_each(state, msg->arguments[2].a)
        fprintf(log, " %u", *state);
    fputc('\n', log);
    fflush(log);
}

struct wl_display *wl_display_create(void) {
    struct wl_display *(*create)(void) = dlsym(RTLD_NEXT, "wl_display_create");
    struct wl_display *display = create();
    unsetenv("LD_PRELOAD");
    FILE *log = fopen(getenv("XCSD_CONFIGURES"), "we");
    if (display && log)
        wl_display_add_protocol_logger(display, log_message, log);
    return display;
}
