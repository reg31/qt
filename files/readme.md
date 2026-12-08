# Qt Quick Threaded Render Loop Modifications

> This README documents the experimental `qsgthreadedrenderloop.cpp`. The code
> tracks the Qt dev branch, is built as C++23, and is not a supported Qt public API. It requires no
> change to `qsgthreadedrenderloop_p.h`, and `QSGThreadedRenderLoop` method signatures are unchanged.

## Purpose

The modified `qsgthreadedrenderloop.cpp` focuses on two areas:

- Overlap RHI device creation with the interval between window visibility and surface exposure.
- Prevent rendering against an Android surface while the platform is destroying or recreating it.

The implementation also uses value-based render-thread events and modern C++ synchronization,
without changing Qt Quick's scene graph or rendering contracts.

## RHI Warm-Up

`QSGRenderThread::ensureRhiDevice()` separates device and render-context initialization from
swapchain creation. When a window is visible but not yet exposed, `exposureChanged()` can create
and start its render thread. The thread then creates the QRhi before the first scene graph sync.

This prewarm window is platform-dependent and may be short or absent. `maybeUpdate()` can create
the platform window, but `exposureChanged()` starts prewarming only when it is visible. This
leaves Qt's offscreen `grabWindow()` path available before first show.

OpenGL still requires a compatible surface. The GUI thread therefore creates Qt's fallback
offscreen surface before the render thread starts. Vulkan, D3D, Metal, and OpenGL continue to use
`QSGRhiSupport::createRhi()` and their normal Qt initialization paths.

`ensureRhi()` completes the work that requires exposure:

1. Initialize the render context if warm-up could not do so.
2. Allocate the swapchain and depth/stencil objects.
3. Apply the surface format, sample count, proxy data, and renderer viewport.

Native swapchain creation and resizing (`createOrResize()`) happen in `syncAndRender()` after
the surface is checked for exposure and teardown. The first attempt shares the frame path's
device-loss handling and Windows software-adapter fallback; warm-up does not attempt it separately.

The swapchain depth/stencil buffer honors Qt's `QSG_NO_TRANSIENT_DEPTH_BUFFER` option through
`QSGRhiSupport::depthStencilBufferFlags()`. Leave it unset normally. Enabling it preserves depth/stencil
contents across internal render-pass restarts on affected backends, primarily Metal on Apple GPUs,
at the cost of additional memory and bandwidth.

The native driver initialization cost is not eliminated. Warm-up only overlaps that cost with
other startup work when the platform provides enough time before exposure.

## Pipeline Cache

There is no custom pipeline-cache implementation in this file. The Qt dev branch already loads
and saves the automatic QRhi pipeline cache in `QSGRhiSupport::createRhi()` and `destroyRhi()`.

The automatic cache remains enabled by default unless the application disables it through
`QQuickGraphicsConfiguration`. Consequently, the measured `createRhi` duration includes Qt's
built-in cache preparation as well as native device or context creation.

## First Exposure

RHI readiness and a pending expose request share one atomic state. This lets the thread that
arrives second continue the handoff without a lost wake-up:

1. `handleExposure()` posts the expose event and starts or wakes the render thread.
2. If the RHI is already ready on a running render thread, the GUI thread synchronizes immediately.
3. Otherwise the GUI thread leaves the expose pending. If initialization finishes second, the
   render thread queues `requestUpdate()` for the pending expose.
4. `handleUpdateRequest()` consumes the pending expose only after readiness is published.

This avoids synchronizing against a partially initialized graphics stack. It does not promise a
specific startup improvement because surface timing and driver initialization vary by backend and
device.

Before the RHI is ready, `exposureChanged()` validates the GUI-owned platform-window size. Once the
RHI is ready, backend-specific `surfacePixelSize()` queries and swapchain flags belong exclusively to
the render thread; the GUI thread no longer dereferences the swapchain or modifies those flags.
This preserves backend-specific surface sizing without racing swapchain destruction or bitfield
updates.

An empty platform size before initialization, or an empty backend size during an expose frame,
retries after 16 ms through `exposureChanged()` instead of queuing immediate render updates.
One precise single-shot timer is retained per affected window. Repeated retry requests do not restart
an active timer or create parallel retry chains. A new exposure attempt or unexposed notification
stops it; another empty-size result can restart it. Window or render-loop destruction deletes the
timer, and the callback also guards the window with `QPointer`.

## Render-Thread Events

Private GUI-to-render-thread requests are stored by value in a `std::variant` and queued in two
reused `std::vector` buffers. Draining swaps the producer and consumer buffers, preserving FIFO
order while avoiding a heap allocation for each event object.

The event alternatives cover expose, obscure, sync, resource release, grab, render jobs, and
swapchain release. `WMJobEvent` owns its `QRunnable` with `std::unique_ptr` while queued.

Operations that must wait for render-thread completion use a shared atomic token with
`wait()`/`notify_one()`. Per-frame synchronization uses a monotonically increasing serial:

- The GUI thread posts `WMSyncEvent` with a new serial.
- The render thread stores the completed serial with release ordering.
- The GUI thread waits until the acknowledged serial reaches the posted serial.

On the normal sync path, acknowledgement occurs after `syncSceneGraph()` and `sgrc->endSync()`,
but before deferred-deletion processing. Bailout paths acknowledge without attempting an invalid
sync. This keeps the GUI-thread stall as short as the scene graph contract permits.

`insideSync` is render-thread-local and marks only the `syncSceneGraph()`/`endSync()` interval.
Updates requested from that interval become `updateDuringSync`; updates from any other thread or
render-thread phase are queued to the GUI thread without sharing an unsynchronized boolean.

The per-frame sync event itself needs no heap allocation. Low-frequency blocking operations such
as grabs and resource release still allocate a shared wait token for safe fire-and-wait ownership.

## Surface Lifecycle Safety

`surfaceExposed` is published only by the GUI thread; queued expose/obscure events cannot overwrite a
newer snapshot. The render thread applies renderability changes to the swapchain flags.
`surfaceAboutToBeDestroyed` is the cross-thread teardown barrier. Rendering and grabs require an
exposed surface with no teardown in
progress, while `postJob()` rejects new render jobs after teardown begins. The render path checks
surface validity before `beginFrame()` and again before presentation; if the surface disappears
during a frame, the frame ends with `QRhi::SkipPresent`.

The per-window event filter handles `QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed`. It marks
the surface unavailable and waits for the render thread to release its swapchain before native
surface destruction continues. No application-wide event filter or application-state teardown wait
is installed.

Swapchain release does not make a native context current. The QRhi swapchain owns its backend
teardown, and avoiding an extra context bind keeps the Android EGL surface path out of this
handshake.

## Device Loss and Swapchain Recovery

If `createOrResize()` fails, the render loop marks the swapchain inactive and non-renderable,
acknowledges any pending GUI sync, and skips `beginFrame()`. An ordinary failure waits for the next
update, which retries creation even when the surface size is unchanged. Device loss and software
fallback still queue a recovery update. Grabs skip inactive swapchains as well.

`beginFrame()` and `endFrame()` results are checked. Device loss tears down the scene graph and
owned RHI. An out-of-date swapchain is marked non-renderable and an update is queued so it can be
recreated later. A generic `endFrame()` error is logged without automatically queuing another
frame, preventing a persistent backend failure from creating an update loop.

If initial swapchain creation fails and `QSGRhiSupport` permits a software fallback, the render
loop tears down its graphics state and retries with software rendering preferred. If initial QRhi
creation itself fails, `TriggerContextCreationFailure` is posted to the window instead of leaving
the GUI thread waiting indefinitely.

When the RHI and render context are ready but no window graphics resources are attached, the
render loop can sync before `ensureRhi()`. `syncDoneBeforeEnsure` prevents a second sync in that
frame. After zero-size warm-up, `ensureRhi()` must initialize the render context first.

Requested frames continue through scene rendering and presentation even when synchronization
reports no changes. This matches the Qt dev render-loop contract and preserves rendering signals,
custom rendering hooks, and `frameSwapped()` behavior.

Normal resource release continues to honor `isPersistentSceneGraph()` and
`isPersistentGraphics()`. A QRhi supplied by the application is detached but never destroyed by
the render loop. Grabs use the same surface and frame-result checks; a failed grab returns an empty
image, and an out-of-date swapchain schedules recovery.

`grab()` guards the window with `QPointer` and reacquires its window record after native window
creation and item polishing. If polishing removes the record or stops its render thread, the grab
returns an empty image instead of posting to a stale or unrelated thread.

## Update Scheduling

Updates requested from outside the GUI thread are queued back to the render loop instead of being
dropped. Bursts are coalesced into one pending GUI callback per render thread. The pending flag is
cleared before forwarding the update, so a new request arriving during delivery can queue another
callback. The callback guards both the window and the originating render thread with `QPointer`
and checks the current `Window` record before use, avoiding stale callbacks after thread replacement.
Updates made during `syncSceneGraph()`/`endSync()` still set `updateDuringSync` directly, and sync
events, render jobs, grabs, and release handshakes are not coalesced. Scheduling stops when the
render thread is inactive; render-thread-originated updates are also rejected after device loss.
If surface teardown has begun, the later `polishAndSync()` presentability guard safely drops the
work.

When an update is requested during scene graph synchronization, the next request is paced against
the remaining vsync interval instead of being posted immediately when time remains. Vsync health
sampling ignores large timing outliers, switches broken throttling to the system animation timer,
and switches back after a shorter recovery sample confirms normal throttling. The paced timer calls
`QWindow::requestUpdate()` directly and uses the window as its lifetime context.

## C++ Usage

The implementation uses modern language and library features where they simplify ownership or
synchronization:

- `std::ranges::find` and `std::ranges::any_of`
- `std::variant` and `std::visit`
- `std::unique_ptr` for queued render jobs
- `std::exchange` for state transitions
- `std::atomic::wait()` and `notify_one()`
- Explicit atomic memory ordering at GUI/render-thread boundaries
- `[[likely]]` and `[[unlikely]]` on measured hot and exceptional paths

This render-loop replacement changes no `QSGThreadedRenderLoop` method signature or framework
header.

## Timing Logs

With `qt.scenegraph.time.renderloop` enabled, a warm Windows MinGW Debug launch using Qt's
default animation driver reported:

```text
RHI warm-up: createRhi=76 ms, rhiSetup=0 ms, renderContext=0 ms, total=76 ms
Frame prepared, polish=0 ms, lock=0 ms, sync=5 ms, animations=4 ms
frame: sync=3 ms, swapchain=2 ms, beginFrame=0 ms, renderSceneGraph=5 ms, endFrame=3 ms, total=14 ms
```

These are measured values, not expected targets. A cold run of the same configuration reported
102 ms in `createRhi` and 24 ms for the first render-thread frame, demonstrating the startup
variance introduced by native driver and operating-system state. Testing with
`QSG_USE_SIMPLE_ANIMATION_DRIVER` showed no startup difference.

The warm-up fields measure:

- `createRhi`: the complete `QSGRhiSupport::createRhi()` call, including native driver
  device/context creation and Qt's built-in pipeline-cache preparation.
- `rhiSetup`: sample-count selection and making the native context current.
- `renderContext`: conditional `QSGDefaultRenderContext::initialize()` work.
- `total`: elapsed time for the complete warm-up function after successful RHI creation.

Each field is truncated independently to whole milliseconds, so the displayed components may
differ from `total` by a few milliseconds. Native swapchain creation time is reported in the
frame's `swapchain` field, not in the warm-up log. Frame logs also report sync, begin-frame,
scene rendering, end-frame, and total time. When QRhi timestamps and render-loop
timing are enabled, successful frames also report the last completed GPU frame time.

## Validation

The current source passes C++23 syntax checks against local Qt dev branch builds with:

- MinGW 64-bit
- Android NDK ARM64-v8a
- Android NDK armeabi-v7a
