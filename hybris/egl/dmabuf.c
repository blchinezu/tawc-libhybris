/*
 * EGLImages under the name of DMABUFs, for Firefox's WebGL.
 *
 * On Linux Firefox keeps a WebGL picture on the GPU only as a DMABUF: the
 * WebGL context exports a texture (EGL_MESA_image_dma_buf_export) and the
 * compositor, another context and thread of the same process, imports the file
 * descriptor (EGL_EXT_image_dma_buf_import). Android's EGL has neither, and
 * Firefox then reads every picture back into memory and uploads it again.
 *
 * Inside one process none of that needs a real DMABUF. An EGLImage of the
 * texture does, as in Firefox for Android. So the file descriptor we give out
 * is only a ticket for that EGLImage: one end of a pipe, known again by its
 * inode however often it is duplicated. We keep the other end, and it hangs up
 * when the program has closed every copy.
 *
 * A DMABUF also brings its own order: Linux drivers wait for whoever still
 * draws into it or reads it. Firefox relies on that in both directions, and
 * Android's drivers don't do it, so the fences are here too.
 *
 * Only for a program that has Firefox's engine loaded and MOZ_DRM_DEVICE set,
 * without which Firefox doesn't try DMABUFs at all. No other program sees any
 * of this.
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

#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define EGL_EGLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl31.h>

#include "dmabuf.h"
#include "ws.h"

#define EXTENSIONS "EGL_EXT_image_dma_buf_import EGL_EXT_image_dma_buf_import_modifiers EGL_MESA_image_dma_buf_export"

/* From drm_fourcc.h. The order of the colours is only a name here, nobody can
 * map the ticket; this is the one Firefox asks libgbm for. */
#define FOURCC_ARGB8888 0x34325241
#define MODIFIER_INVALID 0x00ffffffffffffffULL

/* The longest wait for a fence on the CPU. After that a picture may show parts
 * of the next one, which is better than a browser that hangs. */
#define WAIT_NS 100000000

struct fence {
	int refs;
	EGLDisplay dpy;
	EGLSyncKHR sync;
};

struct hybris_dmabuf {
	struct hybris_dmabuf *next;
	/* The ticket. */
	dev_t dev;
	ino_t ino;
	int pipe;
	/* EGLImages the program has of it, and how many of them are imports. */
	int images;
	int imports;
	EGLDisplay dpy;
	EGLImageKHR image;
	/* The context that draws into it, and its last fence. */
	EGLContext writer;
	struct fence *written;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct hybris_dmabuf *buffers = NULL;
/* The last frame that may have read them, and the one before. */
static struct fence *frames[2] = { NULL, NULL };

extern void __eglHybrisSetError(EGLint error);

#define DRIVER(ret, name, ...) \
	static ret (*name)(__VA_ARGS__) = NULL; \
	if (!name) \
		name = hybris_egl_interface.android_egl_dlsym(#name)

static int is_wanted(void)
{
	static int wanted = 0;

	if (!wanted) {
		const char *device = getenv("MOZ_DRM_DEVICE");
		void *xul = device && *device ? dlopen("libxul.so", RTLD_LAZY | RTLD_NOLOAD) : NULL;
		if (xul) {
			dlclose(xul);
			wanted = 1;
		}
	}
	return wanted;
}

const char *hybris_dmabuf_extensions(const char *extensions)
{
	static const char *const needed[] = {
		"EGL_KHR_gl_texture_2D_image", "EGL_KHR_fence_sync", "EGL_KHR_wait_sync",
	};
	static char all[4096];

	if (!extensions || !is_wanted())
		return extensions;
	for (size_t i = 0; i < sizeof(needed) / sizeof(needed[0]); i++) {
		if (!strstr(extensions, needed[i]))
			return extensions;
	}
	if (strlen(extensions) + sizeof(" " EXTENSIONS) > sizeof(all))
		return extensions;
	/* The same bytes each time: the program may keep the string. */
	snprintf(all, sizeof(all), "%s " EXTENSIONS, extensions);
	return all;
}

/* ---- fences ---- */

/* Everything this thread's context was told so far. Whoever waits needs it to
 * be flushed. */
static struct fence *fence_create(EGLDisplay dpy)
{
	DRIVER(EGLSyncKHR, eglCreateSyncKHR, EGLDisplay, EGLenum, const EGLint *);
	EGLSyncKHR sync = eglCreateSyncKHR(dpy, EGL_SYNC_FENCE_KHR, NULL);
	struct fence *fence;

	if (sync == EGL_NO_SYNC_KHR)
		return NULL;
	fence = malloc(sizeof(*fence));
	fence->refs = 1;
	fence->dpy = dpy;
	fence->sync = sync;
	return fence;
}

/* With the lock held, as fence_unref(). */
static struct fence *fence_ref(struct fence *fence)
{
	if (fence)
		fence->refs++;
	return fence;
}

static void fence_unref(struct fence *fence)
{
	DRIVER(EGLBoolean, eglDestroySyncKHR, EGLDisplay, EGLSyncKHR);

	if (fence && --fence->refs == 0) {
		eglDestroySyncKHR(fence->dpy, fence->sync);
		free(fence);
	}
}

/* Waits without the lock and gives the reference back. */
static void fence_wait(struct fence *fence, int on_gpu)
{
	DRIVER(EGLint, eglWaitSyncKHR, EGLDisplay, EGLSyncKHR, EGLint);
	DRIVER(EGLint, eglClientWaitSyncKHR, EGLDisplay, EGLSyncKHR, EGLint, EGLTimeKHR);

	if (!fence)
		return;
	if (!on_gpu || eglWaitSyncKHR(fence->dpy, fence->sync, 0) != EGL_TRUE)
		eglClientWaitSyncKHR(fence->dpy, fence->sync, 0, WAIT_NS);
	pthread_mutex_lock(&lock);
	fence_unref(fence);
	pthread_mutex_unlock(&lock);
}

/* ---- buffers ---- */

static int is_ticket_closed(const struct hybris_dmabuf *buf)
{
	struct pollfd fd = { .fd = buf->pipe };

	return poll(&fd, 1, 0) == 1 && (fd.revents & POLLHUP);
}

/* Frees what nobody can ask for any more. A ticket can outlive the picture's
 * own EGLImage: Firefox may show a last picture of a canvas that is gone. With
 * the lock held. */
static void sweep(int all)
{
	DRIVER(EGLBoolean, eglDestroyImageKHR, EGLDisplay, EGLImageKHR);
	struct hybris_dmabuf **link = &buffers, *buf;

	while ((buf = *link)) {
		if (buf->images || !(all || is_ticket_closed(buf))) {
			link = &buf->next;
			continue;
		}
		*link = buf->next;
		eglDestroyImageKHR(buf->dpy, buf->image);
		fence_unref(buf->written);
		close(buf->pipe);
		free(buf);
	}
}

struct hybris_dmabuf *hybris_dmabuf_import(EGLDisplay dpy, const EGLint *attrib_list)
{
	DRIVER(EGLContext, eglGetCurrentContext, void);
	struct hybris_dmabuf *buf;
	struct fence *written = NULL;
	struct stat st;
	int fd = -1;

	if (!__atomic_load_n(&buffers, __ATOMIC_RELAXED))
		return NULL;
	for (; attrib_list && attrib_list[0] != EGL_NONE; attrib_list += 2) {
		if (attrib_list[0] == EGL_DMA_BUF_PLANE0_FD_EXT)
			fd = attrib_list[1];
	}
	if (fd < 0 || fstat(fd, &st) != 0)
		return NULL;

	pthread_mutex_lock(&lock);
	for (buf = buffers; buf; buf = buf->next) {
		if (buf->dpy == dpy && buf->ino == st.st_ino && buf->dev == st.st_dev)
			break;
	}
	if (buf) {
		buf->images++;
		buf->imports++;
		if (buf->writer != eglGetCurrentContext())
			written = fence_ref(buf->written);
	}
	pthread_mutex_unlock(&lock);

	/* Firefox imports a picture for each frame it is new in, before it draws. */
	fence_wait(written, 1);
	return buf;
}

EGLImageKHR hybris_dmabuf_image(struct hybris_dmabuf *buf)
{
	return buf->image;
}

void hybris_dmabuf_release(struct hybris_dmabuf *buf, int imported)
{
	pthread_mutex_lock(&lock);
	buf->images--;
	if (imported)
		buf->imports--;
	sweep(0);
	pthread_mutex_unlock(&lock);
}

/* Called by the context that reads: the swap flushes the fence. */
void hybris_dmabuf_before_swap(EGLDisplay dpy)
{
	struct hybris_dmabuf *buf;
	struct fence *frame;

	if (!__atomic_load_n(&buffers, __ATOMIC_RELAXED))
		return;
	pthread_mutex_lock(&lock);
	sweep(0);
	for (buf = buffers; buf && !buf->imports; buf = buf->next)
		;
	pthread_mutex_unlock(&lock);
	if (!buf || !(frame = fence_create(dpy)))
		return;

	pthread_mutex_lock(&lock);
	fence_unref(frames[1]);
	frames[1] = frames[0];
	frames[0] = frame;
	pthread_mutex_unlock(&lock);
}

/* The driver frees everything of its own with the display. */
void hybris_dmabuf_before_terminate(void)
{
	if (!__atomic_load_n(&buffers, __ATOMIC_RELAXED) && !frames[0])
		return;
	pthread_mutex_lock(&lock);
	sweep(1);
	fence_unref(frames[0]);
	fence_unref(frames[1]);
	frames[0] = frames[1] = NULL;
	pthread_mutex_unlock(&lock);
}

/* ---- what the program calls ---- */

/* Width of the texture behind an EGLImage, 0 if it isn't one with 8 bits for
 * each of RGBA. The context it belongs to is current. */
static GLint texture_width(const struct egl_image *img)
{
	void (*getIntegerv)(GLenum, GLint *) = (void *) eglGetProcAddress("glGetIntegerv");
	void (*bindTexture)(GLenum, GLuint) = (void *) eglGetProcAddress("glBindTexture");
	void (*getLevel)(GLenum, GLint, GLenum, GLint *) = (void *) eglGetProcAddress("glGetTexLevelParameteriv");
	GLenum (*getError)(void) = (void *) eglGetProcAddress("glGetError");
	GLint old = 0, width = 0, red = 0, alpha = 0;

	if (!img || img->target != EGL_GL_TEXTURE_2D_KHR || !getIntegerv || !bindTexture || !getLevel)
		return 0;
	getIntegerv(GL_TEXTURE_BINDING_2D, &old);
	bindTexture(GL_TEXTURE_2D, (GLuint) (uintptr_t) img->ws_buffer);
	getLevel(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
	getLevel(GL_TEXTURE_2D, 0, GL_TEXTURE_RED_SIZE, &red);
	getLevel(GL_TEXTURE_2D, 0, GL_TEXTURE_ALPHA_SIZE, &alpha);
	bindTexture(GL_TEXTURE_2D, (GLuint) old);
	/* Not for the page to find. */
	if (!width && getError)
		getError();
	return red == 8 && alpha == 8 ? width : 0;
}

static EGLBoolean my_eglExportDMABUFImageQueryMESA(EGLDisplay dpy, EGLImageKHR image,
		int *fourcc, int *num_planes, EGLuint64KHR *modifiers)
{
	(void) dpy;
	if (!texture_width(image)) {
		__eglHybrisSetError(EGL_BAD_MATCH);
		return EGL_FALSE;
	}
	if (fourcc)
		*fourcc = FOURCC_ARGB8888;
	if (num_planes)
		*num_planes = 1;
	if (modifiers)
		*modifiers = MODIFIER_INVALID;
	return EGL_TRUE;
}

/* Once for each EGLImage: a second ticket would need our end of the first. */
static EGLBoolean my_eglExportDMABUFImageMESA(EGLDisplay dpy, EGLImageKHR image,
		int *fds, EGLint *strides, EGLint *offsets)
{
	DRIVER(EGLContext, eglGetCurrentContext, void);
	struct egl_image *img = image;
	GLint width = texture_width(img);
	struct hybris_dmabuf *buf;
	struct stat st;
	int ends[2];

	if (!width || !fds || img->dmabuf) {
		__eglHybrisSetError(EGL_BAD_MATCH);
		return EGL_FALSE;
	}
	if (pipe2(ends, O_CLOEXEC) != 0) {
		__eglHybrisSetError(EGL_BAD_ALLOC);
		return EGL_FALSE;
	}
	buf = calloc(1, sizeof(*buf));
	if (!buf || fstat(ends[1], &st) != 0) {
		free(buf);
		close(ends[0]);
		close(ends[1]);
		__eglHybrisSetError(EGL_BAD_ALLOC);
		return EGL_FALSE;
	}
	buf->dev = st.st_dev;
	buf->ino = st.st_ino;
	buf->pipe = ends[0];
	buf->images = 1;
	buf->dpy = dpy;
	buf->image = img->egl_image;
	buf->writer = eglGetCurrentContext();
	img->dmabuf = buf;

	pthread_mutex_lock(&lock);
	sweep(0);
	buf->next = buffers;
	__atomic_store_n(&buffers, buf, __ATOMIC_RELAXED);
	pthread_mutex_unlock(&lock);

	fds[0] = ends[1];
	if (strides)
		strides[0] = width * 4;
	if (offsets)
		offsets[0] = 0;
	return EGL_TRUE;
}

/*
 * Firefox makes a native fence without attributes when it has drawn a picture,
 * and one from that fence's descriptor when it gets the buffer back to draw the
 * next one: the two moments where a DMABUF would have done the waiting.
 */
static EGLSyncKHR my_eglCreateSyncKHR(EGLDisplay dpy, EGLenum type, const EGLint *attrib_list)
{
	DRIVER(EGLSyncKHR, eglCreateSyncKHR, EGLDisplay, EGLenum, const EGLint *);
	DRIVER(EGLContext, eglGetCurrentContext, void);
	void (*flush)(void) = (void *) eglGetProcAddress("glFlush");
	struct fence *fence = NULL;
	struct hybris_dmabuf *buf;
	EGLSyncKHR sync;
	EGLContext ctx;

	if (type != EGL_SYNC_NATIVE_FENCE_ANDROID || !__atomic_load_n(&buffers, __ATOMIC_RELAXED))
		return eglCreateSyncKHR(dpy, type, attrib_list);

	if (attrib_list && attrib_list[0] != EGL_NONE) {
		/* The last frame doesn't read it any more, or Firefox wouldn't have
		 * it back; the one before can still be on the GPU. (Only a window that
		 * just stopped drawing gives back what its last frame showed. That
		 * frame is long done by then.) */
		pthread_mutex_lock(&lock);
		fence = fence_ref(frames[1]);
		pthread_mutex_unlock(&lock);
		fence_wait(fence, 0);
		fence = NULL;
	} else {
		fence = fence_create(dpy);
	}

	sync = eglCreateSyncKHR(dpy, type, attrib_list);
	/* Firefox asks for the descriptor first and flushes later. Drivers may have
	 * none before the flush, and Firefox would then wait, without a limit, for
	 * a fence that nobody has sent to the GPU. */
	if (flush)
		flush();

	if (fence) {
		/* We can't tell which of its buffers the context has drawn into. A
		 * fence that is newer than needed is only a little later. */
		ctx = eglGetCurrentContext();
		pthread_mutex_lock(&lock);
		for (buf = buffers; buf; buf = buf->next) {
			if (buf->writer == ctx) {
				fence_unref(buf->written);
				buf->written = fence_ref(fence);
			}
		}
		fence_unref(fence);
		pthread_mutex_unlock(&lock);
	}
	return sync;
}

static EGLBoolean my_eglQueryDmaBufFormatsEXT(EGLDisplay dpy, EGLint max_formats,
		EGLint *formats, EGLint *num_formats)
{
	(void) dpy;
	if (max_formats > 0 && formats)
		formats[0] = FOURCC_ARGB8888;
	if (num_formats)
		*num_formats = 1;
	return EGL_TRUE;
}

static EGLBoolean my_eglQueryDmaBufModifiersEXT(EGLDisplay dpy, EGLint format, EGLint max_modifiers,
		EGLuint64KHR *modifiers, EGLBoolean *external_only, EGLint *num_modifiers)
{
	(void) dpy; (void) format; (void) max_modifiers; (void) modifiers; (void) external_only;
	if (num_modifiers)
		*num_modifiers = 0;
	return EGL_TRUE;
}

__eglMustCastToProperFunctionPointerType hybris_dmabuf_get_proc(const char *name)
{
#define OURS(function) { #function, (__eglMustCastToProperFunctionPointerType) my_ ## function }
	static const struct {
		const char *name;
		__eglMustCastToProperFunctionPointerType func;
	} ours[] = {
		OURS(eglExportDMABUFImageQueryMESA),
		OURS(eglExportDMABUFImageMESA),
		OURS(eglQueryDmaBufFormatsEXT),
		OURS(eglQueryDmaBufModifiersEXT),
		OURS(eglCreateSyncKHR),
	};
#undef OURS

	for (size_t i = 0; i < sizeof(ours) / sizeof(ours[0]); i++) {
		if (strcmp(name, ours[i].name) == 0)
			return is_wanted() ? ours[i].func : NULL;
	}
	return NULL;
}
