/*
 * EGLImages under the name of DMABUFs, for Firefox's WebGL. See dmabuf.c.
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

#ifndef HYBRIS_EGL_DMABUF_H
#define HYBRIS_EGL_DMABUF_H

#include <EGL/egl.h>
#include <EGL/eglext.h>

struct hybris_dmabuf;

/* The display's extension string, with ours if this program asks for them. */
const char *hybris_dmabuf_extensions(const char *extensions);
/* Our functions, NULL for any other name and any other program. */
__eglMustCastToProperFunctionPointerType hybris_dmabuf_get_proc(const char *name);

/* The picture behind the file descriptor in the attributes; NULL if it isn't
 * one of ours. hybris_dmabuf_image() is the driver's EGLImage for it. */
struct hybris_dmabuf *hybris_dmabuf_import(EGLDisplay dpy, const EGLint *attrib_list);
EGLImageKHR hybris_dmabuf_image(struct hybris_dmabuf *buf);
/* The program destroyed an EGLImage of it. */
void hybris_dmabuf_release(struct hybris_dmabuf *buf, int imported);

void hybris_dmabuf_before_swap(EGLDisplay dpy);
void hybris_dmabuf_before_terminate(void);

#endif
