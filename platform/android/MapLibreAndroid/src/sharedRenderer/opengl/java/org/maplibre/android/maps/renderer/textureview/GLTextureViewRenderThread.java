package org.maplibre.android.maps.renderer.textureview;

import android.graphics.SurfaceTexture;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.view.TextureView;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.annotation.RequiresApi;
import androidx.annotation.UiThread;

import org.maplibre.android.log.Logger;
import org.maplibre.android.maps.MapView;
import org.maplibre.android.maps.renderer.egl.EGLConfigChooser;

import java.lang.ref.WeakReference;
import java.util.concurrent.atomic.AtomicLong;

import javax.microedition.khronos.egl.EGL10;
import javax.microedition.khronos.egl.EGL11;
import javax.microedition.khronos.egl.EGLConfig;
import javax.microedition.khronos.egl.EGLContext;
import javax.microedition.khronos.egl.EGLDisplay;
import javax.microedition.khronos.egl.EGLSurface;
import javax.microedition.khronos.opengles.GL10;

/**
 * The render thread is responsible for managing the communication between the
 * ui thread and the render thread it creates. Also, the EGL and GL contexts
 * are managed from here.
 */
public class GLTextureViewRenderThread extends TextureViewRenderThread {

  private static final long REVEAL_GATE_TIMEOUT_MS = 250L;
  private static final long AWAITING_LATCH_WATCHDOG_MS = 250L;

  private enum PresentationState {
    LIVE,
    HOLDING,
    ARMED_FOR_REVEAL,
    AWAITING_LATCH
  }

  @NonNull
  private final EGLHolder eglHolder;

  @NonNull
  private final Handler mainHandler = new Handler(Looper.getMainLooper());

  private boolean destroyContext;

  // Guarded by lock
  private PresentationState holdState = PresentationState.LIVE;
  private long armedUpdateGen;
  @Nullable
  private MapView.RevealSwapListener revealSwapListener;
  private boolean dirtyWhileHeld;
  private boolean waitingForPreHoldLiveLatch;
  private int revealToken;
  private int awaitingLatchToken;
  @Nullable
  private Runnable awaitingLatchWatchdog;

  /**
   * Create a render thread for the given TextureView / Maprenderer combination.
   *
   * @param textureView the TextureView
   * @param mapRenderer the MapRenderer
   */
  @UiThread
  public GLTextureViewRenderThread(@NonNull TextureView textureView, @NonNull TextureViewMapRenderer mapRenderer) {
    super(textureView, mapRenderer);
    this.eglHolder = new EGLHolder(new WeakReference<>(textureView), mapRenderer.isTranslucentSurface());
  }

  @Override
  @UiThread
  void holdPresentation() {
    Runnable watchdogToCancel = null;
    GatedSurfaceTexture gatedToRelease = null;
    synchronized (lock) {
      revealToken++;
      if (holdState == PresentationState.ARMED_FOR_REVEAL
          || holdState == PresentationState.AWAITING_LATCH) {
        watchdogToCancel = awaitingLatchWatchdog;
        awaitingLatchWatchdog = null;
        awaitingLatchToken++;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
          gatedToRelease = gatedSurfaceTexture;
        }
      }
      holdState = PresentationState.HOLDING;
      armedUpdateGen = 0L;
      revealSwapListener = null;
      waitingForPreHoldLiveLatch = false;
      lock.notifyAll();
    }
    if (watchdogToCancel != null) {
      mainHandler.removeCallbacks(watchdogToCancel);
    }
    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && gatedToRelease != null) {
      gatedToRelease.releaseGateAndFlush();
    }
  }

  @Override
  @UiThread
  void returnToPresentationHold() {
    holdPresentation();
  }

  @Override
  @UiThread
  void armRevealSwap(long armedGen, @NonNull MapView.RevealSwapListener listener) {
    Runnable watchdogToCancel = null;
    GatedSurfaceTexture gatedToRelease = null;
    synchronized (lock) {
      if (holdState == PresentationState.AWAITING_LATCH) {
        watchdogToCancel = awaitingLatchWatchdog;
        awaitingLatchWatchdog = null;
        awaitingLatchToken++;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
          gatedToRelease = gatedSurfaceTexture;
        }
      }
      revealToken++;
      holdState = PresentationState.ARMED_FOR_REVEAL;
      armedUpdateGen = armedGen;
      revealSwapListener = listener;
      waitingForPreHoldLiveLatch = false;
      requestRender = true;
      lock.notifyAll();
    }
    if (watchdogToCancel != null) {
      mainHandler.removeCallbacks(watchdogToCancel);
    }
    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && gatedToRelease != null) {
      gatedToRelease.releaseGateAndFlush();
    }
  }

  @Override
  @UiThread
  boolean flushRevealToTextureView() {
    if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) {
      return false;
    }
    GatedSurfaceTexture gated;
    synchronized (lock) {
      gated = gatedSurfaceTexture;
    }
    return gated != null && gated.flushRevealToTextureView();
  }

  @Override
  void releasePresentation(boolean requestRepaint) {
    Runnable watchdogToCancel;
    GatedSurfaceTexture gatedToRelease = null;
    MapView.RevealSwapListener externalListener = null;
    final int notifyToken;
    synchronized (lock) {
      watchdogToCancel = awaitingLatchWatchdog;
      awaitingLatchWatchdog = null;
      awaitingLatchToken++;
      revealToken++;
      notifyToken = revealToken;
      boolean wasDirty = dirtyWhileHeld;
      boolean wasNonLive = holdState != PresentationState.LIVE;
      if (!requestRepaint
          && (holdState == PresentationState.ARMED_FOR_REVEAL
              || holdState == PresentationState.AWAITING_LATCH)) {
        externalListener = revealSwapListener;
      }
      holdState = PresentationState.LIVE;
      armedUpdateGen = 0L;
      revealSwapListener = null;
      dirtyWhileHeld = false;
      waitingForPreHoldLiveLatch = false;
      if (requestRepaint && wasDirty) {
        requestRender = true;
      }
      if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
        gatedToRelease = gatedSurfaceTexture;
      }
      if (wasNonLive || (requestRepaint && wasDirty)) {
        lock.notifyAll();
      }
    }
    if (watchdogToCancel != null) {
      mainHandler.removeCallbacks(watchdogToCancel);
    }
    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && gatedToRelease != null) {
      gatedToRelease.releaseGateAndFlush();
      if (!requestRepaint) {
        gatedToRelease.clearLiveFramePending();
      }
    }
    if (externalListener != null) {
      final MapView.RevealSwapListener toNotify = externalListener;
      if (Looper.myLooper() == Looper.getMainLooper()) {
        toNotify.onPresentationReleasedExternally();
      } else {
        mainHandler.post(() -> {
          synchronized (lock) {
            if (revealToken != notifyToken) {
              return;
            }
          }
          toNotify.onPresentationReleasedExternally();
        });
      }
    }
  }

  @Override
  @UiThread
  boolean isPresentationGateCaptured() {
    if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) {
      return false;
    }
    GatedSurfaceTexture gated;
    synchronized (lock) {
      gated = gatedSurfaceTexture;
    }
    return gated != null && gated.isListenerCaptured();
  }

  @Override
  @UiThread
  public void onSurfaceTextureUpdated(SurfaceTexture surfaceTexture) {
    Runnable watchdogToCancel = null;
    synchronized (lock) {
      if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && gatedSurfaceTexture != null) {
        gatedSurfaceTexture.markTextureUpdated();
      }
      if (holdState == PresentationState.AWAITING_LATCH) {
        watchdogToCancel = awaitingLatchWatchdog;
        awaitingLatchWatchdog = null;
        awaitingLatchToken++;
        revealToken++;
        holdState = PresentationState.LIVE;
        revealSwapListener = null;
        dirtyWhileHeld = false;
        waitingForPreHoldLiveLatch = false;
        lock.notifyAll();
      } else if (holdState == PresentationState.ARMED_FOR_REVEAL && waitingForPreHoldLiveLatch) {
        waitingForPreHoldLiveLatch = false;
        requestRender = true;
        lock.notifyAll();
      }
    }
    if (watchdogToCancel != null) {
      mainHandler.removeCallbacks(watchdogToCancel);
    }
  }

  // Thread implementation

  @Override
  public void run() {
    try {

      while (true) {
        Runnable event = null;
        boolean initializeEGL = false;
        boolean recreateSurface = false;
        int w = -1;
        int h = -1;

        // Guarded block
        synchronized (lock) {
          while (true) {

            if (shouldExit) {
              return;
            }

            // If any events are scheduled, pop one for processing
            if (!eventQueue.isEmpty()) {
              event = eventQueue.remove(0);
              break;
            }

            if (destroySurface) {
              eglHolder.destroySurface();
              destroySurface = false;
              this.hasNativeSurface = false;
              lock.notifyAll();
              break;
            }

            if (destroyContext) {
              eglHolder.destroyContext();
              destroyContext = false;
              break;
            }

            if (surfaceTexture != null && !paused && requestRender
                && holdState != PresentationState.AWAITING_LATCH) {

              w = width;
              h = height;

              // Initialize EGL if needed
              if (eglHolder.eglContext == EGL10.EGL_NO_CONTEXT) {
                this.hasNativeSurface = true;
                initializeEGL = true;
                break;
              }

              // (re-)Initialize EGL Surface if needed
              if (eglHolder.eglSurface == EGL10.EGL_NO_SURFACE) {
                this.hasNativeSurface = true;
                recreateSurface = true;
                break;
              }

              // Reset the request render flag now, so we can catch new requests
              // while rendering
              requestRender = false;

              // Break the guarded loop and continue to process
              break;
            }


            // Wait until needed
            lock.wait();

          } // end guarded while loop

        } // end guarded block

        // Run event, if any
        if (event != null) {
          event.run();
          continue;
        }

        GL10 gl = eglHolder.createGL();

        // Initialize EGL
        if (initializeEGL) {
          eglHolder.prepare();
          synchronized (lock) {
            if (!eglHolder.createSurface()) {
              // Cleanup the surface if one could not be created
              // and wait for another to be ready.
              destroySurface = true;
              continue;
            }
          }
          mapRenderer.onSurfaceCreated(null);
          mapRenderer.onSurfaceChanged(w, h);
          continue;
        }

        // If the surface size has changed inform the map renderer.
        if (recreateSurface) {
          synchronized (lock) {
            eglHolder.createSurface();
          }
          mapRenderer.onSurfaceChanged(w, h);
          continue;
        }

        if (sizeChanged) {
          mapRenderer.onSurfaceChanged(w, h);
          sizeChanged = false;
          continue;
        }

        // Don't continue without a surface
        if (eglHolder.eglSurface == EGL10.EGL_NO_SURFACE) {
          continue;
        }

        // Time to render a frame
        long renderedGen = mapRenderer.onDrawFrameWithGeneration();

        int currentRevealToken = 0;
        int currentLatchToken = 0;
        MapView.RevealSwapListener currentListener = null;
        MapView.RevealSwapListener externalFallbackListener = null;
        int externalFallbackToken = 0;
        GatedSurfaceTexture currentGatedSt = null;
        boolean skipSwap = false;
        boolean performGatedRevealSwap = false;

        synchronized (lock) {
          if (holdState == PresentationState.HOLDING) {
            dirtyWhileHeld = true;
            skipSwap = true;
          } else if (holdState == PresentationState.AWAITING_LATCH) {
            skipSwap = true;
          } else if (holdState == PresentationState.ARMED_FOR_REVEAL) {
            GatedSurfaceTexture gated = Build.VERSION.SDK_INT >= Build.VERSION_CODES.O
                ? gatedSurfaceTexture
                : null;
            if (renderedGen <= 0L || renderedGen < armedUpdateGen) {
              // A8: armed update generation not yet consumed; skip swap and wait for next render.
              dirtyWhileHeld = true;
              skipSwap = true;
            } else if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O
                && gated != null
                && gated.isLiveFramePending()) {
              // A1: pre-hold live frame still pending onSurfaceTextureUpdated; wait via callback.
              dirtyWhileHeld = true;
              waitingForPreHoldLiveLatch = true;
              skipSwap = true;
            } else if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O
                && gated != null
                && gated.isListenerCaptured()) {
              holdState = PresentationState.AWAITING_LATCH;
              awaitingLatchToken++;
              currentLatchToken = awaitingLatchToken;
              currentRevealToken = revealToken;
              currentListener = revealSwapListener;
              currentGatedSt = gated;
              waitingForPreHoldLiveLatch = false;
              performGatedRevealSwap = true;
            } else {
              externalFallbackListener = revealSwapListener;
              revealToken++;
              externalFallbackToken = revealToken;
              holdState = PresentationState.LIVE;
              armedUpdateGen = 0L;
              revealSwapListener = null;
              dirtyWhileHeld = false;
              waitingForPreHoldLiveLatch = false;
              lock.notifyAll();
            }
          }
        }

        if (externalFallbackListener != null) {
          final MapView.RevealSwapListener toNotify = externalFallbackListener;
          final int token = externalFallbackToken;
          mainHandler.post(() -> {
            synchronized (lock) {
              if (revealToken != token) {
                return;
              }
            }
            toNotify.onPresentationReleasedExternally();
          });
        }

        if (skipSwap) {
          continue;
        }

        if (performGatedRevealSwap && Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
          performArmedRevealSwap(
              renderedGen,
              currentRevealToken,
              currentLatchToken,
              currentListener,
              currentGatedSt);
          continue;
        }

        // Swap and check the result
        int swapError = eglHolder.swap();
        handleSwapError(swapError);

      }

    } catch (InterruptedException err) {
      // To be expected
    } finally {
      // Cleanup
      eglHolder.cleanup();

      // Signal we're done
      Runnable watchdogToCancel;
      synchronized (lock) {
        watchdogToCancel = awaitingLatchWatchdog;
        awaitingLatchWatchdog = null;
        awaitingLatchToken++;
        revealToken++;
        holdState = PresentationState.LIVE;
        revealSwapListener = null;
        this.hasNativeSurface = false;
        this.exited = true;
        lock.notifyAll();
      }
      if (watchdogToCancel != null) {
        mainHandler.removeCallbacks(watchdogToCancel);
      }
    }
  }

  @RequiresApi(Build.VERSION_CODES.O)
  private void performArmedRevealSwap(final long renderedGen,
                                      final int myRevealToken,
                                      final int myLatchToken,
                                      @Nullable final MapView.RevealSwapListener listener,
                                      @NonNull final GatedSurfaceTexture gatedSt) {
    final AtomicLong swapMonotonicNanos = new AtomicLong(0L);

    final Runnable onFrameIntercepted = () -> {
      MapView.RevealSwapListener activeListener;
      synchronized (lock) {
        if (revealToken != myRevealToken) {
          return;
        }
        activeListener = listener;
      }
      if (activeListener != null) {
        long monoNs = swapMonotonicNanos.get();
        if (monoNs == 0L) {
          monoNs = System.nanoTime();
        }
        activeListener.onRevealFrameSwapped(renderedGen, monoNs);
      }
    };

    final Runnable onGateTimeout = () -> {
      Runnable watchdogToCancel;
      MapView.RevealSwapListener activeListener;
      synchronized (lock) {
        if (revealToken != myRevealToken) {
          return;
        }
        watchdogToCancel = awaitingLatchWatchdog;
        awaitingLatchWatchdog = null;
        awaitingLatchToken++;
        revealToken++;
        holdState = PresentationState.LIVE;
        revealSwapListener = null;
        dirtyWhileHeld = false;
        waitingForPreHoldLiveLatch = false;
        activeListener = listener;
        lock.notifyAll();
      }
      if (watchdogToCancel != null) {
        mainHandler.removeCallbacks(watchdogToCancel);
      }
      if (activeListener != null) {
        activeListener.onRevealGateTimeout();
      }
    };

    // Arm the SurfaceTexture gate under lock strictly BEFORE eglSwapBuffers() so a concurrent
    // releasePresentation() or holdPresentation() cannot run releaseGateAndFlush() before
    // armRevealGate(). Lock order is strictly lock -> gateLock.
    boolean plainSwap = false;
    synchronized (lock) {
      if (revealToken == myRevealToken) {
        gatedSt.armRevealGate(REVEAL_GATE_TIMEOUT_MS, onFrameIntercepted, onGateTimeout);
      } else if (holdState == PresentationState.LIVE) {
        plainSwap = true;
      } else if (holdState == PresentationState.HOLDING) {
        dirtyWhileHeld = true;
        return;
      } else {
        return;
      }
    }

    if (plainSwap) {
      int swapError = eglHolder.swap();
      handleSwapError(swapError);
      return;
    }

    final int swapError = eglHolder.swap();
    if (swapError != EGL10.EGL_SUCCESS) {
      // A6: release gate cleanly (marshaled to main thread) and notify listener of swap failure.
      gatedSt.releaseGateAndFlush();
      Runnable watchdogToCancel = null;
      boolean shouldNotify = false;
      int notifyToken = 0;
      synchronized (lock) {
        if (revealToken == myRevealToken) {
          watchdogToCancel = awaitingLatchWatchdog;
          awaitingLatchWatchdog = null;
          awaitingLatchToken++;
          revealToken++;
          notifyToken = revealToken;
          holdState = PresentationState.LIVE;
          revealSwapListener = null;
          dirtyWhileHeld = false;
          waitingForPreHoldLiveLatch = false;
          shouldNotify = listener != null;
          lock.notifyAll();
        }
      }
      if (watchdogToCancel != null) {
        mainHandler.removeCallbacks(watchdogToCancel);
      }
      if (shouldNotify) {
        final int token = notifyToken;
        mainHandler.post(() -> {
          synchronized (lock) {
            if (revealToken != token) {
              return;
            }
          }
          listener.onRevealSwapFailed(swapError);
        });
      }
      handleSwapError(swapError);
      return;
    }

    swapMonotonicNanos.set(System.nanoTime());

    // A2: arm a 250 ms AWAITING_LATCH watchdog on mainHandler if still waiting for latch.
    final Runnable watchdog = () -> handleAwaitingLatchTimeout(myLatchToken);
    boolean scheduleWatchdog = false;
    synchronized (lock) {
      if (holdState == PresentationState.AWAITING_LATCH && awaitingLatchToken == myLatchToken) {
        awaitingLatchWatchdog = watchdog;
        scheduleWatchdog = true;
      }
    }
    if (scheduleWatchdog) {
      mainHandler.postDelayed(watchdog, AWAITING_LATCH_WATCHDOG_MS);
    }
  }

  private void handleAwaitingLatchTimeout(int token) {
    MapView.RevealSwapListener activeListener;
    GatedSurfaceTexture gatedToRelease = null;
    synchronized (lock) {
      if (holdState != PresentationState.AWAITING_LATCH || awaitingLatchToken != token) {
        return;
      }
      awaitingLatchWatchdog = null;
      awaitingLatchToken++;
      revealToken++;
      holdState = PresentationState.LIVE;
      activeListener = revealSwapListener;
      revealSwapListener = null;
      dirtyWhileHeld = false;
      waitingForPreHoldLiveLatch = false;
      if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
        gatedToRelease = gatedSurfaceTexture;
      }
      lock.notifyAll();
    }
    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && gatedToRelease != null) {
      gatedToRelease.releaseGateAndFlush();
      gatedToRelease.clearLiveFramePending();
    }
    if (activeListener != null) {
      activeListener.onRevealGateTimeout();
    }
  }

  private void handleSwapError(int swapError) {
    switch (swapError) {
      case EGL10.EGL_SUCCESS:
        break;
      case EGL11.EGL_CONTEXT_LOST:
        Logger.w(TAG, "Context lost. Waiting for re-aquire");
        synchronized (lock) {
          surfaceTexture = null;
          destroySurface = true;
          destroyContext = true;
        }
        break;
      default:
        Logger.w(TAG, String.format("eglSwapBuffer error: %s. Waiting or new surface", swapError));
        // Probably lost the surface. Clear the current one and
        // wait for a new one to be set
        synchronized (lock) {
          surfaceTexture = null;
          destroySurface = true;
        }
        break;
    }
  }

  /**
   * Holds the EGL state and offers methods to mutate it.
   */
  private static class EGLHolder {
    private static final int EGL_CONTEXT_CLIENT_VERSION = 0x3098;
    private final WeakReference<TextureView> textureViewWeakRef;
    private boolean translucentSurface;

    private EGL10 egl;
    @Nullable
    private EGLConfig eglConfig;
    private EGLDisplay eglDisplay = EGL10.EGL_NO_DISPLAY;
    private EGLContext eglContext = EGL10.EGL_NO_CONTEXT;
    private EGLSurface eglSurface = EGL10.EGL_NO_SURFACE;

    EGLHolder(WeakReference<TextureView> textureViewWeakRef, boolean translucentSurface) {
      this.textureViewWeakRef = textureViewWeakRef;
      this.translucentSurface = translucentSurface;
    }

    void prepare() {
      this.egl = (EGL10) EGLContext.getEGL();

      // Only re-initialize display when needed
      if (eglDisplay == EGL10.EGL_NO_DISPLAY) {
        this.eglDisplay = egl.eglGetDisplay(EGL10.EGL_DEFAULT_DISPLAY);

        if (eglDisplay == EGL10.EGL_NO_DISPLAY) {
          throw new RuntimeException("eglGetDisplay failed");
        }

        int[] version = new int[2];
        if (!egl.eglInitialize(eglDisplay, version)) {
          throw new RuntimeException("eglInitialize failed");
        }
      }

      if (textureViewWeakRef == null) {
        // No texture view present
        eglConfig = null;
        eglContext = EGL10.EGL_NO_CONTEXT;
      } else if (eglContext == EGL10.EGL_NO_CONTEXT) {
        eglConfig = new EGLConfigChooser(translucentSurface).chooseConfig(egl, eglDisplay);
        int[] attrib_list = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL10.EGL_NONE};
        eglContext = egl.eglCreateContext(eglDisplay, eglConfig, EGL10.EGL_NO_CONTEXT, attrib_list);
      }

      if (eglContext == EGL10.EGL_NO_CONTEXT) {
        throw new RuntimeException("createContext");
      }
    }

    @NonNull
    GL10 createGL() {
      return (GL10) eglContext.getGL();
    }

    boolean createSurface() {
      // The window size has changed, so we need to create a new surface.
      destroySurface();

      // Create an EGL surface we can render into.
      TextureView view = textureViewWeakRef.get();
      if (view != null && view.getSurfaceTexture() != null) {
        int[] surfaceAttribs = {EGL10.EGL_NONE};
        eglSurface = egl.eglCreateWindowSurface(eglDisplay, eglConfig, view.getSurfaceTexture(), surfaceAttribs);
      } else {
        eglSurface = EGL10.EGL_NO_SURFACE;
      }

      if (eglSurface == null || eglSurface == EGL10.EGL_NO_SURFACE) {
        int error = egl.eglGetError();
        if (error == EGL10.EGL_BAD_NATIVE_WINDOW) {
          Logger.e(TAG, "createWindowSurface returned EGL_BAD_NATIVE_WINDOW.");
        }
        return false;
      }

      return makeCurrent();
    }

    boolean makeCurrent() {
      if (!egl.eglMakeCurrent(eglDisplay, eglSurface, eglSurface, eglContext)) {
        // Could not make the context current, probably because the underlying
        // SurfaceView surface has been destroyed.
        Logger.w(TAG, String.format("eglMakeCurrent: %s", egl.eglGetError()));
        return false;
      }

      return true;
    }

    int swap() {
      if (!egl.eglSwapBuffers(eglDisplay, eglSurface)) {
        return egl.eglGetError();
      }
      return EGL10.EGL_SUCCESS;
    }

    private void destroySurface() {
      if (eglSurface == EGL10.EGL_NO_SURFACE) {
        return;
      }

      if (!egl.eglDestroySurface(eglDisplay, eglSurface)) {
        Logger.w(TAG, String.format("Could not destroy egl surface. Display %s, Surface %s", eglDisplay, eglSurface));
      }

      eglSurface = EGL10.EGL_NO_SURFACE;
    }

    private void destroyContext() {
      if (eglContext == EGL10.EGL_NO_CONTEXT) {
        return;
      }

      if (!egl.eglDestroyContext(eglDisplay, eglContext)) {
        Logger.w(TAG, String.format("Could not destroy egl context. Display %s, Context %s", eglDisplay, eglContext));
      }

      eglContext = EGL10.EGL_NO_CONTEXT;
    }

    private void terminate() {
      if (eglDisplay == EGL10.EGL_NO_DISPLAY) {
        return;
      }

      if (!egl.eglTerminate(eglDisplay)) {
        Logger.w(TAG, String.format("Could not terminate egl. Display %s", eglDisplay));
      }
      eglDisplay = EGL10.EGL_NO_DISPLAY;
    }

    void cleanup() {
      destroySurface();
      destroyContext();
      terminate();
    }
  }
}
