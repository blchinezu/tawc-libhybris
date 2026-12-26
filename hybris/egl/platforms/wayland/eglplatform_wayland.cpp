/****************************************************************************************
 **
 ** Copyright (C) 2013-2022 Jolla Ltd.
 ** All rights reserved.
 **
 ** This file is part of Wayland enablement for libhybris
 **
 ** You may use this file under the terms of the GNU Lesser General
 ** Public License version 2.1 as published by the Free Software Foundation
 ** and appearing in the file license.lgpl included in the packaging
 ** of this file.
 **
 ** This library is free software; you can redistribute it and/or
 ** modify it under the terms of the GNU Lesser General Public
 ** License version 2.1 as published by the Free Software Foundation
 ** and appearing in the file license.lgpl included in the packaging
 ** of this file.
 **
 ** This library is distributed in the hope that it will be useful,
 ** but WITHOUT ANY WARRANTY; without even the implied warranty of
 ** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 ** Lesser General Public License for more details.
 **
 ****************************************************************************************/

#include <android-config.h>
#include <ws.h>
#include <malloc.h>
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <assert.h>
#include <stdlib.h>
extern "C" {
#include <eglplatformcommon.h>
};
#include <eglhybris.h>

#include <EGL/eglext.h>

extern "C" {
#include <wayland-client.h>
#include <wayland-egl.h>
#include <wayland-egl-backend.h>
}

#include <hybris/gralloc/gralloc.h>
#include "wayland_window.h"
#include "logging.h"
#include "wayland-android-client-protocol.h"

// Wayland 1.23+ only (Ubuntu 24.04 has 1.22). Weak, so the plugin still
// loads with an older libwayland-client and the symbol is then NULL.
extern "C" struct wl_display *wl_proxy_get_display(struct wl_proxy *proxy) __attribute__((weak));

extern "C" void *hybris_android_egl_dlsym(const char *symbol);

struct WaylandDisplay {
	_EGLDisplay base;

	// this is protected via mutex in egl.c
	int init_count;
	wl_display *wl_dpy;
	wl_event_queue *queue;
	wl_registry *registry;
	android_wlegl *wlegl;
	wl_display *wl_dpy_wrapper;
	bool owns_connection;
};

extern "C" void waylandws_init_module(struct ws_egl_interface *egl_iface)
{
	hybris_gralloc_initialize(0);
	eglplatformcommon_init(egl_iface);
}

static void registry_handle_global(void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t version)
{
	WaylandDisplay *dpy = (WaylandDisplay *)data;

	if (strcmp(interface, "android_wlegl") == 0) {
		dpy->wlegl = static_cast<struct android_wlegl *>(wl_registry_bind(registry, name, &android_wlegl_interface, std::min(3u, version)));
	}
}

static const wl_registry_listener registry_listener = {
    registry_handle_global
};

static void callback_done(void *data, wl_callback *cb, uint32_t d)
{
    WaylandDisplay *dpy = (WaylandDisplay *)data;

    wl_callback_destroy(cb);
    if (!dpy->wlegl) {
        fprintf(stderr, "Fatal: the server doesn't advertise the android_wlegl global!");
        abort();
    }
}

static const wl_callback_listener callback_listener = {
    callback_done
};

extern "C" _EGLDisplay *waylandws_GetDisplay(EGLNativeDisplayType display)
{
	WaylandDisplay *wdpy = new WaylandDisplay;
	wdpy->wlegl = NULL;
	wdpy->registry = NULL;
	wdpy->queue = NULL;
	wdpy->wl_dpy_wrapper = NULL;
	wdpy->init_count = 0;
	wdpy->owns_connection = false;
	wdpy->wl_dpy = (wl_display *) display;
	if (!wdpy->wl_dpy) {
		wdpy->wl_dpy = wl_display_connect(NULL);
		if (!wdpy->wl_dpy) {
			fprintf(stderr, "Fatal: failed to connect to the server!");
			abort();
		}
		wdpy->owns_connection = true;
	}

	return &wdpy->base;
}

extern "C" void waylandws_releaseDisplay(_EGLDisplay *dpy)
{
	WaylandDisplay *wdpy = (WaylandDisplay *)dpy;
	if (wdpy->owns_connection)
		wl_display_disconnect(wdpy->wl_dpy);
	delete wdpy;
}

extern "C" void waylandws_eglInitialized(_EGLDisplay *dpy)
{
	WaylandDisplay *wdpy = (WaylandDisplay *)dpy;

	if (wdpy->init_count == 0) {
		wdpy->queue = wl_display_create_queue(wdpy->wl_dpy);
		wdpy->wl_dpy_wrapper = (struct wl_display *) wl_proxy_create_wrapper(wdpy->wl_dpy);
		wl_proxy_set_queue((struct wl_proxy *) wdpy->wl_dpy_wrapper, wdpy->queue);
		wdpy->registry = wl_display_get_registry(wdpy->wl_dpy_wrapper);
		wl_registry_add_listener(wdpy->registry, &registry_listener, wdpy);

		wl_callback *cb = wl_display_sync(wdpy->wl_dpy_wrapper);
		wl_callback_add_listener(cb, &callback_listener, wdpy);
	}

	wdpy->init_count++;
}

extern "C" void waylandws_Terminate(_EGLDisplay *dpy)
{
	WaylandDisplay *wdpy = (WaylandDisplay *)dpy;
	if (wdpy->init_count > 0) {
		wdpy->init_count--;
		if (wdpy->init_count == 0) {
			int ret = 0;
			// We still have the sync callback on flight, wait for it to arrive
			while (ret >= 0 && !wdpy->wlegl) {
				ret = wl_display_dispatch_queue(wdpy->wl_dpy, wdpy->queue);
			}
			assert(ret >= 0);
			android_wlegl_destroy(wdpy->wlegl);
			wl_registry_destroy(wdpy->registry);
			wl_proxy_wrapper_destroy(wdpy->wl_dpy_wrapper);
			wl_event_queue_destroy(wdpy->queue);
			wdpy->wlegl = NULL;
			wdpy->registry = NULL;
			wdpy->wl_dpy_wrapper = NULL;
			wdpy->queue = NULL;
		}
	}
}

// A wl_surface from a connection other than the EGLDisplay's own one. All
// eglGetDisplay calls share one Android display, so a process with several
// wl_displays (e.g. Qt plus GDK from the gtk3 platform theme) still has only
// the first one's queue and android_wlegl here. Such windows bind their own
// android_wlegl on the surface's connection and drop it with the window.
class ForeignWaylandNativeWindow : public WaylandNativeWindow {
public:
	ForeignWaylandNativeWindow(struct wl_egl_window *win, struct wl_display *display, android_wlegl *wlegl)
		: WaylandNativeWindow(win, display, wlegl), m_owned_wlegl(wlegl) {}
	~ForeignWaylandNativeWindow() { android_wlegl_destroy(m_owned_wlegl); }

private:
	android_wlegl *m_owned_wlegl;
};

static void foreign_registry_handle_global(void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t version)
{
	android_wlegl **wlegl = (android_wlegl **)data;

	if (strcmp(interface, "android_wlegl") == 0 && !*wlegl) {
		*wlegl = static_cast<struct android_wlegl *>(wl_registry_bind(registry, name, &android_wlegl_interface, std::min(3u, version)));
	}
}

static void foreign_registry_handle_global_remove(void *, wl_registry *, uint32_t)
{
}

static const wl_registry_listener foreign_registry_listener = {
	foreign_registry_handle_global,
	foreign_registry_handle_global_remove,
};

static android_wlegl *bind_wlegl(wl_display *dpy)
{
	android_wlegl *wlegl = NULL;
	wl_event_queue *queue = wl_display_create_queue(dpy);
	wl_display *wrapper = (wl_display *) wl_proxy_create_wrapper(dpy);
	wl_proxy_set_queue((wl_proxy *) wrapper, queue);
	wl_registry *registry = wl_display_get_registry(wrapper);
	wl_registry_add_listener(registry, &foreign_registry_listener, &wlegl);
	wl_display_roundtrip_queue(dpy, queue);
	wl_registry_destroy(registry);
	wl_proxy_wrapper_destroy(wrapper);
	// android_wlegl has no events; move it off the queue before freeing it.
	if (wlegl)
		wl_proxy_set_queue((wl_proxy *) wlegl, NULL);
	wl_event_queue_destroy(queue);
	return wlegl;
}

extern "C" EGLNativeWindowType waylandws_CreateWindow(EGLNativeWindowType win, _EGLDisplay *display)
{
	struct wl_egl_window *wl_window = (struct wl_egl_window*) win;
	struct wl_display *wl_display = (struct wl_display*) display;

	if (wl_window == 0 || wl_display == 0) {
		HYBRIS_ERROR("Running with EGL_PLATFORM=wayland without setup wayland environment is not possible");
		HYBRIS_ERROR("If you want to run a standlone EGL client do it like this:");
		HYBRIS_ERROR(" $ export EGL_PLATFORM=null");
		HYBRIS_ERROR(" $ test_glevs2");
		abort();
	}

	WaylandDisplay *wdpy = (WaylandDisplay *)display;

	// A dispatch returns the number of events it handled and the globals
	// can arrive over several reads: only an error ends the wait.
	int ret = 0;
	while (ret >= 0 && !wdpy->wlegl) {
		ret = wl_display_dispatch_queue(wdpy->wl_dpy, wdpy->queue);
	}
	assert(ret >= 0);

	WaylandNativeWindow *window;
	// No wl_proxy_get_display (Wayland before 1.23): one connection only.
	struct wl_display *surface_dpy = wl_proxy_get_display
		? wl_proxy_get_display((struct wl_proxy *) wl_window->surface)
		: wdpy->wl_dpy;
	if (surface_dpy == wdpy->wl_dpy) {
		window = new WaylandNativeWindow(wl_window, wdpy->wl_dpy, wdpy->wlegl);
	} else {
		struct android_wlegl *wlegl = bind_wlegl(surface_dpy);
		if (!wlegl) {
			fprintf(stderr, "Fatal: the server doesn't advertise the android_wlegl global on a secondary connection!");
			abort();
		}
		window = new ForeignWaylandNativeWindow(wl_window, surface_dpy, wlegl);
	}
	window->common.incRef(&window->common);
	return (EGLNativeWindowType) static_cast<struct ANativeWindow *>(window);
}

extern "C" void waylandws_DestroyWindow(EGLNativeWindowType win)
{
	WaylandNativeWindow *window = static_cast<WaylandNativeWindow *>((struct ANativeWindow *)win);
	window->common.decRef(&window->common);
}

extern "C" wl_buffer *waylandws_createWlBuffer(EGLDisplay dpy, EGLImageKHR image)
{
	egl_image *img = reinterpret_cast<egl_image *>(image);
	if (!img) {
	    // The spec says we should send a EGL_BAD_PARAMETER error here, but we don't have the
	    // means, as of now.
	    return NULL;
	}
	if (img->target == EGL_WAYLAND_BUFFER_WL) {
		WaylandDisplay *wdpy = (WaylandDisplay *)img->ws_dpy;
		ANativeWindowBuffer *buf = (ANativeWindowBuffer *)img->ws_buffer;
		WaylandNativeWindowBuffer wnb(buf);
		// The buffer will be managed by the app, so pass NULL as the queue so that
		// it will be assigned to the default queue
		wnb.wlbuffer_from_native_handle(wdpy->wlegl, wdpy->wl_dpy, NULL);
		return wnb.wlbuffer;
	}
	// EGL_BAD_MATCH
	return NULL;
}

extern "C" __eglMustCastToProperFunctionPointerType waylandws_eglGetProcAddress(const char *procname)
{
	if (strcmp(procname, "eglCreateWaylandBufferFromImageWL") == 0)
    {
        return (__eglMustCastToProperFunctionPointerType) waylandws_createWlBuffer;
    }
	return eglplatformcommon_eglGetProcAddress(procname);
}

extern "C" void waylandws_passthroughImageKHR(EGLContext *ctx, EGLenum *target, EGLClientBuffer *buffer, const EGLint **attrib_list)
{
	eglplatformcommon_passthroughImageKHR(ctx, target, buffer, attrib_list);
}

/*
 * A program that knows how old the picture in its next buffer is redraws only
 * what changed since. EGL_EXT_buffer_age tells it; GTK 3 and 4 look for no
 * other name. Mali has the query from EGL_KHR_partial_update instead, where
 * the old picture is only there for programs that also call
 * eglSetDamageRegionKHR(): all others find garbage around what they draw.
 *
 * For those the driver has to keep the picture (EGL_BUFFER_PRESERVED, its age
 * is 1 then). The first question gets 0, draw everything. A program that sets
 * a damage region for that picture, as Firefox does, is left alone for good.
 */
static bool forgets_pictures(EGLDisplay dpy)
{
	static const char *(*query_string)(EGLDisplay, EGLint) = NULL;
	static int forgets = -1;
	if (forgets < 0) {
		if (!query_string)
			query_string = (const char *(*)(EGLDisplay, EGLint)) hybris_android_egl_dlsym("eglQueryString");
		const char *ext = query_string ? query_string(dpy, EGL_EXTENSIONS) : NULL;
		if (!ext)
			return false;
		forgets = strstr(ext, "EGL_KHR_partial_update") && !strstr(ext, "EGL_EXT_buffer_age");
	}
	return forgets;
}

static EGLBoolean (*_eglQuerySurface)(EGLDisplay, EGLSurface, EGLint, EGLint *) = NULL;
static EGLBoolean (*_eglSurfaceAttrib)(EGLDisplay, EGLSurface, EGLint, EGLint) = NULL;
static EGLBoolean (*_eglSwapBuffers)(EGLDisplay, EGLSurface) = NULL;
static EGLint (*_eglGetError)(void) = NULL;

static bool load_driver_functions()
{
	if (!_eglGetError) {
		_eglQuerySurface = (EGLBoolean (*)(EGLDisplay, EGLSurface, EGLint, EGLint *)) hybris_android_egl_dlsym("eglQuerySurface");
		_eglSurfaceAttrib = (EGLBoolean (*)(EGLDisplay, EGLSurface, EGLint, EGLint)) hybris_android_egl_dlsym("eglSurfaceAttrib");
		_eglSwapBuffers = (EGLBoolean (*)(EGLDisplay, EGLSurface)) hybris_android_egl_dlsym("eglSwapBuffers");
		_eglGetError = (EGLint (*)(void)) hybris_android_egl_dlsym("eglGetError");
	}
	return _eglQuerySurface && _eglSurfaceAttrib && _eglSwapBuffers && _eglGetError;
}

static bool keeps_picture(EGLDisplay dpy, EGLSurface surface)
{
	EGLint behavior = EGL_BUFFER_DESTROYED;
	return _eglQuerySurface(dpy, surface, EGL_SWAP_BEHAVIOR, &behavior) && behavior == EGL_BUFFER_PRESERVED;
}

/* EGL_FALSE leaves the question to the driver. */
extern "C" EGLBoolean waylandws_queryBufferAge(EGLDisplay dpy, EGLSurface surface, EGLNativeWindowType win, EGLint *age)
{
	WaylandNativeWindow *window = static_cast<WaylandNativeWindow *>((struct ANativeWindow *)win);
	EGLint value = 0;

	if (window->age_mode == WaylandNativeWindow::AGE_REGION || !forgets_pictures(dpy) || !load_driver_functions())
		return EGL_FALSE;
	/* Asked in any case: eglSetDamageRegionKHR() fails otherwise. It fails
	 * for a surface that isn't current, and so does the driver's answer. */
	if (!_eglQuerySurface(dpy, surface, EGL_BUFFER_AGE_KHR, &value)) {
		_eglGetError();
		return EGL_FALSE;
	}
	*age = 0;
	if (window->age_mode == WaylandNativeWindow::AGE_NEW) {
		window->age_mode = WaylandNativeWindow::AGE_KEEP;
		return EGL_TRUE;
	}
	if (!keeps_picture(dpy, surface)) {
		/* From the next picture on. If this surface can't, it stays 0. */
		if (!_eglSurfaceAttrib(dpy, surface, EGL_SWAP_BEHAVIOR, EGL_BUFFER_PRESERVED))
			_eglGetError();
		return EGL_TRUE;
	}
	/* Adreno takes the next buffer only now, in the new size if the window
	 * was resized, and still says 1: nothing of the old picture is in it. */
	*age = window->resizedSincePicture() ? 0 : value;
	/* To keep the picture the driver takes the next buffer as soon as it
	 * hands over the last one. A resize since then is too late for it, and
	 * the new picture would be cut or too small: have it handed back unseen,
	 * nothing is drawn into it yet. */
	if (window->beginDrop()) {
		_eglSwapBuffers(dpy, surface);
		window->endDrop();
		*age = 0;
	}
	if (window->age_mode == WaylandNativeWindow::AGE_KEEP_LAST) {
		_eglSurfaceAttrib(dpy, surface, EGL_SWAP_BEHAVIOR, EGL_BUFFER_DESTROYED);
		_eglQuerySurface(dpy, surface, EGL_BUFFER_AGE_KHR, &value);
		window->age_mode = WaylandNativeWindow::AGE_REGION;
		*age = 0;
	}
	return EGL_TRUE;
}

/* EGL_FALSE leaves the call to the driver. */
extern "C" EGLBoolean waylandws_setDamageRegion(EGLDisplay dpy, EGLSurface surface, EGLNativeWindowType win)
{
	WaylandNativeWindow *window = static_cast<WaylandNativeWindow *>((struct ANativeWindow *)win);

	if (window->age_mode == WaylandNativeWindow::AGE_REGION)
		return EGL_FALSE;
	if (!load_driver_functions() || !keeps_picture(dpy, surface)) {
		window->age_mode = WaylandNativeWindow::AGE_REGION;
		return EGL_FALSE;
	}
	/* An error on such a surface, and not needed: all of the old picture is
	 * there. The next picture goes the program's way. */
	window->age_mode = WaylandNativeWindow::AGE_KEEP_LAST;
	return EGL_TRUE;
}

extern "C" const char *waylandws_eglQueryString(EGLDisplay dpy, EGLint name, const char *(*real_eglQueryString)(EGLDisplay dpy, EGLint name))
{
	const char *ret = eglplatformcommon_eglQueryString(dpy, name, real_eglQueryString);
	if (ret && name == EGL_EXTENSIONS)
	{
		static char eglextensionsbuf[2048];
		snprintf(eglextensionsbuf, 2046, "%s %s%s", ret,
			"EGL_EXT_swap_buffers_with_damage EGL_WL_create_wayland_buffer_from_image",
			forgets_pictures(dpy) ? " EGL_EXT_buffer_age" : ""
		);
		ret = eglextensionsbuf;
	}
	return ret;
}

extern "C" void waylandws_prepareSwap(EGLDisplay dpy, EGLNativeWindowType win, EGLint *damage_rects, EGLint damage_n_rects)
{
	WaylandNativeWindow *window = static_cast<WaylandNativeWindow *>((struct ANativeWindow *)win);
	window->prepareSwap(damage_rects, damage_n_rects);
}

extern "C" void waylandws_finishSwap(EGLDisplay dpy, EGLNativeWindowType win)
{
	WaylandNativeWindow *window = static_cast<WaylandNativeWindow *>((struct ANativeWindow *)win);
	window->finishSwap();
}

extern "C" void waylandws_setSwapInterval(EGLDisplay dpy, EGLNativeWindowType win, EGLint interval)
{
	WaylandNativeWindow *window = static_cast<WaylandNativeWindow *>((struct ANativeWindow *)win);
	window->setSwapInterval(interval);
}

struct ws_module ws_module_info = {
	waylandws_init_module,
	waylandws_GetDisplay,
	waylandws_Terminate,
	waylandws_CreateWindow,
	waylandws_DestroyWindow,
	waylandws_eglGetProcAddress,
	waylandws_passthroughImageKHR,
	waylandws_eglQueryString,
	waylandws_prepareSwap,
	waylandws_finishSwap,
	waylandws_setSwapInterval,
	waylandws_releaseDisplay,
	waylandws_eglInitialized,
	NULL, /* eglGetConfigAttrib (X11-only override; falls through) */
	waylandws_queryBufferAge,
	waylandws_setDamageRegion,
};







