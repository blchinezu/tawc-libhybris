/*
 * Copyright (c) 2012 Carsten Munk <carsten.munk@gmail.com>
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 */

#include "config.h"

#include <android-config.h>

/* EGL function pointers */
#define EGL_EGLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <dlfcn.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <malloc.h>
#include "ws.h"
#include "helper.h"
#include "dmabuf.h"
#include <assert.h>


#include <hybris/common/binding.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <system/window.h>
#include "logging.h"

static void *egl_handle = NULL;
static void *glesv2_handle = NULL;
static void *_hybris_libgles1 = NULL;
static void *_hybris_libgles2 = NULL;
static int _egl_context_client_version = 1;

static EGLint      (*_eglGetError)(void) = NULL;

static EGLDisplay  (*_eglGetDisplay)(EGLNativeDisplayType display_id) = NULL;
static EGLBoolean  (*_eglInitialize)(EGLDisplay dpy, EGLint *major, EGLint *minor) = NULL;
static EGLBoolean  (*_eglTerminate)(EGLDisplay dpy) = NULL;

static const char *  (*_eglQueryString)(EGLDisplay dpy, EGLint name) = NULL;

static EGLSurface  (*_eglCreateWindowSurface)(EGLDisplay dpy, EGLConfig config,
		EGLNativeWindowType win,
		const EGLint *attrib_list) = NULL;
static EGLBoolean  (*_eglDestroySurface)(EGLDisplay dpy, EGLSurface surface) = NULL;

static EGLBoolean  (*_eglSwapInterval)(EGLDisplay dpy, EGLint interval) = NULL;


static EGLContext  (*_eglCreateContext)(EGLDisplay dpy, EGLConfig config,
		EGLContext share_context,
		const EGLint *attrib_list) = NULL;

static EGLSurface  (*_eglGetCurrentSurface)(EGLint readdraw) = NULL;

static EGLBoolean  (*_eglSwapBuffers)(EGLDisplay dpy, EGLSurface surface) = NULL;


static EGLImageKHR (*_eglCreateImageKHR)(EGLDisplay dpy, EGLContext ctx, EGLenum target, EGLClientBuffer buffer, const EGLint *attrib_list) = NULL;
static EGLBoolean (*_eglDestroyImageKHR) (EGLDisplay dpy, EGLImageKHR image) = NULL;
static EGLImage (*_eglCreateImage)(EGLDisplay dpy, EGLContext ctx, EGLenum target, EGLClientBuffer buffer, const EGLAttrib *attrib_list) = NULL;
static EGLBoolean (*_eglDestroyImage)(EGLDisplay dpy, EGLImage image) = NULL;

static void (*_glEGLImageTargetTexture2DOES) (GLenum target, GLeglImageOES image) = NULL;
static void (*_glEGLImageTargetRenderbufferStorageOES) (GLenum target, GLeglImageOES image) = NULL;

static __eglMustCastToProperFunctionPointerType (*_eglGetProcAddress)(const char *procname) = NULL;

static void _init_androidegl()
{
	egl_handle = (void *) android_dlopen(getenv("LIBEGL") ? getenv("LIBEGL") : "libEGL.so", RTLD_LAZY);
	glesv2_handle = (void *) android_dlopen(getenv("LIBGLESV2") ? getenv("LIBGLESV2") : "libGLESv2.so", RTLD_LAZY);
}

static inline void hybris_egl_initialize()
{
	_init_androidegl();
}

static inline void hybris_glesv2_initialize()
{
	_init_androidegl();
}

static void * _android_egl_dlsym(const char *symbol)
{
	if (egl_handle == NULL)
		_init_androidegl();

	return android_dlsym(egl_handle, symbol);
}

struct ws_egl_interface hybris_egl_interface = {
	_android_egl_dlsym,
	egl_helper_has_mapping,
	egl_helper_get_mapping,
};

static __thread EGLint __eglHybrisError = EGL_SUCCESS;

void __eglHybrisSetError(EGLint error)
{
	__eglHybrisError = error;
}

EGLint eglGetError(void)
{
	/*
	 * EGL requires that eglGetError() reports only the "most recent" error
	 * and clear the error afterward. Because we don't hook every function,
	 * both us and Android can have a separated error and we won't know what
	 * is the most recent. But whatever error we report, we have to clear both
	 * error. So we report our error over Android's because it's easier this
	 * way.
	 */
	HYBRIS_DLSYSM(egl, &_eglGetError, "eglGetError");

	EGLint androidError = _eglGetError();

	if (__eglHybrisError != EGL_SUCCESS) {
		EGLint ourError = __eglHybrisError;
		__eglHybrisError = EGL_SUCCESS;
		return ourError;
	}

	return androidError;
}

#define _EGL_MAX_DISPLAYS 100

struct _EGLDisplay *_displayMappings[_EGL_MAX_DISPLAYS];

void _addMapping(struct _EGLDisplay *display_id)
{
	int i;
	for (i = 0; i < _EGL_MAX_DISPLAYS; i++)
	{
		if (_displayMappings[i] == NULL)
		{
			_displayMappings[i] = display_id;
			return;
		}
	}
}

static void _replaceMapping(struct _EGLDisplay *old, struct _EGLDisplay *display_id)
{
	int i;
	for (i = 0; i < _EGL_MAX_DISPLAYS; i++)
	{
		if (_displayMappings[i] == old)
			_displayMappings[i] = display_id;
	}
}

struct _EGLDisplay *hybris_egl_display_get_mapping(EGLDisplay display)
{
	int i;
	for (i = 0; i < _EGL_MAX_DISPLAYS; i++)
	{
		if (_displayMappings[i])
		{
			if (_displayMappings[i]->dpy == display)
			{
				return _displayMappings[i];
			}

		}
	}
	return EGL_NO_DISPLAY;
}

void hybris_egl_display_release_mappings(void)
{
	int i;
	for (i = 0; i < _EGL_MAX_DISPLAYS; i++)
	{
		if (_displayMappings[i])
		{
			ws_releaseDisplay(_displayMappings[i]);
			_displayMappings[i] = NULL;
		}
	}
}

static const char * _defaultEglPlatform()
{
	char *egl_platform;

	// Mesa uses EGL_PLATFORM for its own purposes.
	// Add HYBRIS_EGLPLATFORM to avoid the conflicts
	egl_platform = getenv("HYBRIS_EGLPLATFORM");

	if (egl_platform == NULL)
		egl_platform = getenv("EGL_PLATFORM");

	// The env variables may be defined yet empty
	if (egl_platform == NULL || strcmp(egl_platform, "") == 0)
		egl_platform = DEFAULT_EGL_PLATFORM;

	return egl_platform;
}

/* The loaded ws is the X11 one (a process only ever loads one). */
static int _ws_is_x11 = 0;
/* The X11 connection behind the mapped display, and whether the client
 * called eglTerminate() on it since. */
static void *_x11_display = NULL;
static int _x11_terminated = 0;

/* From libhybris-common: the calling thread's bionic thread pointer. */
extern void *_hybris_hook___get_tls_hooks(void);

/* Mali's libGLES_meow.so reads this much past the thread pointer. */
#define DRIVER_TLS_SCAN 0xc00
#define DRIVER_LOAD_STACK (1024 * 1024)
#define DRIVER_LOAD_TAIL (64 * 1024)

static int _tls_tail_is_readable(void)
{
	const char *tp = _hybris_hook___get_tls_hooks();
	int fds[2];
	if (pipe(fds) != 0)
		return 1;
	/* An unreadable part is a short write or EFAULT, not a SIGSEGV. */
	ssize_t n = write(fds[1], tp, DRIVER_TLS_SCAN);
	close(fds[0]);
	close(fds[1]);
	return n == DRIVER_TLS_SCAN;
}

static void *_load_driver_thread(void *result)
{
	*(EGLDisplay *) result = (*_eglGetDisplay)(EGL_DEFAULT_DISPLAY);
	return NULL;
}

/*
 * The first eglGetDisplay() loads the GPU driver. A constructor of the Mali
 * one looks for a bionic pthread key's slot by reading 3 KB up from the
 * thread pointer. bionic keeps its keys there; glibc keeps them elsewhere,
 * so the driver finds nothing and falls back to pthread_getspecific(). But
 * a glibc thread's TLS ends at the top of its stack mapping, so the read
 * hits the next stack's guard page (VLC loads EGL from its decoder thread).
 * Load it from a thread that has zeroed memory there. The mapping stays:
 * the driver may remember addresses in it.
 */
static EGLDisplay _getAndroidDisplay(void)
{
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	static int loaded = 0;
	EGLDisplay display = EGL_NO_DISPLAY;

	pthread_mutex_lock(&lock);
	if (!loaded && !_tls_tail_is_readable()) {
		pthread_attr_t attr;
		pthread_t thread;
		void *mem = mmap(NULL, DRIVER_LOAD_STACK + DRIVER_LOAD_TAIL,
				 PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (mem != MAP_FAILED && pthread_attr_init(&attr) == 0) {
			if (pthread_attr_setstack(&attr, mem, DRIVER_LOAD_STACK) == 0 &&
			    pthread_create(&thread, &attr, _load_driver_thread, &display) == 0)
				pthread_join(thread, NULL);
			pthread_attr_destroy(&attr);
		}
	}
	if (display == EGL_NO_DISPLAY)
		display = (*_eglGetDisplay)(EGL_DEFAULT_DISPLAY);
	loaded = 1;
	pthread_mutex_unlock(&lock);
	return display;
}

#ifndef WANT_GLVND
static
#endif
EGLDisplay __eglHybrisGetPlatformDisplayCommon(EGLenum platform,
        void *display_id, const EGLAttrib *attrib_list)
{
	// We have nothing to do with attrib_list at the moment. Silence the unused
	// variable warning.
	(void) attrib_list;

	HYBRIS_DLSYSM(egl, &_eglGetDisplay, "eglGetDisplay");

	if (!_eglGetDisplay) {
		__eglHybrisSetError(EGL_NOT_INITIALIZED);
		return EGL_NO_DISPLAY;
	}

	const char * hybris_ws;
	switch (platform) {
		case EGL_NONE:
			hybris_ws = _defaultEglPlatform();
			break;

		case EGL_PLATFORM_ANDROID_KHR:
			// "null" ws passthrough everything, which essentially means
			// the Android platform. Not to be confused with NULL (0) value.
			hybris_ws = "null";
			break;

#ifdef WANT_WAYLAND
		case EGL_PLATFORM_WAYLAND_KHR:
			hybris_ws = "wayland";
			break;
#endif

#ifdef WANT_X11
		case EGL_PLATFORM_X11_KHR:
			hybris_ws = "x11";
			break;
#endif

		default:
			__eglHybrisSetError(EGL_BAD_PARAMETER);
			return EGL_NO_DISPLAY;
	}

	if (ws_init(hybris_ws) == EGL_FALSE) { // Other ws already loaded.
		__eglHybrisSetError(EGL_BAD_PARAMETER);
		return EGL_NO_DISPLAY;
	}

	_ws_is_x11 = strcmp(hybris_ws, "x11") == 0;

	EGLDisplay real_display = _getAndroidDisplay();
	if (real_display == EGL_NO_DISPLAY)
	{
		return EGL_NO_DISPLAY;
	}

	struct _EGLDisplay *dpy = hybris_egl_display_get_mapping(real_display);
	/* There is one Android display for every X11 connection, and a client may
	 * close one and come back with another (VLC does, trying OpenGL before
	 * GLES). The same address can be a new connection too. */
	int reconnect = dpy && _ws_is_x11 && display_id &&
			(_x11_terminated || display_id != _x11_display);
	if (!dpy || reconnect) {
		struct _EGLDisplay *old = dpy;
		dpy = ws_GetDisplay(display_id);
		if (!dpy) {
			return EGL_NO_DISPLAY;
		}
		dpy->dpy = real_display;
		if (old) {
			_replaceMapping(old, dpy);
			/* Not terminated: windows on the other connection may use it. */
			if (_x11_terminated)
				ws_releaseDisplay(old);
		} else {
			_addMapping(dpy);
		}
		_x11_display = display_id;
		_x11_terminated = 0;
	}

	return real_display;
}

EGLDisplay eglGetDisplay(EGLNativeDisplayType display_id)
{
	return __eglHybrisGetPlatformDisplayCommon(EGL_NONE, display_id, NULL);
}

EGLDisplay eglGetPlatformDisplay(EGLenum platform,
        void *display_id, const EGLAttrib *attrib_list)
{
	if (platform == EGL_NONE) {
		__eglHybrisSetError(EGL_BAD_PARAMETER);
		return EGL_NO_DISPLAY;
	}

	return __eglHybrisGetPlatformDisplayCommon(platform, display_id, attrib_list);
}

EGLBoolean eglInitialize(EGLDisplay dpy, EGLint *major, EGLint *minor)
{
	HYBRIS_DLSYSM(egl, &_eglInitialize, "eglInitialize");
	EGLBoolean ret = _eglInitialize(dpy, major, minor);
	if (ret) {
		struct _EGLDisplay *display = hybris_egl_display_get_mapping(dpy);
		ws_eglInitialized(display);
	}
	return ret;
}

EGLBoolean eglTerminate(EGLDisplay dpy)
{
	HYBRIS_DLSYSM(egl, &_eglTerminate, "eglTerminate");

	struct _EGLDisplay *display = hybris_egl_display_get_mapping(dpy);
	ws_Terminate(display);
	_x11_terminated = 1;
	hybris_dmabuf_before_terminate();
	return (*_eglTerminate)(dpy);
}

const char * eglQueryString(EGLDisplay dpy, EGLint name)
{
	HYBRIS_DLSYSM(egl, &_eglQueryString, "eglQueryString");

#ifdef WANT_WAYLAND
	if (dpy == EGL_NO_DISPLAY && name == EGL_EXTENSIONS) {
		static char eglextensionsbuf[2048];
		char buf[sizeof(eglextensionsbuf)] =
			"EGL_EXT_client_extensions EGL_EXT_platform_wayland EGL_KHR_platform_wayland"
#ifdef WANT_X11
			" EGL_EXT_platform_x11 EGL_KHR_platform_x11"
#endif
			;
		const char *ext = _eglQueryString(dpy, name);
		size_t len, used = strlen(buf);
		/* Android's loader can hand out ANGLE's displays and says so.
		 * This is not ANGLE, and Firefox takes the name for it: it then
		 * asks for contexts with ANGLE's attributes, and the driver
		 * refuses those. */
		for (; ext && *(ext += strspn(ext, " ")); ext += len) {
			len = strcspn(ext, " ");
			if (!strncmp(ext, "EGL_ANGLE_", 10) || used + len + 2 > sizeof(buf))
				continue;
			buf[used++] = ' ';
			memcpy(buf + used, ext, len);
			used += len;
		}
		memset(buf + used, 0, sizeof(buf) - used);
		/* The same bytes each time, another thread may be reading. */
		memcpy(eglextensionsbuf, buf, sizeof(buf));
		return eglextensionsbuf;
	}
#endif

	const char *ret = ws_eglQueryString(dpy, name, _eglQueryString);
	return name == EGL_EXTENSIONS ? hybris_dmabuf_extensions(ret) : ret;
}

HYBRIS_IMPLEMENT_FUNCTION4(egl, EGLBoolean, eglGetConfigs, EGLDisplay, EGLConfig *, EGLint, EGLint *);
/* Is this a Qt program? Asked again until it is: Qt can be loaded late. */
static int _program_uses_qt(void)
{
	static const char *const names[] = { "libQt6Gui.so.6", "libQt5Gui.so.5" };
	static int found = 0;

	for (size_t i = 0; !found && i < sizeof(names) / sizeof(names[0]); i++) {
		void *lib = dlopen(names[i], RTLD_LAZY | RTLD_NOLOAD);
		if (lib) {
			dlclose(lib);
			found = 1;
		}
	}
	return found;
}

/*
 * Distros build Qt for desktop GL, so it asks for configs that can do
 * EGL_OPENGL_BIT. Android has none, and Qt then draws nothing at all. It
 * works with an ES config: it reads from the config which GL it got.
 * Only for Qt. Another program may ask this to find out whether there is
 * desktop GL, and needs the real answer to choose ES by itself.
 */
EGLBoolean eglChooseConfig(EGLDisplay dpy, const EGLint *attrib_list,
		EGLConfig *configs, EGLint config_size, EGLint *num_config)
{
	static EGLBoolean (*f)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *) FP_ATTRIB = NULL;
	HYBRIS_DLSYSM(egl, &f, "eglChooseConfig");

	EGLint attribs[128];
	size_t n = 0;
	int desktop = 0;

	while (attrib_list && attrib_list[n] != EGL_NONE && n + 2 < sizeof(attribs) / sizeof(attribs[0])) {
		attribs[n] = attrib_list[n];
		attribs[n + 1] = attrib_list[n + 1];
		if ((attribs[n] == EGL_RENDERABLE_TYPE || attribs[n] == EGL_CONFORMANT)
				&& attribs[n + 1] != EGL_DONT_CARE && (attribs[n + 1] & EGL_OPENGL_BIT)) {
			attribs[n + 1] = (attribs[n + 1] & ~EGL_OPENGL_BIT) | EGL_OPENGL_ES2_BIT;
			desktop = 1;
		}
		n += 2;
	}
	if (!desktop || attrib_list[n] != EGL_NONE || !_program_uses_qt())
		return f(dpy, attrib_list, configs, config_size, num_config);

	attribs[n] = EGL_NONE;
	return f(dpy, attribs, configs, config_size, num_config);
}

EGLBoolean eglGetConfigAttrib(EGLDisplay dpy, EGLConfig config, EGLint attribute, EGLint *value)
{
	/* Let the active platform plugin override the attribute first.
	 * This is how the X11 plugin substitutes a real X visual ID for
	 * EGL_NATIVE_VISUAL_ID — Android EGL otherwise hands back a HAL
	 * pixel-format constant that no X visual matches, breaking
	 * standard EGL-X11 toolchains (es2gears_x11, glmark2, …). */
	struct _EGLDisplay *display = hybris_egl_display_get_mapping(dpy);
	if (display && ws_eglGetConfigAttrib(display, config, attribute, value))
		return EGL_TRUE;

	static EGLBoolean (*f)(EGLDisplay, EGLConfig, EGLint, EGLint *) FP_ATTRIB = NULL;
	HYBRIS_DLSYSM(egl, &f, "eglGetConfigAttrib");
	return f(dpy, config, attribute, value);
}

EGLSurface eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config,
		EGLNativeWindowType win,
		const EGLint *attrib_list)
{
	HYBRIS_DLSYSM(egl, &_eglCreateWindowSurface, "eglCreateWindowSurface");

	HYBRIS_TRACE_BEGIN("hybris-egl", "eglCreateWindowSurface", "");
	struct _EGLDisplay *display = hybris_egl_display_get_mapping(dpy);
	win = ws_CreateWindow(win, display);

	assert(((struct ANativeWindow *) win)->common.magic == ANDROID_NATIVE_WINDOW_MAGIC);

	HYBRIS_TRACE_BEGIN("native-egl", "eglCreateWindowSurface", "");
	EGLSurface result = (*_eglCreateWindowSurface)(dpy, config, win, attrib_list);

	HYBRIS_TRACE_END("native-egl", "eglCreateWindowSurface", "");

	if (result != EGL_NO_SURFACE)
		egl_helper_push_mapping(result, win);
	else
		ws_DestroyWindow(win);

	HYBRIS_TRACE_END("hybris-egl", "eglCreateWindowSurface", "");
	return result;
}
/*
 * The platform variants take a pointer to the X11 window id, where
 * eglCreateWindowSurface() takes the id itself. For the other platforms both
 * take the same pointer. Ids are 32 bits wide, and some clients point to a
 * uint32_t (VLC), so don't read a whole Window.
 */
static EGLNativeWindowType _platformWindow(void *native_window)
{
	if (_ws_is_x11 && native_window)
		return (EGLNativeWindowType) (uintptr_t) *(const uint32_t *) native_window;
	return (EGLNativeWindowType) (uintptr_t) native_window;
}

EGLSurface eglCreatePlatformWindowSurface(EGLDisplay dpy, EGLConfig config,
		void *native_window, const EGLAttrib *attrib_list)
{
	return eglCreateWindowSurface(dpy, config, _platformWindow(native_window), (const EGLint *) attrib_list);
}

EGLSurface eglCreatePlatformPixmapSurface(EGLDisplay dpy, EGLConfig config,
		void *native_pixmap, const EGLAttrib *attrib_list)
{
	/* Same shape as eglCreatePlatformWindowSurface() above, and the same
	 * target eglCreatePlatformPixmapSurfaceEXT is already aliased to.
	 * Android EGL has no native pixmap type, so this is expected to fail
	 * with EGL_BAD_MATCH when actually called — but it still has to exist,
	 * because clients link it unconditionally and a missing symbol is a
	 * hard load failure rather than a recoverable EGL error. */
	return eglCreatePixmapSurface(dpy, config, (uintptr_t) native_pixmap, (const EGLint *) attrib_list);
}

static EGLSurface _my_eglCreatePlatformWindowSurfaceEXT(EGLDisplay dpy, EGLConfig config,
		void *native_window, const EGLint *attrib_list)
{
	return eglCreateWindowSurface(dpy, config, _platformWindow(native_window), attrib_list);
}

HYBRIS_IMPLEMENT_FUNCTION3(egl, EGLSurface, eglCreatePbufferSurface, EGLDisplay, EGLConfig, const EGLint *);
HYBRIS_IMPLEMENT_FUNCTION4(egl, EGLSurface, eglCreatePixmapSurface, EGLDisplay, EGLConfig, EGLNativePixmapType, const EGLint *);

EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface surface)
{
	HYBRIS_DLSYSM(egl, &_eglDestroySurface, "eglDestroySurface");
	EGLBoolean result = (*_eglDestroySurface)(dpy, surface);

	/**
         * If the surface was created via eglCreateWindowSurface, we must
         * notify the ws about surface destruction for clean-up.
	 **/
	if (egl_helper_has_mapping(surface)) {
	    ws_DestroyWindow(egl_helper_pop_mapping(surface));
	}

	return result;
}

EGLBoolean eglQuerySurface(EGLDisplay dpy, EGLSurface surface, EGLint attribute, EGLint *value)
{
	static EGLBoolean (*f)(EGLDisplay, EGLSurface, EGLint, EGLint *) FP_ATTRIB = NULL;

	if (attribute == EGL_BUFFER_AGE_EXT && value && egl_helper_has_mapping(surface) &&
	    ws_queryBufferAge(dpy, surface, egl_helper_get_mapping(surface), value))
		return EGL_TRUE;

	HYBRIS_DLSYSM(egl, &f, "eglQuerySurface");
	return f(dpy, surface, attribute, value);
}

static EGLBoolean _my_eglSetDamageRegionKHR(EGLDisplay dpy, EGLSurface surface, EGLint *rects, EGLint n_rects)
{
	static EGLBoolean (*f)(EGLDisplay, EGLSurface, EGLint *, EGLint) FP_ATTRIB = NULL;

	if (egl_helper_has_mapping(surface) &&
	    ws_setDamageRegion(dpy, surface, egl_helper_get_mapping(surface)))
		return EGL_TRUE;

	if (!f) {
		HYBRIS_DLSYSM(egl, &_eglGetProcAddress, "eglGetProcAddress");
		f = (void *) (*_eglGetProcAddress)("eglSetDamageRegionKHR");
	}
	return f ? f(dpy, surface, rects, n_rects) : EGL_FALSE;
}

HYBRIS_IMPLEMENT_FUNCTION1(egl, EGLBoolean, eglBindAPI, EGLenum);
HYBRIS_IMPLEMENT_FUNCTION0(egl, EGLenum, eglQueryAPI);
HYBRIS_IMPLEMENT_FUNCTION0(egl, EGLBoolean, eglWaitClient);
HYBRIS_IMPLEMENT_FUNCTION0(egl, EGLBoolean, eglReleaseThread);
HYBRIS_IMPLEMENT_FUNCTION5(egl, EGLSurface, eglCreatePbufferFromClientBuffer, EGLDisplay, EGLenum, EGLClientBuffer, EGLConfig, const EGLint *);
HYBRIS_IMPLEMENT_FUNCTION4(egl, EGLBoolean, eglSurfaceAttrib, EGLDisplay, EGLSurface, EGLint, EGLint);
HYBRIS_IMPLEMENT_FUNCTION3(egl, EGLBoolean, eglBindTexImage, EGLDisplay, EGLSurface, EGLint);
HYBRIS_IMPLEMENT_FUNCTION3(egl, EGLBoolean, eglReleaseTexImage, EGLDisplay, EGLSurface, EGLint);

EGLBoolean eglSwapInterval(EGLDisplay dpy, EGLint interval)
{
	EGLBoolean ret;
	EGLSurface surface;
	HYBRIS_TRACE_BEGIN("hybris-egl", "eglSwapInterval", "=%d", interval);

	/* Some egl implementations don't pass through the setSwapInterval
	 * call.  Since we may support various swap intervals internally, we'll
	 * call it anyway and then give the wrapped egl implementation a chance
	 * to chage it. */
	HYBRIS_DLSYSM(egl, &_eglGetCurrentSurface, "eglGetCurrentSurface");
	surface = (*_eglGetCurrentSurface)(EGL_DRAW);
	if (egl_helper_has_mapping(surface))
	    ws_setSwapInterval(dpy, egl_helper_get_mapping(surface), interval);

	HYBRIS_TRACE_BEGIN("native-egl", "eglSwapInterval", "=%d", interval);
	HYBRIS_DLSYSM(egl, &_eglSwapInterval, "eglSwapInterval");
	ret = (*_eglSwapInterval)(dpy, interval);
	HYBRIS_TRACE_END("native-egl", "eglSwapInterval", "");
	HYBRIS_TRACE_END("hybris-egl", "eglSwapInterval", "");
	return ret;
}

EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig config,
		EGLContext share_context,
		const EGLint *attrib_list)
{
	HYBRIS_DLSYSM(egl, &_eglCreateContext, "eglCreateContext");

	const EGLint *p = attrib_list;
	while (p != NULL && *p != EGL_NONE) {
		if (*p == EGL_CONTEXT_CLIENT_VERSION) {
			_egl_context_client_version = p[1];
		}
		p += 2;
	}

	return (*_eglCreateContext)(dpy, config, share_context, attrib_list);
}

HYBRIS_IMPLEMENT_FUNCTION2(egl, EGLBoolean, eglDestroyContext, EGLDisplay, EGLContext);

EGLBoolean eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx)
{
	static EGLBoolean (*f)(EGLDisplay, EGLSurface, EGLSurface, EGLContext) FP_ATTRIB = NULL;
	HYBRIS_DLSYSM(egl, &f, "eglMakeCurrent");

	/* This thread is going to draw: it gets bionic TLS of its own. */
	_hybris_hook___get_tls_hooks();

	return f(dpy, draw, read, ctx);
}

HYBRIS_IMPLEMENT_FUNCTION0(egl, EGLContext, eglGetCurrentContext);
HYBRIS_IMPLEMENT_FUNCTION1(egl, EGLSurface, eglGetCurrentSurface, EGLint);
HYBRIS_IMPLEMENT_FUNCTION0(egl, EGLDisplay, eglGetCurrentDisplay);
HYBRIS_IMPLEMENT_FUNCTION4(egl, EGLBoolean, eglQueryContext, EGLDisplay, EGLContext, EGLint, EGLint *);
HYBRIS_IMPLEMENT_FUNCTION0(egl, EGLBoolean, eglWaitGL);
HYBRIS_IMPLEMENT_FUNCTION1(egl, EGLBoolean, eglWaitNative, EGLint);

EGLBoolean _my_eglSwapBuffersWithDamageEXT(EGLDisplay dpy, EGLSurface surface, EGLint *rects, EGLint n_rects)
{
	EGLNativeWindowType win;
	EGLBoolean ret;
	HYBRIS_TRACE_BEGIN("hybris-egl", "eglSwapBuffersWithDamageEXT", "");
	HYBRIS_DLSYSM(egl, &_eglSwapBuffers, "eglSwapBuffers");

	hybris_dmabuf_before_swap(dpy);
	if (egl_helper_has_mapping(surface)) {
		win = egl_helper_get_mapping(surface);
		ws_prepareSwap(dpy, win, rects, n_rects);
		ret = (*_eglSwapBuffers)(dpy, surface);
		ws_finishSwap(dpy, win);
	} else {
		ret = (*_eglSwapBuffers)(dpy, surface);
	}
	HYBRIS_TRACE_END("hybris-egl", "eglSwapBuffersWithDamageEXT", "");
	return ret;
}

EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface)
{
	EGLBoolean ret;
	HYBRIS_TRACE_BEGIN("hybris-egl", "eglSwapBuffers", "");
	ret = _my_eglSwapBuffersWithDamageEXT(dpy, surface, NULL, 0);
	HYBRIS_TRACE_END("hybris-egl", "eglSwapBuffers", "");
	return ret;
}

HYBRIS_IMPLEMENT_FUNCTION3(egl, EGLBoolean, eglCopyBuffers, EGLDisplay, EGLSurface, EGLNativePixmapType);


static EGLImageKHR _my_eglCreateImageKHR(EGLDisplay dpy, EGLContext ctx, EGLenum target, EGLClientBuffer buffer, const EGLint *attrib_list)
{
	HYBRIS_DLSYSM(egl, &_eglCreateImageKHR, "eglCreateImageKHR");
	struct _EGLDisplay *display = hybris_egl_display_get_mapping(dpy);
	EGLContext newctx = ctx;
	EGLenum newtarget = target;
	EGLClientBuffer newbuffer = buffer;
	const EGLint *newattrib_list = attrib_list;

	ws_passthroughImageKHR(&newctx, &newtarget, &newbuffer, &newattrib_list);

	struct hybris_dmabuf *dmabuf = NULL;
	if (target == EGL_LINUX_DMA_BUF_EXT)
		dmabuf = hybris_dmabuf_import(dpy, attrib_list);

	EGLImageKHR eik = dmabuf ? hybris_dmabuf_image(dmabuf)
			: (*_eglCreateImageKHR)(dpy, newctx, newtarget, newbuffer, newattrib_list);

	if (eik == EGL_NO_IMAGE_KHR) {
		return EGL_NO_IMAGE_KHR;
	}

	struct egl_image *image;
	image = malloc(sizeof *image);
	image->egl_image = eik;
	image->target = target;
	image->ws_dpy = display;
	image->ws_buffer = newbuffer;
	image->dmabuf = dmabuf;

	return (EGLImageKHR)image;
}

static void _my_glEGLImageTargetTexture2DOES(GLenum target, GLeglImageOES image)
{
	HYBRIS_DLSYSM(glesv2, &_glEGLImageTargetTexture2DOES, "glEGLImageTargetTexture2DOES");
	struct egl_image *img = image;
	(*_glEGLImageTargetTexture2DOES)(target, img ? img->egl_image : NULL);
}

static void _my_glEGLImageTargetRenderbufferStorageOES(GLenum target, GLeglImageOES image)
{
	HYBRIS_DLSYSM(glesv2, &_glEGLImageTargetRenderbufferStorageOES, "glEGLImageTargetRenderbufferStorageOES");
	struct egl_image *img = image;
	(*_glEGLImageTargetRenderbufferStorageOES)(target, img ? img->egl_image : NULL);
}

/* The driver's image of a DMABUF goes with its last user. */
static EGLBoolean _destroyDmabufImage(struct egl_image *img)
{
	if (!img || !img->dmabuf)
		return EGL_FALSE;
	hybris_dmabuf_release(img->dmabuf, img->target == EGL_LINUX_DMA_BUF_EXT);
	free(img);
	return EGL_TRUE;
}

EGLBoolean _my_eglDestroyImageKHR(EGLDisplay dpy, EGLImageKHR image)
{
	HYBRIS_DLSYSM(egl, &_eglDestroyImageKHR, "eglDestroyImageKHR");
	struct egl_image *img = image;
	if (_destroyDmabufImage(img))
		return EGL_TRUE;
	EGLBoolean ret = (*_eglDestroyImageKHR)(dpy, img ? img->egl_image : NULL);
	if (ret == EGL_TRUE) {
		free(img);
		return EGL_TRUE;
	}
	return ret;
}

/*
 * EGL 1.5 core entry points below. eglQueryString(EGL_VERSION) forwards
 * straight to Android EGL, which reports 1.5, so all of these have to be
 * real exported symbols: a client that links one and doesn't find it fails
 * to load outright (distros build with -z now), which is far worse than the
 * runtime EGL error it would have gotten. Only eglGetPlatformDisplay() and
 * eglCreatePlatformWindowSurface() were here before.
 */

EGLImage eglCreateImage(EGLDisplay dpy, EGLContext ctx, EGLenum target,
		EGLClientBuffer buffer, const EGLAttrib *attrib_list)
{
	HYBRIS_DLSYSM(egl, &_eglCreateImage, "eglCreateImage");
	struct _EGLDisplay *display = hybris_egl_display_get_mapping(dpy);
	EGLContext newctx = ctx;
	EGLenum newtarget = target;
	EGLClientBuffer newbuffer = buffer;

	/* ws_passthroughImageKHR() is typed for an EGLint attrib list, but it
	 * only ever *clears* that list (the EGL_WAYLAND_BUFFER_WL rewrite drops
	 * the caller's attribs) and never reads an entry. So hand it a non-NULL
	 * marker and check whether the marker survived, rather than narrowing
	 * the caller's EGLAttrib array to EGLint. */
	const EGLint attribs_untouched = EGL_NONE;
	const EGLint *ws_attribs = &attribs_untouched;

	ws_passthroughImageKHR(&newctx, &newtarget, &newbuffer, &ws_attribs);

	EGLImage ei = (*_eglCreateImage)(dpy, newctx, newtarget, newbuffer,
			ws_attribs ? attrib_list : NULL);

	if (ei == EGL_NO_IMAGE) {
		return EGL_NO_IMAGE;
	}

	/* Same wrapper the KHR path hands out, so images made either way can be
	 * consumed by _my_glEGLImageTargetTexture2DOES() and friends. */
	struct egl_image *image;
	image = malloc(sizeof *image);
	image->egl_image = ei;
	image->target = target;
	image->ws_dpy = display;
	image->ws_buffer = newbuffer;
	image->dmabuf = NULL;

	return (EGLImage)image;
}

EGLBoolean eglDestroyImage(EGLDisplay dpy, EGLImage image)
{
	HYBRIS_DLSYSM(egl, &_eglDestroyImage, "eglDestroyImage");
	struct egl_image *img = image;
	if (_destroyDmabufImage(img))
		return EGL_TRUE;
	EGLBoolean ret = (*_eglDestroyImage)(dpy, img ? img->egl_image : NULL);
	if (ret == EGL_TRUE) {
		free(img);
		return EGL_TRUE;
	}
	return ret;
}

/* Sync objects need no libhybris bookkeeping — nothing here wraps EGLSync,
 * the same way the KHR sync entry points are left to Android EGL. */
HYBRIS_IMPLEMENT_FUNCTION3(egl, EGLSync, eglCreateSync, EGLDisplay, EGLenum, const EGLAttrib *);
HYBRIS_IMPLEMENT_FUNCTION2(egl, EGLBoolean, eglDestroySync, EGLDisplay, EGLSync);
HYBRIS_IMPLEMENT_FUNCTION4(egl, EGLint, eglClientWaitSync, EGLDisplay, EGLSync, EGLint, EGLTime);
HYBRIS_IMPLEMENT_FUNCTION4(egl, EGLBoolean, eglGetSyncAttrib, EGLDisplay, EGLSync, EGLint, EGLAttrib *);
HYBRIS_IMPLEMENT_FUNCTION3(egl, EGLBoolean, eglWaitSync, EGLDisplay, EGLSync, EGLint);

struct FuncNamePair {
	const char * name;
	__eglMustCastToProperFunctionPointerType func;
};

#define OVERRIDE_SAMENAME(function) { .name = #function, .func = (__eglMustCastToProperFunctionPointerType) function }
#define OVERRIDE_MY(function) { .name = #function, .func = (__eglMustCastToProperFunctionPointerType) _my_ ## function }
#define OVERRIDE_TO(function_from, function) { .name = #function_from, .func = (__eglMustCastToProperFunctionPointerType) function }

/*
 * EGL_EXT_device_query stubs. Android EGL has no notion of EGLDeviceEXT and
 * never implements this extension, so eglGetProcAddress on Android returns
 * NULL for these. Firefox's glxtest probe (toolkit/xre/glxtest/glxtest.cpp)
 * null-checks the function pointers and bails ("libEGL missing methods for
 * GL test" -> ERROR -> Feature::HW_COMPOSITING ForceDisable'd) if either is
 * NULL, even though every consumer of the return values null-checks them.
 *
 * We expose stubs that honestly report "no device-query info available"
 * (NULL string / EGL_FALSE). We do NOT advertise EGL_EXT_device_query in
 * any extension string, so callers that respect the extension string still
 * get truthful behaviour; only callers that bypass the extension string and
 * dlsym-by-procaddr (like Firefox's probe) see the stubs.
 */
static const char * _my_eglQueryDeviceStringEXT(void *device, EGLint name)
{
	(void)device; (void)name;
	return NULL;
}

static EGLBoolean _my_eglQueryDisplayAttribEXT(EGLDisplay dpy, EGLint attribute, intptr_t *value)
{
	(void)dpy; (void)attribute; (void)value;
	return EGL_FALSE;
}

static struct FuncNamePair _eglHybrisOverrideFunctions[] = {
	OVERRIDE_MY(eglCreateImageKHR),
	OVERRIDE_MY(eglSwapBuffersWithDamageEXT),
	/* The same call. Drivers list it too, and GTK 4 and Firefox prefer
	 * it: from the driver it would go past the window's prepareSwap(). */
	OVERRIDE_TO(eglSwapBuffersWithDamageKHR, _my_eglSwapBuffersWithDamageEXT),
	OVERRIDE_MY(eglSetDamageRegionKHR),
	OVERRIDE_MY(glEGLImageTargetTexture2DOES),
	OVERRIDE_MY(glEGLImageTargetRenderbufferStorageOES),
	OVERRIDE_MY(eglDestroyImageKHR),
	OVERRIDE_SAMENAME(eglGetError),
	OVERRIDE_SAMENAME(eglGetDisplay),
	OVERRIDE_SAMENAME(eglGetPlatformDisplay),
	OVERRIDE_SAMENAME(eglChooseConfig),
	OVERRIDE_SAMENAME(eglInitialize),
	OVERRIDE_SAMENAME(eglTerminate),
	OVERRIDE_SAMENAME(eglCreateWindowSurface),
	OVERRIDE_SAMENAME(eglCreatePlatformWindowSurface),
	OVERRIDE_SAMENAME(eglCreatePlatformPixmapSurface),
	OVERRIDE_SAMENAME(eglCreateImage),
	OVERRIDE_SAMENAME(eglDestroyImage),
	OVERRIDE_SAMENAME(eglCreateSync),
	OVERRIDE_SAMENAME(eglDestroySync),
	OVERRIDE_SAMENAME(eglClientWaitSync),
	OVERRIDE_SAMENAME(eglGetSyncAttrib),
	OVERRIDE_SAMENAME(eglWaitSync),
	OVERRIDE_SAMENAME(eglDestroySurface),
	OVERRIDE_SAMENAME(eglSwapInterval),
	OVERRIDE_SAMENAME(eglCreateContext),
	OVERRIDE_SAMENAME(eglSwapBuffers),
	OVERRIDE_SAMENAME(eglGetProcAddress),
	/*
	 * EGL_EXT_platform_base, in case Android EGL or glvnd advertise its
	 * support.
	 * 
	 * For glvnd, it will advertise EGL_EXT_platform_base when one of
	 * the vendor libraries support the extension. And most of the time, we're
	 * installed together with Mesa, which support the extension, so we're
	 * forced to support it or some client (e.g. Weston nested) will not work
	 * properly (see [1]).
	 * 
	 * Nonetheless, we should wrap these functions anyway, as we have to wrap
	 * both eglGetDisplay() and eglCreateWindowSurface().
	 *
	 * Note that the signature of eglGetPlatformDisplayEXT() isn't exactly the
	 * same as eglGetPlatformDisplay(); the EXT one uses EGLint for attrib_list
	 * but non-EXT one uses EGLAttrib (introduced in EGL 1.5). However, because
	 * we don't use attrib_list (at the moment), we can simply ignore that.
	 * 
	 * eglCreatePlatformWindowSurfaceEXT() can have different schematic from
	 * non-platform version (see the function's body, and also [1]). I don't
	 * know what's up with eglCreatePlatformPixmapSurfaceEXT(); it seems to
	 * require cooperation from WS, but it seems to be implemented by only the
	 * standard Hybris wrapper.
	 *
	 * [1] https://gitlab.freedesktop.org/glvnd/libglvnd/-/issues/214
	 */
	OVERRIDE_TO(eglGetPlatformDisplayEXT, eglGetPlatformDisplay),
	OVERRIDE_MY(eglCreatePlatformWindowSurfaceEXT),
	OVERRIDE_TO(eglCreatePlatformPixmapSurfaceEXT, eglCreatePixmapSurface),
	OVERRIDE_MY(eglQueryDeviceStringEXT),
	OVERRIDE_MY(eglQueryDisplayAttribEXT),
};
static EGLBoolean _eglHybrisOverrideFunctions_sorted = EGL_FALSE;

#undef OVERRIDE_SANENAME
#undef OVERRIDE_MY
#undef OVERRIDE_TO

static int compare_sort(const void * a, const void * b)
{
	const struct FuncNamePair *f_a = a, *f_b = b;
	return strcmp(f_a->name, f_b->name);
}

static int compare_search(const void * key, const void * item)
{
	const struct FuncNamePair *f_item = item;
	return strcmp(key, f_item->name);
}

__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *procname)
{
	HYBRIS_DLSYSM(egl, &_eglGetProcAddress, "eglGetProcAddress");

	if (!_eglHybrisOverrideFunctions_sorted) {
		_eglHybrisOverrideFunctions_sorted = EGL_TRUE;
		qsort(
			_eglHybrisOverrideFunctions,
			sizeof(_eglHybrisOverrideFunctions) / sizeof(_eglHybrisOverrideFunctions[0]),
			sizeof(struct FuncNamePair),
			compare_sort
		);
	}

	struct FuncNamePair *result = bsearch(
		procname,
		_eglHybrisOverrideFunctions,
		sizeof(_eglHybrisOverrideFunctions) / sizeof(_eglHybrisOverrideFunctions[0]),
		sizeof(struct FuncNamePair),
		compare_search
	);
	if (result)
		return result->func;

	__eglMustCastToProperFunctionPointerType ret = hybris_dmabuf_get_proc(procname);
	if (ret)
		return ret;

	switch (_egl_context_client_version) {
		case 1:  // OpenGL ES 1.x API
			if (_hybris_libgles1 == NULL) {
				_hybris_libgles1 = (void *) dlopen(
					getenv("HYBRIS_LIBGLESV1") ?: "libGLESv1_CM" GL_LIB_SUFFIX ".so.1",
					RTLD_LOCAL | RTLD_LAZY);
			}
			ret = _hybris_libgles1 ? dlsym(_hybris_libgles1, procname) : NULL;
			break;
		case 2:  // OpenGL ES 2.0 API
		case 3:  // OpenGL ES 3.x API, backwards compatible with OpenGL ES 2.0 so we implement in same library
			if (_hybris_libgles2 == NULL) {
				_hybris_libgles2 = (void *) dlopen(
					getenv("HYBRIS_LIBGLESV2") ?: "libGLESv2" GL_LIB_SUFFIX ".so.2",
					RTLD_LOCAL | RTLD_LAZY);
			}
			ret = _hybris_libgles2 ? dlsym(_hybris_libgles2, procname) : NULL;
			break;
		default:
			HYBRIS_WARN("Unknown EGL context client version: %d", _egl_context_client_version);
			break;
	}

	if (ret == NULL) {
		ret = ws_eglGetProcAddress(procname);
	}

	if (ret == NULL && _eglGetProcAddress != NULL) {
		ret = (*_eglGetProcAddress)(procname);
	}

	return ret;
}

// vim:ts=4:sw=4:noexpandtab
