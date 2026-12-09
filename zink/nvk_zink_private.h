/* SPDX-License-Identifier: MIT */
#ifndef NVK_ZINK_PRIVATE_H
#define NVK_ZINK_PRIVATE_H
#include "nvk_zink.h"
#include "state_tracker/st_context.h"
#include "pipe/p_screen.h"
#include <pthread.h>

struct nvk_iosurface_group;
struct nvk_async_present_job {
   bool pending;
   struct pipe_resource *image;
   struct pipe_fence_handle *fence;
   IOSurfaceRef surface;
   void *frame;
   nvk_zink_publish_fn publish;
   nvk_zink_release_fn release;
};
struct nvk_zink_screen {
   struct pipe_frontend_screen fscreen;
   int refs;
   int uncertain;
};
struct nvk_zink_context {
   struct pipe_frontend_drawable drawable;
   struct nvk_zink_screen *screen;
   struct st_visual visual;
   struct st_context *st;
   struct pipe_resource *attachments[ST_ATTACHMENT_COUNT];
   unsigned width, height;
   bool double_buffer;
   bool front_flush_pending, front_flush_active;
   unsigned skipped_since_flush;
   struct pipe_resource *native_image;
   pthread_mutex_t async_lock;
   pthread_cond_t async_cond;
   pthread_cond_t async_done;
   pthread_t async_thread;
   bool async_started;
   bool async_stop;
   int async_busy;
   struct nvk_async_present_job async_job;
   struct {
      IOSurfaceRef surface;
      struct pipe_resource *buffer, *image;
      struct pipe_fence_handle *fence;
   } present[2];
   struct nvk_iosurface_group *iosurfaces;
   struct pipe_resource *iosurface_staging;
};
int nvk_iosurface_group_init(struct nvk_zink_context *, struct nvk_zink_context *share);
int nvk_iosurface_group_release(struct nvk_zink_context *);
#endif
