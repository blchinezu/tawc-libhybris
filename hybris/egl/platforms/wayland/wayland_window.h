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

#ifndef Wayland_WINDOW_H
#define Wayland_WINDOW_H
#include "wayland_window_common.h"
#include "eglnativewindowbase.h"
#include <linux/fb.h>

#include <hybris/gralloc/gralloc.h>

extern "C" {

#include <wayland-client.h>
#include <wayland-egl.h>
#include "wayland-android-client-protocol.h"
#include <pthread.h>
}

#include <list>

class WaylandNativeWindow : public EGLBaseNativeWindow {
public:
    WaylandNativeWindow(struct wl_egl_window *win, struct wl_display *display, android_wlegl *wlegl);
    ~WaylandNativeWindow();

    void lock();
    void unlock();
    void frame();
    void callbackDone(struct wl_callback *callback);
    void resize(unsigned int width, unsigned int height);
    void releaseBuffer(struct wl_buffer *buffer);
    void attachBufferLocked(WaylandNativeWindowBuffer *wnb);

    virtual int setSwapInterval(int interval);
    void prepareSwap(EGLint *damage_rects, EGLint damage_n_rects);
    void finishSwap();

    // Who looks after the old picture in the buffers, when the driver leaves
    // that to the program (see eglplatform_wayland.cpp).
    enum AgeMode {
        AGE_NEW,            // nobody asked yet
        AGE_KEEP,           // the driver keeps it, EGL_BUFFER_PRESERVED
        AGE_KEEP_LAST,      // the same, for this picture only
        AGE_REGION,         // the program, with eglSetDamageRegionKHR()
    } age_mode = AGE_NEW;
    // True if the driver already holds a buffer that doesn't have the
    // window's size. Until endDrop() nothing it queues is shown then.
    bool beginDrop();
    void endDrop();
    // True if the last picture sent had another size than the window has now.
    bool resizedSincePicture();

    static void sync_callback(void *data, struct wl_callback *callback, uint32_t serial);
    static void registry_handle_global(void *data, struct wl_registry *registry, uint32_t name,
                       const char *interface, uint32_t version);
    static void resize_callback(struct wl_egl_window *egl_window, void *);
    static void destroy_window_callback(void *data);
    struct wl_event_queue *wl_queue;

protected:
    // overloads from BaseNativeWindow
    virtual int dequeueBuffer(BaseNativeWindowBuffer **buffer, int *fenceFd);
    virtual int lockBuffer(BaseNativeWindowBuffer* buffer);
    virtual int queueBuffer(BaseNativeWindowBuffer* buffer, int fenceFd);
    virtual int cancelBuffer(BaseNativeWindowBuffer* buffer, int fenceFd);
    virtual unsigned int type() const;
    virtual unsigned int width() const;
    virtual unsigned int height() const;
    virtual unsigned int format() const;
    virtual unsigned int defaultWidth() const;
    virtual unsigned int defaultHeight() const;
    virtual unsigned int queueLength() const;
    virtual unsigned int transformHint() const;
    virtual unsigned int getUsage() const;
    // perform calls
    virtual int setUsage(uint64_t usage);
    virtual int setBuffersFormat(int format);
    virtual int setBuffersDimensions(int width, int height);
    virtual int setBufferCount(int cnt);
    virtual int bufferAge() const;

private:
    WaylandNativeWindowBuffer *addBuffer();
    WaylandNativeWindowBuffer *pickBuffer();
    void destroyBuffer(WaylandNativeWindowBuffer *);
    void destroyBuffers();
    int readQueue(bool block);
    void waitForBuffer(int ms);

    std::list<WaylandNativeWindowBuffer *> m_bufList;
    std::list<WaylandNativeWindowBuffer *> fronted;
    struct wl_egl_window *m_window;
    struct wl_display *m_display;
    int m_width;
    int m_height;
    int m_format;
    unsigned int m_defaultWidth;
    unsigned int m_defaultHeight;
    uint64_t m_usage;
    struct android_wlegl *m_android_wlegl;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    int m_queueReads;
    int m_freeBufs;
    // The most it may have. They are made when they are needed.
    int m_maxBufs = 3;
    // Pictures sent so far, and the age of the one in the buffer dequeued
    // last. The compositor only reads buffers.
    uint64_t m_pictures = 0;
    int m_buffer_age = 0;
    // Size of the buffer the driver holds, 0 if none.
    int m_taken_width = 0, m_taken_height = 0;
    bool m_drop = false;
    // Handed over a buffer in this swap already. A driver that keeps the old
    // picture dequeues the next one in the same swap.
    bool m_queued = false;
    EGLint *m_damage_rects = NULL, m_damage_n_rects = 0;
    struct wl_callback *frame_callback;
    // Between prepareSwap() and finishSwap(). With swap interval 0 the
    // picture of that swap takes its throttling wl_display.sync along, in
    // next_callback, NULL again once answered.
    bool m_in_swap = false;
    bool m_sync_sent = false;
    struct wl_callback *next_callback = NULL;
    int m_swap_interval;
    struct wl_display *wl_dpy_wrapper;
    struct wl_surface *wl_surface_wrapper;
};

#endif
// vim: noai:ts=4:sw=4:ss=4:expandtab
