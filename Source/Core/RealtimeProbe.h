// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#pragma once

/**
 * Test probe for the render path. Built only with FLAM_RT_PROBES=1 (the test target); in
 * every other build the macros expand to nothing.
 *
 * The render entry points (FlamEngine::processBlock, VoiceManager::renderNextBlock and
 * triggerNote) mark their thread for their duration. The places that block or open a file
 * count a call when they run on a marked thread, so a test can assert that a real-time
 * render never blocks on the disk or a kit load and never opens a file, and that a
 * non-realtime one does wait.
 */

#ifndef FLAM_RT_PROBES
 #define FLAM_RT_PROBES 0
#endif

#if FLAM_RT_PROBES

#include <atomic>
#include <cstdint>

namespace flam::rtprobe {

inline thread_local int renderDepth = 0;
inline std::atomic<uint64_t> blockingWaits{0};   // waits for the disk or a kit, on a render thread
inline std::atomic<uint64_t> fileOpens{0};       // sample files opened on a render thread

struct RenderScope
{
    RenderScope() noexcept { ++renderDepth; }
    ~RenderScope() noexcept { --renderDepth; }
    RenderScope(const RenderScope&) = delete;
    RenderScope& operator=(const RenderScope&) = delete;
};

inline bool onRenderThread() noexcept { return renderDepth > 0; }

inline void noteBlockingWait() noexcept
{
    if (onRenderThread())
        blockingWaits.fetch_add(1, std::memory_order_relaxed);
}

inline void noteFileOpen() noexcept
{
    if (onRenderThread())
        fileOpens.fetch_add(1, std::memory_order_relaxed);
}

} // namespace flam::rtprobe

 #define FLAM_RT_RENDER_SCOPE()     const ::flam::rtprobe::RenderScope flamRtRenderScope_
 #define FLAM_RT_BLOCKING_WAIT()    ::flam::rtprobe::noteBlockingWait()
 #define FLAM_RT_FILE_OPEN()        ::flam::rtprobe::noteFileOpen()

#else

 #define FLAM_RT_RENDER_SCOPE()     static_cast<void>(0)
 #define FLAM_RT_BLOCKING_WAIT()    static_cast<void>(0)
 #define FLAM_RT_FILE_OPEN()        static_cast<void>(0)

#endif
