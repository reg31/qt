// Copyright (C) 2016 The Qt Company Ltd.
// Copyright (C) 2016 Jolla Ltd, author: <gunnar.sletta@jollamobile.com>
// SPDX-License-Identifier: LicenseRef-Qt-Commercial OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "qsgthreadedrenderloop_p.h"
#include "qsgrhisupport_p.h"

#include <QtCore/QAnimationDriver>
#include <QtCore/QCoreApplication>
#include <QtCore/QMutex>
#include <QtCore/QPointer>
#include <QtCore/QTimer>
#include <QtCore/QWaitCondition>
#include <QtGui/QOffscreenSurface>
#include <QtGui/QPlatformSurfaceEvent>
#include <QtGui/qpa/qplatformwindow_p.h>
#include <QtQuick/QQuickWindow>
#include <QtQuick/private/qquickanimatorcontroller_p.h>
#include <QtQuick/private/qquickprofiler_p.h>
#include <QtQuick/private/qquickwindow_p.h>
#include <QtQuick/private/qsgdefaultrendercontext_p.h>
#include <QtQuick/private/qsgrenderer_p.h>
#include <QtQml/private/qqmldebugconnector_p.h>
#include <QtQml/private/qqmldebugserviceinterfaces_p.h>
#include <qtquick_tracepoints_p.h>

#if QT_CONFIG(quick_shadereffect)
#include <QtQuick/private/qsgrhishadereffectnode_p.h>
#endif

#ifdef Q_OS_DARWIN
#include <QtCore/private/qcore_mac_p.h>
#endif

#include <algorithm>
#include <atomic>
#include <memory>
#include <utility>
#include <variant>
#include <vector>

QT_BEGIN_NAMESPACE

Q_TRACE_POINT(qtquick, QSG_polishAndSync_entry)
Q_TRACE_POINT(qtquick, QSG_polishAndSync_exit)
Q_TRACE_POINT(qtquick, QSG_wait_entry)
Q_TRACE_POINT(qtquick, QSG_wait_exit)
Q_TRACE_POINT(qtquick, QSG_syncAndRender_entry)
Q_TRACE_POINT(qtquick, QSG_syncAndRender_exit)
Q_TRACE_POINT(qtquick, QSG_animations_entry)
Q_TRACE_POINT(qtquick, QSG_animations_exit)

#define QSG_RT_PAD "                    (RT) %s"

QSGThreadedRenderLoop::Window *QSGThreadedRenderLoop::windowFor(QQuickWindow *window)
{
    auto it = std::ranges::find(m_windows, window, &Window::window);
    return it != m_windows.end() ? &*it : nullptr;
}

using RenderThreadWaitToken = std::shared_ptr<std::atomic<bool>>;

struct WMObscureEvent {};

struct WMWindowState {
    explicit WMWindowState(QQuickWindow *w)
        : window(w), size(w->size()), dpr(float(w->effectiveDevicePixelRatio()))
    {}

    QQuickWindow *window;
    QSize size;
    float dpr;
};

struct WMExposedEvent : WMWindowState {
    using WMWindowState::WMWindowState;
};

struct WMSyncEvent : WMWindowState {
    WMSyncEvent(QQuickWindow *w, bool inExpose, const QRhiSwapChainProxyData &proxyData, uint64_t syncSerial)
        : WMWindowState(w), syncInExpose(inExpose), scProxyData(proxyData), serial(syncSerial)
    {}

    bool syncInExpose;
    QRhiSwapChainProxyData scProxyData;
    uint64_t serial;
};

struct WMTryReleaseEvent {
    QQuickWindow *window;
    bool inDestructor;
    bool needsFallbackSurface;
    RenderThreadWaitToken done;
};

struct WMGrabEvent {
    QQuickWindow *window;
    QImage *image;
    RenderThreadWaitToken done;
};

struct WMJobEvent {
    WMJobEvent(QQuickWindow *w, QRunnable *postedJob) : window(w), job(postedJob) {}

    QQuickWindow *window;
    std::unique_ptr<QRunnable> job;
};

struct WMReleaseSwapchainEvent {
    QQuickWindow *window;
    RenderThreadWaitToken done;
};

using QSGRenderThreadEvent = std::variant<
    WMObscureEvent,
    WMExposedEvent,
    WMTryReleaseEvent,
    WMSyncEvent,
    WMGrabEvent,
    WMJobEvent,
    WMReleaseSwapchainEvent
>;

class QSGRenderThreadEventQueue
{
public:
    QSGRenderThreadEventQueue()
    {
        m_queue.reserve(2);
        m_drainBuffer.reserve(2);
    }

    void addEvent(QSGRenderThreadEvent &&e) {
        const bool wake = [&] {
            QMutexLocker lock(&mutex);
            m_queue.emplace_back(std::move(e));
            return waiting;
        }();
        if (wake)
            condition.wakeOne();
    }

    std::vector<QSGRenderThreadEvent> &drainOrWait(bool wait = true)
    {
        QMutexLocker lock(&mutex);
        if (wait && m_queue.empty()) {
            waiting = true;
            do {
                condition.wait(&mutex);
            } while (m_queue.empty());
            waiting = false;
        }
        std::swap(m_queue, m_drainBuffer);
        return m_drainBuffer;
    }

private:
    QMutex mutex;
    QWaitCondition condition;
    bool waiting = false;
    std::vector<QSGRenderThreadEvent> m_queue;
    std::vector<QSGRenderThreadEvent> m_drainBuffer;
};


class QSGRenderThread : public QThread
{
    Q_OBJECT
public:
    QSGRenderThread(QSGThreadedRenderLoop *w, QSGRenderContext *renderContext)
        : wm(w), sgrc(static_cast<QSGDefaultRenderContext *>(renderContext))
    {
#if defined(Q_OS_QNX) || defined(Q_OS_INTEGRITY)
        setStackSize(1024 * 1024);
#endif
    }

    static QSGThreadedRenderLoop::Window *registerWindow(QSGThreadedRenderLoop *loop, QQuickWindow *window);
    void prepareForStart(QQuickWindow *w);
    void invalidateGraphics(QQuickWindow *window, bool inDestructor, bool needsFallbackSurface);

    void processEvent(QSGRenderThreadEvent &e);
    void run() override;

    void syncAndRender();
    void sync();

    void acknowledgeSync()
    {
        syncAcknowledgedSerial.store(currentSyncSerial, std::memory_order_release);
        syncAcknowledgedSerial.notify_one();
    }

    void requestRepaint()
    {
        if (sleeping)
            stopEventProcessing = true;
        if (window)
            pendingUpdate |= RepaintRequest;
    }

    void processEventsAndWaitForMore();
    void processEvents();
    void processBatch(bool wait);
    void postEvent(QSGRenderThreadEvent &&e);

    enum {
        SyncRequest         = 0x01,
        RepaintRequest      = 0x02,
        ExposeRequest       = 0x04 | RepaintRequest | SyncRequest
    };

    QSize windowPixelSize() const
    {
        return QSize(int(windowSize.width() * dpr), int(windowSize.height() * dpr));
    }

    bool surfaceIsPresentable() const
    {
        return surfaceExposed.load(std::memory_order_acquire)
                && !surfaceAboutToBeDestroyed.load(std::memory_order_acquire);
    }

    void initializeRenderContext(const QSize &pixelSize);
    void ensureRhiDevice();
    void publishRhiReady();
    void ensureRhi();
    void teardownGraphics();
    void handleDeviceLoss();

    QSGThreadedRenderLoop *wm;
    QRhi *rhi = nullptr;
    bool ownRhi = true;
    // Declared before sgrc so it is destroyed after it, as the old destructor did.
    std::unique_ptr<QOffscreenSurface> offscreenSurface;
    std::unique_ptr<QSGDefaultRenderContext> sgrc;

    std::unique_ptr<QAnimationDriver> animatorDriver;

    uint pendingUpdate = 0;
    bool sleeping = false;

    std::atomic<bool> active{false};

    QQuickWindow *window = nullptr;
    QSize windowSize;
    float dpr = 1;
    QRhiSwapChainProxyData scProxyData;
    int rhiSampleCount = 1;
    bool rhiDeviceLost = false;
    bool rhiDoomed = false;
    bool swRastFallbackDueToSwapchainFailure = false;
    bool prewarmed = false;
    enum RhiState : unsigned { RhiReady = 1, ExposePending = 2 };
    std::atomic<unsigned> rhiState{0};
    std::atomic<bool> updateRequestPending{false};
    std::atomic<bool> surfaceExposed{false};
    std::atomic<bool> surfaceAboutToBeDestroyed{false};
    bool insideSync = false;

    bool stopEventProcessing = false;
    QSGRenderThreadEventQueue eventQueue;

    std::atomic<uint64_t> syncAcknowledgedSerial{0};
    uint64_t lastPostedSyncSerial = 0;
    uint64_t currentSyncSerial = 0;
    bool syncDoneBeforeEnsure = false;

    QSize m_lastPixelSize;
};

namespace {
template<class... Ts> struct overloaded : Ts... { using Ts::operator()...; };

constexpr qint64 NsecsPerMillisecond = 1000000;
constexpr auto ExposureRetryTimerName = "_q_sg_exposureRetry";

void scheduleExposureRetry(QSGThreadedRenderLoop *loop, QQuickWindow *window)
{
    if (!window->isExposed())
        return;
    auto *timer = window->findChild<QTimer *>(ExposureRetryTimerName, Qt::FindDirectChildrenOnly);
    if (!timer) {
        timer = new QTimer(window);
        timer->setObjectName(ExposureRetryTimerName);
        timer->setSingleShot(true);
        timer->setTimerType(Qt::PreciseTimer);
        QObject::connect(timer, &QTimer::timeout, loop, [loop, window = QPointer(window)] {
            if (window && window->isExposed())
                loop->exposureChanged(window);
        });
        QObject::connect(loop, &QObject::destroyed, timer, [timer] { delete timer; });
    }
    if (!timer->isActive())
        timer->start(16);
}

bool depthBufferEnabled()
{
    static const bool enabled = qEnvironmentVariableIsEmpty("QSG_NO_DEPTH_BUFFER");
    return enabled;
}

constexpr int nsecsToMillis(qint64 nsecs) noexcept
{
    return int(nsecs / NsecsPerMillisecond);
}

}

void QSGRenderThread::processEvent(QSGRenderThreadEvent &e)
{
    const auto applyWindowState = [this](const WMWindowState &state) {
        window = state.window;
        windowSize = state.size;
        dpr = state.dpr;
        m_lastPixelSize = windowPixelSize();
    };
    const auto complete = [](const RenderThreadWaitToken &done) {
        done->store(true, std::memory_order_release);
        done->notify_one();
    };

    std::visit(overloaded {
    [&](WMObscureEvent &) {
        qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "WM_Obscure");
        if (window) {
            QQuickWindowPrivate::get(window)->hasRenderableSwapchain = false;
            QQuickWindowPrivate::get(window)->fireAboutToStop();
            qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "- window removed");
            window = nullptr;
        }
    },
    [&](WMExposedEvent &e) {
        qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "WM_Exposed");
        applyWindowState(e);
        auto *cd = QQuickWindowPrivate::get(window);
        const bool renderable = surfaceIsPresentable()
                && cd->hasActiveSwapchain && cd->swapchain
                && !cd->swapchain->surfacePixelSize().isEmpty();
        if (renderable && !cd->hasRenderableSwapchain)
            cd->swapchainJustBecameRenderable = true;
        cd->hasRenderableSwapchain = renderable;
    },
    [&](WMSyncEvent &e) {
        qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "WM_RequestSync");
        if (sleeping)
            stopEventProcessing = true;
        applyWindowState(e);
        scProxyData = e.scProxyData;
        currentSyncSerial = e.serial;

        pendingUpdate |= SyncRequest;
        if (e.syncInExpose) {
            qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "- triggered from expose");
            pendingUpdate |= ExposeRequest;
        }
    },
    [&](WMTryReleaseEvent &e) {
        qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "WM_TryRelease");
        if (!window || e.inDestructor) {
            qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "- setting exit flag and invalidating");
            invalidateGraphics(e.window, e.inDestructor, e.needsFallbackSurface);
            active.store(rhi != nullptr, std::memory_order_relaxed);
            Q_ASSERT_X(!e.inDestructor || !active.load(std::memory_order_relaxed),
                       "QSGRenderThread::invalidateGraphics()",
                       "Thread's active state is not set to false when shutting down");
            if (sleeping)
                stopEventProcessing = true;
        } else {
            qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "- not releasing because window is still active");
            QQuickWindowPrivate *d = QQuickWindowPrivate::get(window);
            qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "- requesting external renderers such as Quick 3D to release cached resources");
            emit d->context->releaseCachedResourcesRequested();
            if (d->renderer) {
                qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "- requesting renderer to release cached resources");
                d->renderer->releaseCachedResources();
            }
#if QT_CONFIG(quick_shadereffect)
            QSGRhiShaderEffectNode::garbageCollectMaterialTypeCache(window);
#endif
        }
        complete(e.done);
    },
    [&](WMGrabEvent &e) {
        qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "WM_Grab");
        Q_ASSERT(e.window);
        Q_ASSERT(e.window == window || !window);
        if (rhi) {
            QQuickWindowPrivate *cd = QQuickWindowPrivate::get(e.window);
            const auto handleGrabFrameOpFailure = [this, cd, &e](QRhi::FrameOpResult result) {
                if (result == QRhi::FrameOpDeviceLost) {
                    handleDeviceLoss();
                } else if (result == QRhi::FrameOpSwapChainOutOfDate) {
                    cd->hasActiveSwapchain = false;
                    cd->hasRenderableSwapchain = false;
                    cd->swapchainJustBecameRenderable = true;
                    QMetaObject::invokeMethod(e.window, &QQuickWindow::update, Qt::QueuedConnection);
                }
            };
            if (cd->hasActiveSwapchain && cd->swapchain && surfaceIsPresentable()) {
                rhi->makeThreadLocalNativeContextCurrent();
                const QRhi::FrameOpResult beginFrameResult = rhi->beginFrame(cd->swapchain);
                if (beginFrameResult == QRhi::FrameOpSuccess) {
                    cd->syncSceneGraph();
                    sgrc->endSync();
                    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
                    cd->renderSceneGraph();
                    *e.image = QSGRhiSupport::instance()->grabAndBlockInCurrentFrame(rhi, cd->swapchain->currentFrameCommandBuffer());
                    const QRhi::FrameOpResult result = rhi->endFrame(cd->swapchain, QRhi::SkipPresent);
                    if (result == QRhi::FrameOpSuccess) {
                        e.image->setDevicePixelRatio(e.window->effectiveDevicePixelRatio());
                    } else {
                        *e.image = {};
                        handleGrabFrameOpFailure(result);
                    }
                } else {
                    handleGrabFrameOpFailure(beginFrameResult);
                }
            } else {
                qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "- skipping grab, surface is not presentable");
            }
        }
        qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "- waking gui to handle result");
        complete(e.done);
    },
    [&](WMJobEvent &e) {
        qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "WM_PostJob");
        Q_ASSERT(e.window == window);
        if (window) {
            if (rhi)
                rhi->makeThreadLocalNativeContextCurrent();
            e.job->run();
            e.job.reset();
            qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "- job done");
        }
    },
    [&](WMReleaseSwapchainEvent &e) {
        qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "WM_ReleaseSwapchain");
        Q_ASSERT(e.window);

        wm->releaseSwapchain(e.window);
        qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "- swapchain released");
        complete(e.done);
    }
    }, e);
}

void QSGRenderThread::invalidateGraphics(QQuickWindow *window, bool inDestructor, bool needsFallbackSurface)
{
    qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "invalidateGraphics()");

    if (!rhi)
        return;

    if (!window) {
        qCWarning(QSG_LOG_RENDERLOOP, "QSGThreadedRenderLoop:QSGRenderThread: no window to make current...");
        return;
    }

    const bool wipeSG = inDestructor || !window->isPersistentSceneGraph();
    const bool wipeGraphics = inDestructor || (wipeSG && !window->isPersistentGraphics());

    if (!needsFallbackSurface)
        rhi->makeThreadLocalNativeContextCurrent();

    QQuickWindowPrivate *dd = QQuickWindowPrivate::get(window);

    if (wipeSG) {
        dd->cleanupNodesOnShutdown();
#if QT_CONFIG(quick_shadereffect)
        QSGRhiShaderEffectNode::resetMaterialTypeCache(window);
#endif
    } else {
        qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "- persistent SG, avoiding cleanup");
        return;
    }

    sgrc->invalidate();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    if (inDestructor)
        dd->animationController.reset();

    qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "- invalidating scene graph");

    if (wipeGraphics) {
        if (dd->swapchain) {
            if (window->handle()) {
                wm->releaseSwapchain(window);
            } else {
                qWarning("QSGThreadedRenderLoop cleanup with QQuickWindow %p swapchain %p still alive, this should not happen.",
                         static_cast<void *>(window),
                         static_cast<void *>(dd->swapchain));
            }
        }
        if (ownRhi) {
            QSGRhiSupport::instance()->destroyRhi(rhi, dd->graphicsConfig);
        }
        rhi = nullptr;
        rhiState.store(0, std::memory_order_release);
        dd->rhi = nullptr;
        qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "- QRhi destroyed");
    } else {
        qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "- persistent GL, avoiding cleanup");
    }
}

void QSGRenderThread::sync()
{
    auto *d = QQuickWindowPrivate::get(window);
    const bool canSync = rhi && !windowSize.isEmpty() && (!d->rhi || d->swapchain);

    if (canSync) {
        if (!rhi->isRecordingFrame())
            rhi->makeThreadLocalNativeContextCurrent();
        if (d->renderer)
            d->renderer->clearChangedFlag();
        insideSync = true;
        d->syncSceneGraph();
        sgrc->endSync();
        insideSync = false;
    }

    acknowledgeSync();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

void QSGRenderThread::teardownGraphics()
{
    QQuickWindowPrivate *wd = QQuickWindowPrivate::get(window);
    wd->cleanupNodesOnShutdown();
    sgrc->invalidate();
    wm->releaseSwapchain(window);
    if (ownRhi) {
        QSGRhiSupport::instance()->destroyRhi(rhi, {});
    }
    rhi = nullptr;
    wd->rhi = nullptr;
    rhiState.store(0, std::memory_order_release);
}

void QSGRenderThread::handleDeviceLoss()
{
    if (!rhi || !rhi->isDeviceLost())
        return;

    qWarning("Graphics device lost, cleaning up scenegraph and releasing RHI");
    teardownGraphics();
    rhiDeviceLost = true;
}

void QSGRenderThread::syncAndRender()
{
    Q_TRACE_SCOPE(QSG_syncAndRender);
    Q_ASSERT(window);
    auto *cd = QQuickWindowPrivate::get(window);
    Q_ASSERT(cd);

    Q_QUICK_SG_PROFILE_START(QQuickProfiler::SceneGraphRenderLoopFrame);
    const auto abortProfile = [] {
        Q_QUICK_SG_PROFILE_SKIP(QQuickProfiler::SceneGraphRenderLoopFrame,
                                QQuickProfiler::SceneGraphRenderLoopStart, 2);
        Q_QUICK_SG_PROFILE_END(QQuickProfiler::SceneGraphRenderLoopFrame,
                               QQuickProfiler::SceneGraphRenderLoopSwap);
    };

    const uint update = std::exchange(pendingUpdate, 0);
    const bool needsSync = (update & SyncRequest) && !syncDoneBeforeEnsure;
    const bool exposeRequested = (update & ExposeRequest) == ExposeRequest;
    const bool profileFrame = QSG_LOG_TIME_RENDERLOOP().isDebugEnabled();
    QElapsedTimer frameTimer;
    if (profileFrame)
        frameTimer.start();
    qint64 afterSyncTime = 0;
    qint64 afterSwapchainTime = 0;
    qint64 afterBeginFrameTime = 0;
    qint64 afterRenderTime = 0;
    qint64 afterEndFrameTime = 0;

    const bool animatorRunning = animatorDriver->isRunning();
    const bool hasValidSwapChain = cd->swapchain && !windowSize.isEmpty();
    const auto abortBeforeSync = [&] {
        if (needsSync)
            acknowledgeSync();
        abortProfile();
    };
    const auto requestRenderRetry = [this](bool emptySurface = false) {
        if (emptySurface) {
            QMetaObject::invokeMethod(wm, [wm = this->wm, win = QPointer(window)] {
                if (win && wm->windowFor(win))
                    scheduleExposureRetry(wm, win);
            }, Qt::QueuedConnection);
        } else {
            QMetaObject::invokeMethod(window, &QQuickWindow::update, Qt::QueuedConnection);
        }
    };
    const auto handleEndFrameFailure = [this, cd](QRhi::FrameOpResult result) {
        if (result == QRhi::FrameOpDeviceLost) {
            handleDeviceLoss();
            return true;
        }
        if (result == QRhi::FrameOpSwapChainOutOfDate) {
            cd->hasActiveSwapchain = false;
            cd->hasRenderableSwapchain = false;
            cd->swapchainJustBecameRenderable = true;
            return true;
        }
        qWarning("Failed to end frame");
        return false;
    };

    if (hasValidSwapChain && !rhi->isRecordingFrame()) {
        rhi->makeThreadLocalNativeContextCurrent();
    }

    if (animatorRunning) {
        cd->animationController->lock();
        animatorDriver->advance();
        cd->animationController->unlock();
    }

    if (hasValidSwapChain && !surfaceIsPresentable()) {
        qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "- surface is not presentable, skipping render");
        cd->hasRenderableSwapchain = false;
        abortBeforeSync();
        return;
    }

    bool gpuStarted = false;
    bool emptySurface = windowSize.isEmpty();
    if (hasValidSwapChain) {
        cd->swapchain->setProxyData(scProxyData);
        const QSize effectiveOutputSize = cd->swapchain->surfacePixelSize();
        emptySurface = effectiveOutputSize.isEmpty();

        if (!emptySurface) {
            const QSize previousOutputSize = cd->swapchain->currentPixelSize();
            if (!cd->hasActiveSwapchain || previousOutputSize != effectiveOutputSize
                    || cd->swapchainJustBecameRenderable) {
                cd->hasActiveSwapchain = cd->swapchain->createOrResize();

                if (!cd->hasActiveSwapchain) {
                    cd->hasRenderableSwapchain = false;
                    if (rhi->isDeviceLost()) {
                        handleDeviceLoss();
                        requestRenderRetry();
                    } else if (previousOutputSize.isEmpty() && !swRastFallbackDueToSwapchainFailure &&
                              QSGRhiSupport::instance()->attemptReinitWithSwRastUponFail()) {
                        swRastFallbackDueToSwapchainFailure = true;
                        teardownGraphics();
                        requestRenderRetry();
                    }
                    abortBeforeSync();
                    return;
                }

                cd->swapchainJustBecameRenderable = false;
                cd->hasRenderableSwapchain = true;
            }
            if (profileFrame)
                afterSwapchainTime = frameTimer.nsecsElapsed();

            if (cd->hasActiveSwapchain) {
                if (!surfaceIsPresentable()) {
                    qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "- surface became non-presentable before beginFrame, skipping render");
                    cd->hasRenderableSwapchain = false;
                    abortBeforeSync();
                    return;
                }

                emit window->beforeFrameBegin();

                const QRhi::FrameOpResult beginFrameResult = rhi->beginFrame(cd->swapchain);
                if (beginFrameResult == QRhi::FrameOpSuccess) {
                    gpuStarted = true;
                } else {
                    if (beginFrameResult == QRhi::FrameOpDeviceLost)
                        handleDeviceLoss();
                    else if (beginFrameResult == QRhi::FrameOpSwapChainOutOfDate) {
                        cd->hasActiveSwapchain = false;
                        cd->hasRenderableSwapchain = false;
                        cd->swapchainJustBecameRenderable = true;
                    }
                    emit window->afterFrameEnd();
                    if (exposeRequested
                            || beginFrameResult == QRhi::FrameOpDeviceLost
                            || beginFrameResult == QRhi::FrameOpSwapChainOutOfDate)
                        requestRenderRetry();
                    abortBeforeSync();
                    return;
                }
            }
            if (profileFrame)
                afterBeginFrameTime = frameTimer.nsecsElapsed();
        }
    }

    if (!gpuStarted) {
        if (emptySurface)
            cd->hasRenderableSwapchain = false;
        if (needsSync)
            acknowledgeSync();
        if (exposeRequested)
            requestRenderRetry(emptySurface);
        abortProfile();
        return;
    }

    Q_TRACE(QSG_sync_entry);
    if (needsSync)
        sync();
    if (profileFrame)
        afterSyncTime = frameTimer.nsecsElapsed();
    Q_TRACE(QSG_sync_exit);
    Q_QUICK_SG_PROFILE_RECORD(QQuickProfiler::SceneGraphRenderLoopFrame,
                              QQuickProfiler::SceneGraphRenderLoopSync);

    Q_TRACE(QSG_render_entry);

    double lastCompletedGpuTime = 0;
    if (cd->renderer) {
        cd->renderSceneGraph();
        if (profileFrame)
            afterRenderTime = frameTimer.nsecsElapsed();
        Q_TRACE(QSG_render_exit);
        Q_QUICK_SG_PROFILE_RECORD(QQuickProfiler::SceneGraphRenderLoopFrame,
                                  QQuickProfiler::SceneGraphRenderLoopRender);
        Q_TRACE(QSG_swap_entry);

        const bool skipPresent = !surfaceIsPresentable();
        const QRhi::FrameOpResult endFrameResult = skipPresent
                ? rhi->endFrame(cd->swapchain, QRhi::SkipPresent)
                : rhi->endFrame(cd->swapchain);

        if (endFrameResult != QRhi::FrameOpSuccess) {
            if (handleEndFrameFailure(endFrameResult))
                requestRenderRetry();
        } else {
            if (skipPresent)
                cd->hasRenderableSwapchain = false;
            if (!skipPresent && animatorRunning)
                pendingUpdate |= RepaintRequest;
            if (profileFrame && cd->graphicsConfig.timestampsEnabled()) {
                lastCompletedGpuTime =
                        cd->swapchain->currentFrameCommandBuffer()->lastCompletedGpuTime();
            }
        }
        if (profileFrame)
            afterEndFrameTime = frameTimer.nsecsElapsed();

        if (!skipPresent && endFrameResult == QRhi::FrameOpSuccess)
            cd->fireFrameSwapped();
    } else {
        Q_TRACE(QSG_render_exit);
        Q_QUICK_SG_PROFILE_SKIP(QQuickProfiler::SceneGraphRenderLoopFrame,
                                QQuickProfiler::SceneGraphRenderLoopSync, 1);
        Q_TRACE(QSG_swap_entry);
        const QRhi::FrameOpResult endFrameResult = rhi->endFrame(cd->swapchain, QRhi::SkipPresent);
        if (endFrameResult != QRhi::FrameOpSuccess && handleEndFrameFailure(endFrameResult))
            requestRenderRetry();
        if (profileFrame)
            afterEndFrameTime = frameTimer.nsecsElapsed();
    }

    emit window->afterFrameEnd();

    if (profileFrame) {
        const qint64 totalTime = frameTimer.nsecsElapsed();
        if (!afterBeginFrameTime)
            afterBeginFrameTime = afterSwapchainTime;
        if (!afterSyncTime)
            afterSyncTime = afterBeginFrameTime;
        if (!afterRenderTime)
            afterRenderTime = afterSyncTime;
        if (!afterEndFrameTime)
            afterEndFrameTime = afterRenderTime;
        qCDebug(QSG_LOG_TIME_RENDERLOOP,
                "[window %p][render thread] frame: sync=%d ms, swapchain=%d ms, beginFrame=%d ms, renderSceneGraph=%d ms, endFrame=%d ms, total=%d ms",
                static_cast<void *>(window),
                nsecsToMillis(afterSyncTime - afterBeginFrameTime),
                nsecsToMillis(afterSwapchainTime),
                nsecsToMillis(afterBeginFrameTime - afterSwapchainTime),
                nsecsToMillis(afterRenderTime - afterSyncTime),
                nsecsToMillis(afterEndFrameTime - afterRenderTime),
                nsecsToMillis(totalTime));
        if (!qFuzzyIsNull(lastCompletedGpuTime)) {
            qCDebug(QSG_LOG_TIME_RENDERLOOP,
                    "[window %p][render thread] last retrieved GPU frame time was %.4f ms",
                    static_cast<void *>(window),
                    lastCompletedGpuTime * 1000.0);
        }
    }

    Q_TRACE(QSG_swap_exit);
    Q_QUICK_SG_PROFILE_END(QQuickProfiler::SceneGraphRenderLoopFrame,
                           QQuickProfiler::SceneGraphRenderLoopSwap);
}

void QSGRenderThread::postEvent(QSGRenderThreadEvent &&e)
{
    eventQueue.addEvent(std::move(e));
}

void QSGRenderThread::processBatch(bool wait)
{
    auto &batch = eventQueue.drainOrWait(wait);
    for (auto &event : batch)
        processEvent(event);
    batch.clear();
}

void QSGRenderThread::processEvents()
{
    qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "--- begin processEvents()");
    processBatch(false);
    qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "--- done processEvents()");
}

void QSGRenderThread::processEventsAndWaitForMore()
{
    qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "--- begin processEventsAndWaitForMore()");
    stopEventProcessing = false;
    while (!stopEventProcessing)
        processBatch(true);
    qCDebug(QSG_LOG_RENDERLOOP, QSG_RT_PAD, "--- done processEventsAndWaitForMore()");
}

void QSGRenderThread::initializeRenderContext(const QSize &pixelSize)
{
    QSGDefaultRenderContext::InitParams params;
    params.rhi = rhi;
    params.sampleCount = rhiSampleCount;
    params.initialSurfacePixelSize = pixelSize;
    params.maybeSurface = window;
    sgrc->initialize(&params);
}

void QSGRenderThread::ensureRhiDevice()
{
    if (rhi || rhiDoomed)
        return;

    const bool profileRhiInit = QSG_LOG_TIME_RENDERLOOP().isDebugEnabled();
    QElapsedTimer rhiInitTimer;
    if (profileRhiInit)
        rhiInitTimer.start();

    auto *rhiSupport = QSGRhiSupport::instance();
    auto rhiResult = rhiSupport->createRhi(window, offscreenSurface.get(), swRastFallbackDueToSwapchainFailure);
    qint64 createRhiTime = 0;
    if (profileRhiInit)
        createRhiTime = rhiInitTimer.nsecsElapsed();
    rhi = rhiResult.rhi;
    ownRhi = rhiResult.own;
    if (rhi) {
        rhiDeviceLost = false;
        rhiSampleCount = rhiSupport->chooseSampleCountForWindowWithRhi(window, rhi);
        rhi->makeThreadLocalNativeContextCurrent();
        qint64 rhiSetupTime = 0;
        if (profileRhiInit)
            rhiSetupTime = rhiInitTimer.nsecsElapsed();
        if (!sgrc->rhi()) {
            const QSize pixelSize = m_lastPixelSize.isValid() ? m_lastPixelSize : windowPixelSize();
            if (!pixelSize.isEmpty())
                initializeRenderContext(pixelSize);
        }
        if (profileRhiInit) {
            const qint64 totalTime = rhiInitTimer.nsecsElapsed();
            qCDebug(QSG_LOG_TIME_RENDERLOOP,
                    "[window %p][render thread] RHI warm-up: createRhi=%d ms, rhiSetup=%d ms, renderContext=%d ms, total=%d ms",
                    static_cast<void *>(window),
                    nsecsToMillis(createRhiTime),
                    nsecsToMillis(rhiSetupTime - createRhiTime),
                    nsecsToMillis(totalTime - rhiSetupTime),
                    nsecsToMillis(totalTime));
        }
        publishRhiReady();
    } else {
        if (profileRhiInit) {
            qCDebug(QSG_LOG_TIME_RENDERLOOP,
                    "[window %p][render thread] RHI warm-up failed after %d ms",
                    static_cast<void *>(window),
                    nsecsToMillis(createRhiTime));
        }
        rhiState.fetch_and(~ExposePending, std::memory_order_acq_rel);
        if (!rhiDeviceLost) {
            rhiDoomed = true;
            QCoreApplication::postEvent(window,
                    new QEvent(QEvent::Type(QQuickWindowPrivate::TriggerContextCreationFailure)));
        }
    }
}

void QSGRenderThread::publishRhiReady()
{
    const auto previous = rhiState.fetch_or(RhiReady, std::memory_order_acq_rel);
    if ((previous & ExposePending) && surfaceExposed.load(std::memory_order_acquire))
        QMetaObject::invokeMethod(window, &QQuickWindow::requestUpdate, Qt::QueuedConnection);
}

void QSGRenderThread::ensureRhi()
{
    auto *cd = QQuickWindowPrivate::get(window);

    if (rhi && cd->swapchain && sgrc->rhi())
        return;

    if (!m_lastPixelSize.isValid())
        m_lastPixelSize = windowPixelSize();

    const QSize &pixelSize = m_lastPixelSize;

    ensureRhiDevice();

    if (!rhi)
        return;

    if (!sgrc->rhi() && !pixelSize.isEmpty()) {
        rhi->makeThreadLocalNativeContextCurrent();
        initializeRenderContext(pixelSize);
    }

    if (!cd->swapchain && surfaceExposed.load(std::memory_order_acquire)) {
        cd->rhi = rhi;
        const auto requestedFormat = window->requestedFormat();
        QRhiSwapChain::Flags flags = QRhiSwapChain::UsedAsTransferSource;

        if (requestedFormat.alphaBufferSize() > 0) flags |= QRhiSwapChain::SurfaceHasPreMulAlpha;
        if (requestedFormat.swapInterval() == 0) flags |= QRhiSwapChain::NoVSync;

        cd->swapchain = rhi->newSwapChain();
        if (depthBufferEnabled()) {
            cd->depthStencilForSwapchain = rhi->newRenderBuffer(
                    QRhiRenderBuffer::DepthStencil, {}, rhiSampleCount,
                    QRhiRenderBuffer::UsedWithSwapChainOnly | QSGRhiSupport::depthStencilBufferFlags());
            cd->swapchain->setDepthStencil(cd->depthStencilForSwapchain);
        }

        cd->swapchain->setWindow(window);
        cd->swapchain->setProxyData(scProxyData);
        QSGRhiSupport::instance()->applySwapChainFormat(cd->swapchain, window);
        cd->swapchain->setSampleCount(rhiSampleCount);
        cd->swapchain->setFlags(flags);
        cd->rpDescForSwapchain = cd->swapchain->newCompatibleRenderPassDescriptor();
        cd->swapchain->setRenderPassDescriptor(cd->rpDescForSwapchain);

        if (auto *renderer = cd->renderer) {
            const QRect viewport(QPoint(0, 0), pixelSize);
            renderer->setDeviceRect(viewport);
            renderer->setViewportRect(viewport);
            renderer->setProjectionMatrixToRect(QRectF(QPointF(0, 0), windowSize));
            renderer->setDevicePixelRatio(dpr);
        }
    }
}

void QSGRenderThread::run()
{
    animatorDriver.reset(sgrc->sceneGraphContext()->createAnimationDriver(nullptr));
    animatorDriver->install();
    if (QQmlDebugConnector::service<QQmlProfilerService>())
        QQuickProfiler::registerAnimationCallback();

    if (window) {
        ensureRhiDevice();
    }

    while (active.load(std::memory_order_relaxed)) {
#ifdef Q_OS_DARWIN
        QMacAutoReleasePool frameReleasePool;
#endif
        processEvents();
        QCoreApplication::sendPostedEvents(nullptr, 0);

        if (!active.load(std::memory_order_relaxed))
            break;

        if (window) {
            syncDoneBeforeEnsure = false;
            const auto *windowData = QQuickWindowPrivate::get(window);
            if ((pendingUpdate & SyncRequest) && rhi && !windowData->rhi && !windowData->swapchain
                    && sgrc->rhi()) {
                syncDoneBeforeEnsure = true;
                sync();
            }
            ensureRhi();
            if (pendingUpdate != 0 || animatorDriver->isRunning())
                syncAndRender();
        }

        if (active.load(std::memory_order_relaxed) && (pendingUpdate == 0 || !window)) {
            acknowledgeSync();
            sleeping = true;
            processEventsAndWaitForMore();
            sleeping = false;
        }
    }

    if (rhi)
        rhi->makeThreadLocalNativeContextCurrent();

    animatorDriver.reset();

    if (auto target = wm->thread(); target != QThread::currentThread()) {
        sgrc->moveToThread(target);
        moveToThread(target);
    }
}

QSGThreadedRenderLoop::QSGThreadedRenderLoop()
    : sg(QSGContext::createDefaultContext())
    , m_animation_timer(0)
    , m_lockedForSync(false)
{
    m_animation_driver = sg->createAnimationDriver(this);

    connect(m_animation_driver, &QAnimationDriver::started, this, &QSGThreadedRenderLoop::animationStarted);
    connect(m_animation_driver, &QAnimationDriver::stopped, this, &QSGThreadedRenderLoop::animationStopped);

    m_animation_driver->install();
}

QSGThreadedRenderLoop::~QSGThreadedRenderLoop()
{
    qDeleteAll(pendingRenderContexts);
    delete sg;
}

QSGRenderContext *QSGThreadedRenderLoop::createRenderContext(QSGContext *sg) const
{
    auto context = sg->createRenderContext();
    pendingRenderContexts.insert(context);
    return context;
}

void QSGThreadedRenderLoop::postUpdateRequest(Window *w)
{
    w->window->requestUpdate();
}

QAnimationDriver *QSGThreadedRenderLoop::animationDriver() const
{
    return m_animation_driver;
}

QSGContext *QSGThreadedRenderLoop::sceneGraphContext() const
{
    return sg;
}

bool QSGThreadedRenderLoop::anyoneShowing() const
{
    return std::ranges::any_of(m_windows, [](const auto &w) {
        return w.window->isVisible() && w.window->isExposed();
    });
}

bool QSGThreadedRenderLoop::interleaveIncubation() const
{
    return m_animation_driver->isRunning() && anyoneShowing();
}

void QSGThreadedRenderLoop::animationStarted()
{
    qCDebug(QSG_LOG_RENDERLOOP, "- animationStarted()");
    startOrStopAnimationTimer();

    for (auto &w : m_windows)
        postUpdateRequest(&w);
}

void QSGThreadedRenderLoop::animationStopped()
{
    qCDebug(QSG_LOG_RENDERLOOP, "- animationStopped()");
    startOrStopAnimationTimer();
}


void QSGThreadedRenderLoop::startOrStopAnimationTimer()
{
    if (!sg->isVSyncDependent(m_animation_driver))
        return;

    const bool animationsRunning = m_animation_driver->isRunning();

    if (!animationsRunning && m_animation_timer == 0)
        return;

    int exposedWindows = 0;
    int unthrottledWindows = 0;
    int badVSync = 0;
    const Window *theOne = nullptr;
    for (const auto &w : m_windows) {
        if (w.window->isVisible() && w.window->isExposed()) {
            ++exposedWindows;
            theOne = &w;
            if (w.actualWindowFormat.swapInterval() == 0)
                ++unthrottledWindows;
            if (w.badVSync)
                ++badVSync;
        }
    }

    const bool canUseVSyncBasedAnimation = exposedWindows == 1 && unthrottledWindows == 0 && badVSync == 0;

    if (m_animation_timer != 0 && (canUseVSyncBasedAnimation || !animationsRunning)) {
        qCDebug(QSG_LOG_RENDERLOOP, "*** Stopping system (not vsync-based) animation timer (exposedWindows=%d unthrottledWindows=%d badVSync=%d)",
                exposedWindows, unthrottledWindows, badVSync);
        killTimer(m_animation_timer);
        m_animation_timer = 0;
        if (animationsRunning)
            postUpdateRequest(const_cast<Window *>(theOne));
    } else if (m_animation_timer == 0 && !canUseVSyncBasedAnimation && animationsRunning) {
        qCDebug(QSG_LOG_RENDERLOOP, "*** Starting system (not vsync-based) animation timer (exposedWindows=%d unthrottledWindows=%d badVSync=%d)",
                exposedWindows, unthrottledWindows, badVSync);
        m_animation_timer = startTimer(int(sg->vsyncIntervalForAnimationDriver(m_animation_driver)));
    }
}

void QSGThreadedRenderLoop::hide(QQuickWindow *window)
{
    qCDebug(QSG_LOG_RENDERLOOP) << "hide()" << window;

    if (window->isExposed())
        handleObscurity(windowFor(window));

    releaseResources(window);
}

void QSGThreadedRenderLoop::resize(QQuickWindow *window)
{
    qCDebug(QSG_LOG_RENDERLOOP) << "resize()" << window;

    Window *w = windowFor(window);
    if (!w)
        return;

    w->psTimeAccumulator = 0.0f;
    w->psTimeSampleCount = 0;
}

void QSGThreadedRenderLoop::windowDestroyed(QQuickWindow *window)
{
    qCDebug(QSG_LOG_RENDERLOOP) << "begin windowDestroyed()" << window;

    Window *w = windowFor(window);
    if (!w)
        return;
    w->thread->prewarmed = false;

    handleObscurity(w);
    releaseResources(w, true);

    QSGRenderThread *thread = w->thread;
    thread->wait();
    Q_ASSERT(thread->thread() == QThread::currentThread());
    delete thread;

    m_windows.removeIf([window](const Window &w) { return w.window == window; });

    startOrStopAnimationTimer();

    qCDebug(QSG_LOG_RENDERLOOP) << "done windowDestroyed()" << window;
}

void QSGThreadedRenderLoop::releaseSwapchain(QQuickWindow *window)
{
    QQuickWindowPrivate *wd = QQuickWindowPrivate::get(window);
    delete wd->rpDescForSwapchain;
    wd->rpDescForSwapchain = nullptr;
    delete wd->swapchain;
    wd->swapchain = nullptr;
    delete wd->depthStencilForSwapchain;
    wd->depthStencilForSwapchain = nullptr;
    wd->hasActiveSwapchain = wd->hasRenderableSwapchain = wd->swapchainJustBecameRenderable = false;
}

QSGThreadedRenderLoop::Window *QSGRenderThread::registerWindow(QSGThreadedRenderLoop *loop,
                                                               QQuickWindow *window)
{
    auto *context = QQuickWindowPrivate::get(window)->context;
    loop->pendingRenderContexts.remove(context);
    auto &w = loop->m_windows.emplace_back();
    w.window = window;
    w.actualWindowFormat = window->format();
    w.thread = new QSGRenderThread(loop, context);
    w.updateDuringSync = false;
    w.badVSync = false;
    w.psTimeAccumulator = 0.0f;
    w.psTimeSampleCount = 0;
    w.timeBetweenPolishAndSyncs.start();
    return &w;
}

void QSGRenderThread::prepareForStart(QQuickWindow *w)
{
    window = w;
    if (!rhi) {
        auto *support = QSGRhiSupport::instance();
        if (!offscreenSurface)
            offscreenSurface.reset(support->maybeCreateOffscreenSurface(w));
        windowSize = w->size();
        dpr = float(w->effectiveDevicePixelRatio());
        scProxyData = QRhi::updateSwapChainProxyData(support->rhiBackend(), w);
        w->installEventFilter(wm);
    }
    auto *controller = QQuickWindowPrivate::get(w)->animationController.get();
    if (controller->thread() != this)
        controller->moveToThread(this);
    active.store(true, std::memory_order_relaxed);
    if (thread() == QThread::currentThread()) {
        sgrc->moveToThread(this);
        moveToThread(this);
    }
}

void QSGThreadedRenderLoop::exposureChanged(QQuickWindow *window)
{
    QPointer<QQuickWindow> safeWindow = window;

    Window *tracked = windowFor(safeWindow);
    bool skipThisExpose = false;
    if (safeWindow->isExposed()
            && (!tracked || !(tracked->thread->rhiState.load(std::memory_order_acquire)
                              & QSGRenderThread::RhiReady))) {
        QSize surfaceSize;
        if (safeWindow->handle())
            surfaceSize = safeWindow->handle()->geometry().size()
                          * safeWindow->effectiveDevicePixelRatio();

        if (surfaceSize.isEmpty()) {
            skipThisExpose = true;
            if (tracked && tracked->thread->surfaceExposed.exchange(false, std::memory_order_acq_rel)
                    && tracked->thread->isRunning())
                tracked->thread->postEvent(WMExposedEvent(safeWindow));
        }
    }

    if (skipThisExpose)
        scheduleExposureRetry(this, safeWindow);
    else if (auto *timer = safeWindow->findChild<QTimer *>(ExposureRetryTimerName, Qt::FindDirectChildrenOnly))
        timer->stop();

    if (safeWindow->isExposed()) {
        if (!skipThisExpose)
            handleExposure(safeWindow);
    } else {
        Window *w = windowFor(safeWindow);
        if (!w) {
            if (safeWindow->isVisible()) {
#ifdef Q_OS_ANDROID
                if (QSGRhiSupport::instance()->rhiBackend() == QRhi::Vulkan)
                    return;
#endif
                QQuickWindow *candidate = safeWindow.data();
                qCDebug(QSG_LOG_RENDERLOOP) << "pre-warming render thread for" << candidate;
                auto *thread = QSGRenderThread::registerWindow(this, candidate)->thread;
                thread->prepareForStart(candidate);
                thread->prewarmed = true;
                thread->start();
            }
        } else if (w->thread->prewarmed && safeWindow->isVisible()) {
            qCDebug(QSG_LOG_RENDERLOOP) << "- already pre-warmed";
        } else {
            handleObscurity(w);
        }
    }
}

void QSGThreadedRenderLoop::handleExposure(QQuickWindow *window)
{
    Window *w = windowFor(window);
    const bool known = w != nullptr;
    if (!known)
        w = QSGRenderThread::registerWindow(this, window);
    auto *thread = w->thread;
    thread->prewarmed = false;
    thread->surfaceAboutToBeDestroyed.store(false, std::memory_order_release);
    thread->surfaceExposed.store(true, std::memory_order_release);
    if (known && !QQuickWindowPrivate::get(window)->updatesEnabled)
        return;
    if (!window->handle()) {
        window->create();
        w = windowFor(window);
        if (!w || w->thread != thread)
            return;
    }
    const bool startThread = !thread->isRunning();
    if (startThread)
        thread->prepareForStart(window);
    thread->postEvent(WMExposedEvent(window));
    const auto previous = thread->rhiState.fetch_or(QSGRenderThread::ExposePending,
                                                     std::memory_order_acq_rel);
    if (startThread) {
        thread->start();
        if (previous & QSGRenderThread::RhiReady)
            QMetaObject::invokeMethod(window, &QQuickWindow::requestUpdate, Qt::QueuedConnection);
    } else if (previous & QSGRenderThread::RhiReady) {
        thread->rhiState.fetch_and(~QSGRenderThread::ExposePending, std::memory_order_acq_rel);
        polishAndSync(w, true);
    }
    startOrStopAnimationTimer();
}

void QSGThreadedRenderLoop::handleObscurity(Window *w)
{
    if (!w)
        return;

    qCDebug(QSG_LOG_RENDERLOOP) << "handleObscurity()" << w->window;
    const bool wasPrewarmed = std::exchange(w->thread->prewarmed, false);
    w->thread->surfaceAboutToBeDestroyed.store(true, std::memory_order_release);
    w->thread->surfaceExposed.store(false, std::memory_order_release);
    w->thread->rhiState.fetch_and(~QSGRenderThread::ExposePending, std::memory_order_acq_rel);
    if (w->thread->isRunning()) {
        if (!wasPrewarmed && !QQuickWindowPrivate::get(w->window)->updatesEnabled) {
            qCDebug(QSG_LOG_RENDERLOOP, "- updatesEnabled is false, abort");
            return;
        }
        w->thread->postEvent(WMObscureEvent{});
    }
    startOrStopAnimationTimer();
}

bool QSGThreadedRenderLoop::eventFilter(QObject *watched, QEvent *event)
{
    if (event->type() == QEvent::PlatformSurface
            && static_cast<QPlatformSurfaceEvent *>(event)->surfaceEventType()
                    == QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed) {
        QQuickWindow *window = qobject_cast<QQuickWindow *>(watched);
        if (window) {
            Window *w = windowFor(window);
            if (w && w->thread->isRunning()) {
                auto isDone = std::make_shared<std::atomic<bool>>(false);
                w->thread->surfaceAboutToBeDestroyed.store(true, std::memory_order_release);
                w->thread->postEvent(WMReleaseSwapchainEvent(window, isDone));
                isDone->wait(false, std::memory_order_acquire);
            }
        }
    }
    return QObject::eventFilter(watched, event);
}

void QSGThreadedRenderLoop::handleUpdateRequest(QQuickWindow *window)
{
    if (!QQuickWindowPrivate::get(window)->updatesEnabled || !window->isExposed())
        return;

    Window *w = windowFor(window);
    if (!w)
        return;
    if (!w->thread->isRunning() || !w->thread->active.load(std::memory_order_relaxed))
        return;
    const auto state = w->thread->rhiState.load(std::memory_order_acquire);
    const bool inExpose = (state & QSGRenderThread::ExposePending) != 0;
    if (inExpose && !(state & QSGRenderThread::RhiReady)) {
        qCDebug(QSG_LOG_RENDERLOOP, "- first expose update deferred while RHI warm-up is running");
        return;
    }

    if (inExpose)
        w->thread->rhiState.fetch_and(~QSGRenderThread::ExposePending, std::memory_order_acq_rel);
    polishAndSync(w, inExpose);
}

void QSGThreadedRenderLoop::maybeUpdate(QQuickWindow *window)
{
    Window *w = windowFor(window);
    if (w) {
        maybeUpdate(w);
        return;
    }
    if (window->isVisible() && !window->isExposed()) {
        if (!window->handle())
            window->create();
        exposureChanged(window);
    }
}

void QSGThreadedRenderLoop::maybeUpdate(Window *w)
{
    if (!QCoreApplication::instance() || !w || !w->thread->isRunning()
            || !w->thread->active.load(std::memory_order_relaxed))
        return;

    QThread *current = QThread::currentThread();
    if (current == w->thread && w->thread->rhi && w->thread->rhi->isDeviceLost())
        return;
    if (current != QCoreApplication::instance()->thread()
            && (current != w->thread || !w->thread->insideSync)) {
        if (w->thread->updateRequestPending.exchange(true, std::memory_order_acq_rel))
            return;
        QPointer<QQuickWindow> safeWindow = w->window;
        QPointer<QSGRenderThread> safeThread = w->thread;
        QMetaObject::invokeMethod(this, [this, safeWindow, safeThread]() {
            if (!safeThread)
                return;
            safeThread->updateRequestPending.exchange(false, std::memory_order_acq_rel);
            if (safeWindow)
                if (Window *safeW = windowFor(safeWindow); safeW && safeW->thread == safeThread)
                    maybeUpdate(safeW);
        }, Qt::QueuedConnection);
        return;
    }

    qCDebug(QSG_LOG_RENDERLOOP) << "update from item" << w->window;

    if (current == w->thread) {
        qCDebug(QSG_LOG_RENDERLOOP, "- on render thread");
        w->updateDuringSync = true;
        return;
    }

    if (m_inPolish)
        return;

    postUpdateRequest(w);
}

void QSGThreadedRenderLoop::update(QQuickWindow *window)
{
    Window *w = windowFor(window);
    if (!w) {
        maybeUpdate(window);
        return;
    }

    const bool isRenderThread = QThread::currentThread() == w->thread;

    if (QPlatformWindow *platformWindow = window->handle()) {
        if (isRenderThread && !platformWindow->allowsIndependentThreadedRendering()) {
            qCDebug(QSG_LOG_RENDERLOOP) << "window is resizing. update on window" << w->window;
            QTimer::singleShot(0, window, &QWindow::requestUpdate);
            return;
        }
    }

    if (isRenderThread) {
       qCDebug(QSG_LOG_RENDERLOOP) << "update on window - on render thread" << w->window;
       w->thread->requestRepaint();
       return;
    }

    qCDebug(QSG_LOG_RENDERLOOP) << "update on window" << w->window;
    maybeUpdate(w);
}


void QSGThreadedRenderLoop::releaseResources(QQuickWindow *window)
{
    Window *w = windowFor(window);
    if (w) {
        if (w->thread->prewarmed)
            handleObscurity(w);
        releaseResources(w, false);
    }
}

void QSGThreadedRenderLoop::releaseResources(Window *w, bool inDestructor)
{
    qCDebug(QSG_LOG_RENDERLOOP) << "releaseResources()" << (inDestructor ? "in destructor" : "in api-call") << w->window;

    if (w->thread->isRunning() && w->thread->active.load(std::memory_order_relaxed)) {
        QQuickWindow *window = w->window;

        qCDebug(QSG_LOG_RENDERLOOP, "- posting release request to render thread");
        auto isDone = std::make_shared<std::atomic<bool>>(false);
        w->thread->postEvent(WMTryReleaseEvent(window, inDestructor, inDestructor || window->handle() == nullptr, isDone));
        isDone->wait(false, std::memory_order_acquire);

        if (!w->thread->active.load(std::memory_order_relaxed)) {
            qCDebug(QSG_LOG_RENDERLOOP) << " - waiting for render thread to exit" << w->window;
            w->thread->wait();
            qCDebug(QSG_LOG_RENDERLOOP) << " - render thread finished" << w->window;
        }
    }
}

void QSGThreadedRenderLoop::polishAndSync(Window *w, bool inExpose)
{
    qCDebug(QSG_LOG_RENDERLOOP) << "polishAndSync" << (inExpose ? "(in expose)" : "(normal)") << w->window;

    QQuickWindow *window = w->window;
    const auto canSyncWindow = [&] {
        return w && w->thread
                && !w->thread->surfaceAboutToBeDestroyed.load(std::memory_order_acquire)
                && (inExpose || w->window->isExposed());
    };
    if (!canSyncWindow()) {
        qCDebug(QSG_LOG_RENDERLOOP, "- not exposed, abort");
        return;
    }

    QQuickWindowPrivate::get(window)->deliveryAgentPrivate()->flushFrameSynchronousEvents(window);
    w = windowFor(window);
    if (!canSyncWindow()) {
        qCDebug(QSG_LOG_RENDERLOOP, "- removed after event flushing, abort");
        return;
    }

    Q_TRACE_SCOPE(QSG_polishAndSync);
    QElapsedTimer timer;
    qint64 polishTime = 0;
    qint64 waitTime = 0;
    qint64 syncTime = 0;

    const qint64 elapsedSinceLastMs = w->timeBetweenPolishAndSyncs.restart();

    if (w->actualWindowFormat.swapInterval() != 0 && sg->isVSyncDependent(m_animation_driver)) {
        static constexpr int   PS_TIME_SAMPLE_LENGTH     = 20;
        static constexpr int   PS_RECOVERY_SAMPLE_LENGTH = 10;
        static constexpr float PS_OUTLIER_FACTOR         = 3.0f;
        static constexpr float PS_DETECT_THRESHOLD       = 0.5f;
        static constexpr float PS_RECOVERY_THRESHOLD     = 0.75f;

        const float vsyncRate = sg->vsyncIntervalForAnimationDriver(m_animation_driver);
        const bool isOutlier  = elapsedSinceLastMs > vsyncRate * PS_OUTLIER_FACTOR;

        if (isOutlier) {
            w->psTimeAccumulator = 0.0f;
            w->psTimeSampleCount = 0;
        } else {
            w->psTimeAccumulator += elapsedSinceLastMs;
            ++w->psTimeSampleCount;
            const int sampleLength = w->badVSync ? PS_RECOVERY_SAMPLE_LENGTH : PS_TIME_SAMPLE_LENGTH;
            if (w->psTimeSampleCount > sampleLength) {
                const float t = w->psTimeAccumulator / w->psTimeSampleCount;
                if (!w->badVSync) {
                    if (t < vsyncRate * PS_DETECT_THRESHOLD) {
                        w->badVSync = true;
                        qCDebug(QSG_LOG_INFO, "Window %p is determined to have broken vsync throttling (%f < %f) "
                                              "switching to system timer to drive gui thread animations to remedy this "
                                              "(however, render thread animators will likely advance at an incorrect rate).",
                                static_cast<void *>(w->window), t, vsyncRate * PS_DETECT_THRESHOLD);
                        startOrStopAnimationTimer();
                    }
                } else if (t >= vsyncRate * PS_RECOVERY_THRESHOLD) {
                    w->badVSync = false;
                    qCDebug(QSG_LOG_INFO, "Window %p vsync throttling has recovered (%f >= %f), "
                                          "switching back to vsync-based animation.",
                            static_cast<void *>(w->window), t, vsyncRate * PS_RECOVERY_THRESHOLD);
                    startOrStopAnimationTimer();
                }
                w->psTimeAccumulator = 0.0f;
                w->psTimeSampleCount = 0;
            }
        }
    }

    const bool profileFrames = QSG_LOG_TIME_RENDERLOOP().isDebugEnabled();
    timer.start();
    if (profileFrames) {
        qCDebug(QSG_LOG_TIME_RENDERLOOP, "[window %p][gui thread] polishAndSync: start, elapsed since last call: %d ms",
                static_cast<void *>(window),
                int(elapsedSinceLastMs));
    }
    Q_QUICK_SG_PROFILE_START(QQuickProfiler::SceneGraphPolishAndSync);
    Q_TRACE(QSG_polishItems_entry);

    QQuickWindowPrivate *d = QQuickWindowPrivate::get(window);
    m_inPolish = true;
    d->polishItems();
    m_inPolish = false;

    if (profileFrames)
        polishTime = timer.nsecsElapsed();
    Q_TRACE(QSG_polishItems_exit);
    Q_QUICK_SG_PROFILE_RECORD(QQuickProfiler::SceneGraphPolishAndSync,
                              QQuickProfiler::SceneGraphPolishAndSyncPolish);

    w = windowFor(window);
    if (!canSyncWindow()) {
        qCDebug(QSG_LOG_RENDERLOOP, "- removed after polishing, abort");
        Q_QUICK_SG_PROFILE_SKIP(QQuickProfiler::SceneGraphPolishAndSync,
                                QQuickProfiler::SceneGraphPolishAndSyncPolish, 2);
        Q_QUICK_SG_PROFILE_END(QQuickProfiler::SceneGraphPolishAndSync,
                               QQuickProfiler::SceneGraphPolishAndSyncAnimations);
        return;
    }

    Q_TRACE(QSG_wait_entry);
    w->updateDuringSync = false;

    emit window->afterAnimating();

    w = windowFor(window);
    if (!canSyncWindow()) {
        qCDebug(QSG_LOG_RENDERLOOP, "- removed after afterAnimating, abort");
        Q_QUICK_SG_PROFILE_SKIP(QQuickProfiler::SceneGraphPolishAndSync,
                                QQuickProfiler::SceneGraphPolishAndSyncPolish, 2);
        Q_QUICK_SG_PROFILE_END(QQuickProfiler::SceneGraphPolishAndSync,
                               QQuickProfiler::SceneGraphPolishAndSyncAnimations);
        return;
    }

    const auto scProxyData =
            QRhi::updateSwapChainProxyData(QSGRhiSupport::instance()->rhiBackend(), window);

    qCDebug(QSG_LOG_RENDERLOOP, "- lock for sync");
    {
        const uint64_t serial = ++w->thread->lastPostedSyncSerial;
        w->thread->postEvent(WMSyncEvent(window, inExpose, scProxyData, serial));

        if (profileFrames)
            waitTime = timer.nsecsElapsed();
        Q_TRACE(QSG_wait_exit);
        Q_QUICK_SG_PROFILE_RECORD(QQuickProfiler::SceneGraphPolishAndSync,
                                  QQuickProfiler::SceneGraphPolishAndSyncWait);
        Q_TRACE(QSG_sync_entry);

        qCDebug(QSG_LOG_RENDERLOOP, "- waiting for sync");
        uint64_t observed = w->thread->syncAcknowledgedSerial.load(std::memory_order_acquire);
        while (observed < serial) {
            w->thread->syncAcknowledgedSerial.wait(observed, std::memory_order_acquire);
            observed = w->thread->syncAcknowledgedSerial.load(std::memory_order_acquire);
        }
        qCDebug(QSG_LOG_RENDERLOOP, "- sync done");

        Q_TRACE(QSG_sync_exit);
        Q_QUICK_SG_PROFILE_RECORD(QQuickProfiler::SceneGraphPolishAndSync,
                                  QQuickProfiler::SceneGraphPolishAndSyncSync);
    }

    if (profileFrames)
        syncTime = timer.nsecsElapsed();
    Q_TRACE(QSG_animations_entry);

    if (m_animation_timer == 0 && m_animation_driver->isRunning()) {
        auto advanceAnimations = [this, window = QPointer(window)] {
            qCDebug(QSG_LOG_RENDERLOOP, "- advancing animations");
            m_animation_driver->advance();
            qCDebug(QSG_LOG_RENDERLOOP, "- animations done..");
            if (window)
                window->requestUpdate();
            emit timeToIncubate();
        };

#if defined(Q_OS_APPLE)
        if (inExpose) {
            QMetaObject::invokeMethod(this, advanceAnimations, Qt::QueuedConnection);
        } else
#endif
        {
            advanceAnimations();
        }
    } else if (w->updateDuringSync) {
        const float vsyncMs = sg->vsyncIntervalForAnimationDriver(m_animation_driver);
        const qint64 frameElapsedMs = timer.elapsed();
        const int remaining = static_cast<int>(vsyncMs - frameElapsedMs) - 1;
        if (remaining > 1)
            QTimer::singleShot(remaining, Qt::PreciseTimer, w->window,
                               &QWindow::requestUpdate);
        else
            postUpdateRequest(w);
    }

    if (profileFrames) {
        qCDebug(QSG_LOG_TIME_RENDERLOOP, "[window %p][gui thread] Frame prepared, polish=%d ms, lock=%d ms, sync=%d ms, animations=%d ms",
                static_cast<void *>(window),
                nsecsToMillis(polishTime),
                nsecsToMillis(waitTime - polishTime),
                nsecsToMillis(syncTime - waitTime),
                nsecsToMillis(timer.nsecsElapsed() - syncTime));
    }

    Q_TRACE(QSG_animations_exit);
    Q_QUICK_SG_PROFILE_END(QQuickProfiler::SceneGraphPolishAndSync,
                           QQuickProfiler::SceneGraphPolishAndSyncAnimations);
}

bool QSGThreadedRenderLoop::event(QEvent *e)
{
    if (e->type() == QEvent::Timer) {
        Q_ASSERT(sg->isVSyncDependent(m_animation_driver));
        auto *te = static_cast<QTimerEvent *>(e);
        if (te->timerId() == m_animation_timer) {
            qCDebug(QSG_LOG_RENDERLOOP, "- ticking non-render thread timer");
            m_animation_driver->advance();
            emit timeToIncubate();
            return true;
        }
    }

    return QObject::event(e);
}

QImage QSGThreadedRenderLoop::grab(QQuickWindow *window)
{
    qCDebug(QSG_LOG_RENDERLOOP) << "grab()" << window;

    QPointer<QQuickWindow> safeWindow = window;
    Window *w = windowFor(window);
    const auto canGrab = [&] {
        return safeWindow && w && w->thread && w->thread->isRunning()
                && w->thread->active.load(std::memory_order_relaxed);
    };
    if (!canGrab())
        return QImage();

    if (!window->handle())
        window->create();

    w = safeWindow ? windowFor(safeWindow) : nullptr;
    if (!canGrab())
        return QImage();

    qCDebug(QSG_LOG_RENDERLOOP, "- polishing items");
    QQuickWindowPrivate *d = QQuickWindowPrivate::get(window);
    m_inPolish = true;
    d->polishItems();
    m_inPolish = false;

    w = safeWindow ? windowFor(safeWindow) : nullptr;
    if (!canGrab())
        return QImage();

    QImage result;
    auto isDone = std::make_shared<std::atomic<bool>>(false);
    qCDebug(QSG_LOG_RENDERLOOP, "- posting grab event");
    w->thread->postEvent(WMGrabEvent(window, &result, isDone));
    isDone->wait(false, std::memory_order_acquire);

    qCDebug(QSG_LOG_RENDERLOOP, "- grab complete");

    return result;
}

void QSGThreadedRenderLoop::postJob(QQuickWindow *window, QRunnable *job)
{
    Window *w = windowFor(window);
    if (w && w->thread && w->thread->isRunning() && w->thread->active.load(std::memory_order_relaxed)
            && !w->thread->surfaceAboutToBeDestroyed.load(std::memory_order_acquire))
        w->thread->postEvent(WMJobEvent(window, job));
    else
        delete job;
}

QT_END_NAMESPACE

#include "qsgthreadedrenderloop.moc"
#include "moc_qsgthreadedrenderloop_p.cpp"
