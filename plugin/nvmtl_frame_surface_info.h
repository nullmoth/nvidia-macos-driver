/*
 * NullMoth NVIDIA driver for macOS
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

// Describe the backing when a traced command actually uses it. A texture can
// predate the capture, and an IOSurface ID can be recycled between captures.
// Dimensions and pixel format help identify an unresolved compositor input.
// They are never used to assign a PTS.
static void nvmtl_frame_describe_surface(NVMTLCommandBuffer *cb, NVMTLTexture *root) {
    if (!root || !root->_surf) return;
    const uint64_t command = nvmtl_frame_cb_id(cb);
    if (!command || __atomic_load_n(&root->_frameTraceDescribedCB, __ATOMIC_RELAXED) == command) return;
    if (__atomic_exchange_n(&root->_frameTraceDescribedCB, command, __ATOMIC_RELAXED) == command) return;
    IOSurfaceRef surface = root->_surf;
    os_log_with_type(OS_LOG_DEFAULT, OS_LOG_TYPE_DEFAULT,
        "NMFRAME event=surface_info pid=%{public}d session=%{public}llu cb=%{public}llu sid=%{public}u plane=%{public}lu format=%{public}u width=%{public}zu height=%{public}zu planes=%{public}zu",
        getpid(), (unsigned long long)nvmtl_frame_session(), (unsigned long long)command,
        (unsigned)IOSurfaceGetID(surface), (unsigned long)root->_plane, IOSurfaceGetPixelFormat(surface),
        IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface), IOSurfaceGetPlaneCount(surface));
}
