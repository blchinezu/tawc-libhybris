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
#include <poll.h>
#include <stdio.h>
#include <time.h>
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

/* A compositor's GPU may read a buffer a little longer than the compositor
 * keeps it. */
static const int64_t READ_NS = 50000000;

/* The buffer to draw into next. NULL if the window has all it may have and
 * none is free. With the lock held. */
WaylandNativeWindowBuffer *WaylandNativeWindow::pickBuffer()
{
    WaylandNativeWindowBuffer *read = NULL, *oldest = NULL;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t now = ts.tv_sec * 1000000000LL + ts.tv_nsec;

    std::list<WaylandNativeWindowBuffer *>::iterator it = m_bufList.begin();
    while (it != m_bufList.end()) {
        WaylandNativeWindowBuffer *wnb = *it;
        if (wnb->busy) {
            ++it;
            continue;
        }
        /* It doesn't match the window anymore. */
        if (wnb->width != m_width || wnb->height != m_height
            || wnb->format != m_format || wnb->usage != m_usage)
        {
            TRACE("wnb:%p,win:%p %i,%i %i,%i x%x,x%x x%x,x%x",
                wnb,m_window,
                wnb->width,m_width, wnb->height,m_height,
                wnb->format,m_format, wnb->usage,m_usage);
            destroyBuffer(wnb);
            it = m_bufList.erase(it);
            continue;
        }
        /* Of those surely read, the latest picture: a program that keeps it
         * has the least to draw again. */
        if (now - wnb->released_ns >= READ_NS && (!read || wnb->picture > read->picture))
            read = wnb;
        if (!oldest || wnb->released_ns < oldest->released_ns)
            oldest = wnb;
        ++it;
    }
    if (read)
        return read;
    /* So a window that draws all the time gets all its buffers, one that
     * draws now and then two, and one that draws once has one. */
    if ((int) m_bufList.size() < m_maxBufs)
        return addBuffer();
    return oldest;
}

int WaylandNativeWindow::dequeueBuffer(BaseNativeWindowBuffer **buffer, int *fenceFd){
    HYBRIS_TRACE_BEGIN("wayland-platform", "dequeueBuffer", "");

    WaylandNativeWindowBuffer *wnb=NULL;
    TRACE("%p", buffer);

    lock();
    readQueue(false);

    HYBRIS_TRACE_BEGIN("wayland-platform", "dequeueBuffer_wait_for_buffer", "");

    HYBRIS_TRACE_COUNTER("wayland-platform", "m_freeBufs", "%i", m_freeBufs);

    while (!(wnb = pickBuffer())) {
        m_freeBufs = 0;
        /* The driver wants its next buffer in the swap already, to keep the
         * old picture (eglplatform_wayland.cpp). A compositor may hold every
         * picture of a synchronized subsurface until this thread commits the
         * parent (TAWC returns the replaced ones), and then none ever gets
         * free here: go on with one more. */
        if (m_in_swap && m_queued && m_bufList.size() < 4) {
            waitForBuffer(100);
            if (m_freeBufs == 0)
                addBuffer();
        } else {
            readQueue(true);
        }
    }
    HYBRIS_TRACE_END("wayland-platform", "dequeueBuffer_wait_for_buffer", "");

    wnb->busy = 1;
    /* As Android's BufferQueue counts: 1 is the picture before this one. */
    m_buffer_age = wnb->picture ? (int) (m_pictures + 1 - wnb->picture) : 0;
    m_taken_width = wnb->width;
    m_taken_height = wnb->height;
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

/* Reads events until a buffer is free, but no longer than that. */
void WaylandNativeWindow::waitForBuffer(int ms)
{
    struct timespec now, end;
    clock_gettime(CLOCK_MONOTONIC, &end);
    end.tv_nsec += ms * 1000000L;

    wl_display_flush(m_display);
    while (m_freeBufs == 0) {
        if (wl_display_prepare_read_queue(m_display, wl_queue) != 0) {
            if (wl_display_dispatch_queue_pending(m_display, wl_queue) < 0)
                return;
            continue;
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
        long left = (end.tv_sec - now.tv_sec) * 1000 + (end.tv_nsec - now.tv_nsec) / 1000000;
        struct pollfd fd = { wl_display_get_fd(m_display), POLLIN, 0 };
        if (left <= 0 || poll(&fd, 1, left) <= 0) {
            wl_display_cancel_read(m_display);
            return;
        }
        if (wl_display_read_events(m_display) < 0)
            return;
        wl_display_dispatch_queue_pending(m_display, wl_queue);
    }
}

int WaylandNativeWindow::bufferAge() const
{
    /* Only Adreno has been seen asking, for programs that use
     * eglSetDamageRegionKHR(). */
    return m_buffer_age;
}

bool WaylandNativeWindow::beginDrop()
{
    lock();
    m_drop = m_taken_width && (m_taken_width != m_width || m_taken_height != m_height);
    bool ret = m_drop;
    unlock();
    return ret;
}

void WaylandNativeWindow::endDrop()
{
    lock();
    m_drop = false;
    unlock();
}

bool WaylandNativeWindow::resizedSincePicture()
{
    lock();
    bool ret = m_window && (m_window->attached_width != m_width || m_window->attached_height != m_height);
    unlock();
    return ret;
}

void WaylandNativeWindow::prepareSwap(EGLint *damage_rects, EGLint damage_n_rects)
{
    lock();
    m_damage_rects = damage_rects;
    m_damage_n_rects = damage_n_rects;
    m_in_swap = true;
    m_queued = false;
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
    wnb->picture = ++m_pictures;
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
    m_taken_width = 0;
    m_queued = true;
    if (m_drop) {
        unlock();
        HYBRIS_TRACE_END("wayland-platform", "queueBuffer", "-%p", wnb);
        return cancelBuffer(buffer, fenceFd);
    }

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
