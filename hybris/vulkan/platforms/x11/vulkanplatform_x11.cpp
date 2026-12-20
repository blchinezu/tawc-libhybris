/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include "vulkanplatform_x11.h"

#include <stdlib.h>

#include "x11_window.h"
#include "tawc_dri_probe.h"
#include "logging.h"

struct tawc_vk_x11_surface {
    X11NativeWindow *window;
};

/* How long a resize by the compositor is waited for, in ms: until the first
 * one, and in all. */
struct configure_wait {
    int first_ms;
    int limit_ms;
};

/* The compositor configures a toplevel to its host's size when it maps it,
 * a few ms after the client asked for that, so the configure can land after
 * the client read the size and before it creates its swapchain. Waiting for
 * it keeps the first picture from being small.
 *
 * Only a toplevel can be resized by somebody else while its program sits in
 * this call. Not a menu (override-redirect), not a dialog, which keeps its
 * size, and not a child window: Chromium makes one for every surface and
 * resizes it itself. A wait there only holds up the program, and with it a
 * browser's whole GPU process.
 *
 * A program that listens for resizes also follows a late one, so for it the
 * wait is short. One that doesn't (Xlib clients often stop listening) would
 * keep the small size for good. */
static configure_wait configure_wait_for(xcb_connection_t *conn, xcb_window_t win,
                                         unsigned int w, unsigned int h)
{
    const configure_wait none = { 0, 0 };
    const configure_wait shortly = { 200, 750 };
    const configure_wait full = { 750, 750 };

    xcb_get_window_attributes_cookie_t attr_c = xcb_get_window_attributes(conn, win);
    xcb_query_tree_cookie_t tree_c = xcb_query_tree(conn, win);
    xcb_get_property_cookie_t transient_c =
        xcb_get_property(conn, 0, win, XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW, 0, 1);
    xcb_get_window_attributes_reply_t *attr = xcb_get_window_attributes_reply(conn, attr_c, NULL);
    xcb_query_tree_reply_t *tree = xcb_query_tree_reply(conn, tree_c, NULL);
    xcb_get_property_reply_t *transient_for = xcb_get_property_reply(conn, transient_c, NULL);

    bool known = attr && tree;
    bool menu = attr && attr->override_redirect;
    bool listens = attr && (attr->your_event_mask & XCB_EVENT_MASK_STRUCTURE_NOTIFY);
    bool dialog = transient_for && xcb_get_property_value_length(transient_for) >= 4;
    xcb_window_t root = tree ? tree->root : XCB_NONE;
    xcb_window_t parent = tree ? tree->parent : XCB_NONE;
    free(attr);
    free(tree);
    free(transient_for);
    if (!known)
        return full;
    if (menu)
        return none;

    xcb_get_window_attributes_cookie_t parent_c = xcb_get_window_attributes(conn, parent);
    xcb_get_geometry_cookie_t root_c = xcb_get_geometry(conn, root);
    xcb_get_window_attributes_reply_t *above = xcb_get_window_attributes_reply(conn, parent_c, NULL);
    xcb_get_geometry_reply_t *screen = xcb_get_geometry_reply(conn, root_c, NULL);

    /* A managed toplevel sits in a frame of the window manager, which
     * redirects what is done to its children, as on the root window. */
    bool framed = parent != root && above &&
        (above->all_event_masks & XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT);
    bool child = parent != root && above && !framed;
    bool fits = screen && w <= screen->width && h <= screen->height;
    bool fills = screen && w == screen->width && h == screen->height;
    free(above);
    free(screen);

    if (child || (dialog && fits))
        return none;
    if (!listens)
        return full;
    return framed && fills ? none : shortly;
}

VkResult tawc_vk_x11_create(xcb_connection_t *conn,
                            xcb_window_t win,
                            VkInstance instance,
                            PFN_vkCreateAndroidSurfaceKHR create_android,
                            const VkAllocationCallbacks *allocator,
                            VkSurfaceKHR *out_surface,
                            struct tawc_vk_x11_surface **out_handle)
{
    if (!conn || !create_android || !out_surface || !out_handle)
        return VK_ERROR_INITIALIZATION_FAILED;

    struct tawc_dri_info info;
    if (!tawc_dri_probe(conn, &info)) {
        HYBRIS_ERROR("vulkan-x11: TAWC-DRI extension not advertised by the "
                     "X server; needs a tawc-patched Xwayland");
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    unsigned int w = 1, h = 1;
    tawc_x11_get_geometry(conn, win, &w, &h);

    X11NativeWindow *window = new X11NativeWindow(conn, win, info.opcode,
                                                  w, h, info.server_v03 != 0,
                                                  X11_WINDOW_VULKAN);
    window->common.incRef(&window->common);

    /* TAWC_X11_CONFIG_TIMEOUT_MS sets one wait for every window; 0: none. */
    static const char *config_timeout_env = getenv("TAWC_X11_CONFIG_TIMEOUT_MS");
    configure_wait wait;
    if (config_timeout_env) {
        int ms = atoi(config_timeout_env);
        ms = ms < 0 ? 0 : ms > 2000 ? 2000 : ms;
        wait.first_ms = wait.limit_ms = ms;
    } else {
        wait = configure_wait_for(conn, win, w, h);
    }
    window->waitForConfiguredSize(w, h, wait.first_ms, wait.limit_ms);

    VkAndroidSurfaceCreateInfoKHR create;
    create.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    create.pNext = NULL;
    create.flags = 0;
    create.window = (ANativeWindow *)static_cast<BaseNativeWindow *>(window);

    VkResult result = create_android(instance, &create, allocator, out_surface);
    if (result != VK_SUCCESS) {
        HYBRIS_ERROR("vulkan-x11: vkCreateAndroidSurfaceKHR failed (%d)",
                     (int)result);
        window->common.decRef(&window->common);
        return result;
    }

    struct tawc_vk_x11_surface *surface = new tawc_vk_x11_surface;
    surface->window = window;
    *out_handle = surface;
    return VK_SUCCESS;
}

void tawc_vk_x11_destroy(struct tawc_vk_x11_surface *surface)
{
    if (!surface)
        return;
    surface->window->common.decRef(&surface->window->common);
    delete surface;
}

void tawc_vk_x11_query_size(struct tawc_vk_x11_surface *surface,
                            uint32_t *width, uint32_t *height)
{
    unsigned int w = 1, h = 1;
    if (surface && surface->window)
        surface->window->queryWindowSize(&w, &h);
    if (width)  *width  = w;
    if (height) *height = h;
}

void tawc_vk_x11_set_buffers_dimensions(struct tawc_vk_x11_surface *surface,
                                        uint32_t width, uint32_t height)
{
    if (!surface || !surface->window)
        return;
    ANativeWindow *window = static_cast<ANativeWindow *>(surface->window);
    window->perform(window, NATIVE_WINDOW_SET_BUFFERS_DIMENSIONS,
                    (int)width, (int)height);
}
