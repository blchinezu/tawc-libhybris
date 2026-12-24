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
#include <hardware/gralloc.h>
#include "wayland_window.h"
#include <wayland-egl-backend.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <unistd.h>

#include "logging.h"
#include <eglhybris.h>

#if ANDROID_VERSION_MAJOR>=4 && ANDROID_VERSION_MINOR>=2 || ANDROID_VERSION_MAJOR>=5
extern "C" {
#include <sync/sync.h>
}
#endif

static void
wl_buffer_release(void *data, struct wl_buffer *buffer)
{
    WaylandNativeWindow *win = static_cast<WaylandNativeWindow *>(data);
    win->releaseBuffer(buffer);
}

static struct wl_buffer_listener wl_buffer_listener = {
    wl_buffer_release
};

static void
wayland_frame_callback(void *data, struct wl_callback *callback, uint32_t time)
{
    WaylandNativeWindow *surface = static_cast<WaylandNativeWindow *>(data);
    surface->callbackDone(callback);
    wl_callback_destroy(callback);
}

static const struct wl_callback_listener frame_listener = {
    wayland_frame_callback
};

void WaylandNativeWindow::callbackDone(struct wl_callback *callback)
{
    if (callback == next_callback)
        next_callback = NULL;
    else
        frame();
}

int WaylandNativeWindow::dequeueBuffer(BaseNativeWindowBuffer **buffer, int *fenceFd){
    HYBRIS_TRACE_BEGIN("wayland-platform", "dequeueBuffer", "");

    WaylandNativeWindowBuffer *wnb=NULL;
    TRACE("%p", buffer);

    lock();
    readQueue(false);

    HYBRIS_TRACE_BEGIN("wayland-platform", "dequeueBuffer_wait_for_buffer", "");

    HYBRIS_TRACE_COUNTER("wayland-platform", "m_freeBufs", "%i", m_freeBufs);

    while (m_freeBufs==0) {
        HYBRIS_TRACE_COUNTER("wayland-platform", "m_freeBufs", "%i", m_freeBufs);
        readQueue(true);
    }

    std::list<WaylandNativeWindowBuffer *>::iterator it = m_bufList.begin();
    for (; it != m_bufList.end(); it++)
    {
         if ((*it)->busy)
             continue;
         if ((*it)->youngest == 1)
             continue;
         break;
    }

    if (it==m_bufList.end()) {
        HYBRIS_TRACE_BEGIN("wayland-platform", "dequeueBuffer_worst_case_scenario", "");
        HYBRIS_TRACE_END("wayland-platform", "dequeueBuffer_worst_case_scenario", "");

        it = m_bufList.begin();
        for (; it != m_bufList.end() && (*it)->busy; it++)
        {}

    }
    if (it==m_bufList.end()) {
        /* The count was wrong: the next call waits for a release. */
        m_freeBufs = 0;
        *buffer = NULL;
        *fenceFd = -1;
        unlock();
        HYBRIS_TRACE_BEGIN("wayland-platform", "dequeueBuffer_no_free_buffers", "");
        HYBRIS_TRACE_END("wayland-platform", "dequeueBuffer_no_free_buffers", "");
        TRACE("%p: no free buffers", buffer);
        return -EAGAIN;
    }

    wnb = *it;
    assert(wnb!=NULL);
    HYBRIS_TRACE_END("wayland-platform", "dequeueBuffer_wait_for_buffer", "");

    /* If the buffer doesn't match the window anymore, re-allocate */
    if (wnb->width != m_width || wnb->height != m_height
        || wnb->format != m_format || wnb->usage != m_usage)
    {
        TRACE("wnb:%p,win:%p %i,%i %i,%i x%x,x%x x%x,x%x",
            wnb,m_window,
            wnb->width,m_width, wnb->height,m_height,
            wnb->format,m_format, wnb->usage,m_usage);
        destroyBuffer(wnb);
        m_bufList.erase(it);
        wnb = addBuffer();
    }

    wnb->busy = 1;
    *buffer = wnb;
    *fenceFd = -1;
    --m_freeBufs;

    HYBRIS_TRACE_COUNTER("wayland-platform", "m_freeBufs", "%i", m_freeBufs);
    HYBRIS_TRACE_BEGIN("wayland-platform", "dequeueBuffer_gotBuffer", "-%p", wnb);
    HYBRIS_TRACE_END("wayland-platform", "dequeueBuffer_gotBuffer", "-%p", wnb);
    HYBRIS_TRACE_END("wayland-platform", "dequeueBuffer_wait_for_buffer", "");

    unlock();
    return NO_ERROR;
}

void WaylandNativeWindow::prepareSwap(EGLint *damage_rects, EGLint damage_n_rects)
{
    lock();
    m_damage_rects = damage_rects;
    m_damage_n_rects = damage_n_rects;
    m_in_swap = true;
    m_sync_sent = false;
    unlock();
}

void WaylandNativeWindow::finishSwap()
{
    int ret = 0;
    lock();
    m_in_swap = false;
    /* The app's memory, not ours after this. */
    m_damage_rects = NULL;
    m_damage_n_rects = 0;
    if (!m_window) {
        if (next_callback)
            wl_callback_destroy(next_callback);
        next_callback = NULL;
        unlock();
        return;
    }

    ret = readQueue(false);
    if (this->frame_callback) {
        do {
            ret = readQueue(true);
        } while (this->frame_callback && ret != -1);
    }
    if (ret < 0) {
        HYBRIS_TRACE_END("wayland-platform", "queueBuffer_wait_for_frame_callback", "");
        if (next_callback)
            wl_callback_destroy(next_callback);
        next_callback = NULL;
        unlock();
        return;
    }

    this->frame_callback = next_callback;
    next_callback = NULL;

    if (m_swap_interval > 0) {
        /* A commit of its own, after the wait above: with the picture,
         * which is sent before that wait, two pictures would go into one
         * refresh. Waiting for the picture's own callback instead can wait
         * forever, for a hidden window or a synchronized subsurface. */
        this->frame_callback = wl_surface_frame(wl_surface_wrapper);
        wl_callback_add_listener(this->frame_callback, &frame_listener, this);
        wl_surface_commit(wl_surface_wrapper);
    } else if (!m_sync_sent) {
        /* The driver queued no picture in this swap. */
        wl_surface_commit(wl_surface_wrapper);
        this->frame_callback = wl_display_sync(wl_dpy_wrapper);
        wl_callback_add_listener(this->frame_callback, &frame_listener, this);
    }

    wl_display_flush(m_display);
    unlock();
}

static int debugenvchecked = 0;

void WaylandNativeWindow::attachBufferLocked(WaylandNativeWindowBuffer *wnb)
{
    if (!m_window) return;
    assert(wnb->busy == 1);

    if (!wnb->wlbuffer) {
        wnb->init(m_android_wlegl, m_display, wl_queue);
        TRACE("%p add listener with %p inside", wnb, wnb->wlbuffer);
        wl_buffer_add_listener(wnb->wlbuffer, &wl_buffer_listener, this);
    }

    wl_surface_attach(wl_surface_wrapper, wnb->wlbuffer, 0, 0);
    if (wnb->acquire_fence >= 0) {
        // libwayland sends a dup; the compositor waits on it.
        android_wlegl_set_acquire_fence(m_android_wlegl, wl_surface_wrapper,
                                        wnb->acquire_fence);
        close(wnb->acquire_fence);
        wnb->acquire_fence = -1;
    }
    m_window->attached_width = wnb->width;
    m_window->attached_height = wnb->height;
    fronted.push_back(wnb);

    if (wl_proxy_get_version((struct wl_proxy *) wl_surface_wrapper) >=
        WL_SURFACE_DAMAGE_BUFFER_SINCE_VERSION) {
        if (m_damage_n_rects > 0 && m_window->attached_height > 0) {
            for (int i = 0; i < m_damage_n_rects; i++) {
                const int *rect = &m_damage_rects[i * 4];
                wl_surface_damage_buffer(wl_surface_wrapper,
                                         rect[0], m_window->attached_height - rect[1] - rect[3],
                                         rect[2], rect[3]);
            }
        } else {
            wl_surface_damage_buffer(wl_surface_wrapper, 0, 0, INT32_MAX, INT32_MAX);
        }
    } else {
        wl_surface_damage(wl_surface_wrapper, 0, 0, INT32_MAX, INT32_MAX);
    }

    wl_surface_commit(wl_surface_wrapper);
    if (m_in_swap && m_swap_interval == 0 && !m_sync_sent) {
        /* finishSwap() of the next swap waits for the answer, so that the
         * compositor gets to handle this picture and release the last. In
         * the same flush: the compositor wakes up once per picture. */
        next_callback = wl_display_sync(wl_dpy_wrapper);
        wl_callback_add_listener(next_callback, &frame_listener, this);
        m_sync_sent = true;
    }
    wl_display_flush(m_display);

    m_damage_rects = NULL;
    m_damage_n_rects = 0;
}

int WaylandNativeWindow::queueBuffer(BaseNativeWindowBuffer* buffer, int fenceFd)
{
    WaylandNativeWindowBuffer *wnb = (WaylandNativeWindowBuffer*) buffer;

    HYBRIS_TRACE_BEGIN("wayland-platform", "queueBuffer", "-%p", wnb);
    lock();

    if (debugenvchecked == 0)
    {
        if (getenv("HYBRIS_WAYLAND_DUMP_BUFFERS") != NULL)
            debugenvchecked = 2;
        else
            debugenvchecked = 1;
    }
    if (debugenvchecked == 2)
    {
        HYBRIS_TRACE_BEGIN("wayland-platform", "queueBuffer_dumping_buffer", "-%p", wnb);
        hybris_dump_buffer_to_file(wnb->getNativeBuffer());
        HYBRIS_TRACE_END("wayland-platform", "queueBuffer_dumping_buffer", "-%p", wnb);

    }

#if ANDROID_VERSION_MAJOR>=4 && ANDROID_VERSION_MINOR>=2 || ANDROID_VERSION_MAJOR>=5
    /* A compositor that takes the fence (android_wlegl v3) waits for the
     * GPU itself, so this thread can start the next frame while the GPU
     * finishes this one. Otherwise wait here: the compositor can't. */
    if (fenceFd >= 0 && m_android_wlegl &&
        wl_proxy_get_version((struct wl_proxy *) m_android_wlegl) >= 3)
    {
        if (wnb->acquire_fence >= 0)
            close(wnb->acquire_fence);
        wnb->acquire_fence = fenceFd;
        fenceFd = -1;
    }
    HYBRIS_TRACE_BEGIN("wayland-platform", "queueBuffer_waiting_for_fence", "-%p", wnb);
    if (fenceFd >= 0)
    {
        sync_wait(fenceFd, -1);
        close(fenceFd);
    }
    HYBRIS_TRACE_END("wayland-platform", "queueBuffer_waiting_for_fence", "-%p", wnb);
#endif

    attachBufferLocked(wnb);

    HYBRIS_TRACE_COUNTER("wayland-platform", "fronted.size", "%i", fronted.size());
    HYBRIS_TRACE_END("wayland-platform", "queueBuffer", "-%p", wnb);
    unlock();

    return NO_ERROR;
}

// vim: noai:ts=4:sw=4:ss=4:expandtab
