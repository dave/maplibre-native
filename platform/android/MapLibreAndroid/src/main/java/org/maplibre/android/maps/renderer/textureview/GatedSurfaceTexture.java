package org.maplibre.android.maps.renderer.textureview;

import android.graphics.SurfaceTexture;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.annotation.RequiresApi;

/**
 * Detached {@link SurfaceTexture} subclass that captures {@link android.view.TextureView}'s
 * internal {@link OnFrameAvailableListener} via normal Java virtual dispatch (zero reflection)
 * and supports one-shot gating of a reveal swap until the UI framework flushes it in the same
 * compositor frame.
 * <p>
 * Default mode is {@link GateState#PASS_THROUGH}: normal panning, resize, rotation, and first
 * frame pass directly through with zero gating overhead.
 */
@RequiresApi(Build.VERSION_CODES.O)
class GatedSurfaceTexture extends SurfaceTexture {

  enum GateState {
    PASS_THROUGH,
    GATE_ARMED,
    FRAME_INTERCEPTED,
    CONSUME_ONE_STALE_EVENT
  }

  private final Object gateLock = new Object();
  private final Handler mainHandler;
  private final OnFrameAvailableListener frameAvailableWrapper = this::handleFrameAvailable;

  // Guarded by gateLock
  @Nullable
  private OnFrameAvailableListener capturedListener;
  private boolean listenerAttached;
  @Nullable
  private Runnable onFirstListenerCaptured;
  private boolean firstListenerNotified;
  @Nullable
  private Runnable onListenerDetached;
  private boolean liveFramePending;
  private GateState state = GateState.PASS_THROUGH;
  @Nullable
  private Runnable pendingOnFrameIntercepted;
  @Nullable
  private Runnable pendingOnTimeout;
  @Nullable
  private Runnable timeoutRunnable;
  private int activeGateToken;

  GatedSurfaceTexture(boolean singleBufferMode) {
    this(singleBufferMode, new Handler(Looper.getMainLooper()));
  }

  GatedSurfaceTexture(boolean singleBufferMode, @NonNull Handler mainHandler) {
    super(singleBufferMode);
    this.mainHandler = mainHandler;
  }

  void setOnFirstListenerCaptured(@Nullable Runnable callback) {
    boolean fireNow = false;
    synchronized (gateLock) {
      onFirstListenerCaptured = callback;
      if (callback != null && listenerAttached && !firstListenerNotified) {
        firstListenerNotified = true;
        fireNow = true;
      }
    }
    if (fireNow) {
      callback.run();
    }
  }

  void setOnListenerDetached(@Nullable Runnable callback) {
    synchronized (gateLock) {
      onListenerDetached = callback;
    }
  }

  /**
   * Delegates strictly to the 2-arg overload so virtual dispatch from
   * {@code super.setOnFrameAvailableListener(listener)} can never cause recursion (A9).
   */
  @Override
  public void setOnFrameAvailableListener(@Nullable OnFrameAvailableListener listener) {
    setOnFrameAvailableListener(listener, null);
  }

  @Override
  public void setOnFrameAvailableListener(@Nullable OnFrameAvailableListener listener,
                                          @Nullable Handler handler) {
    if (listener == null) {
      Runnable timeoutToCancel;
      Runnable detachedCallback;
      synchronized (gateLock) {
        capturedListener = null;
        listenerAttached = false;
        liveFramePending = false;
        timeoutToCancel = timeoutRunnable;
        timeoutRunnable = null;
        pendingOnFrameIntercepted = null;
        pendingOnTimeout = null;
        activeGateToken++;
        state = GateState.PASS_THROUGH;
        detachedCallback = onListenerDetached;
      }
      if (timeoutToCancel != null) {
        mainHandler.removeCallbacks(timeoutToCancel);
      }
      super.setOnFrameAvailableListener(null, handler);
      if (detachedCallback != null) {
        detachedCallback.run();
      }
      return;
    }

    Runnable firstCapturedCallback = null;
    synchronized (gateLock) {
      capturedListener = listener;
      listenerAttached = true;
      if (onFirstListenerCaptured != null && !firstListenerNotified) {
        firstListenerNotified = true;
        firstCapturedCallback = onFirstListenerCaptured;
      }
    }

    super.setOnFrameAvailableListener(frameAvailableWrapper, handler);

    if (firstCapturedCallback != null) {
      firstCapturedCallback.run();
    }
  }

  boolean isListenerCaptured() {
    synchronized (gateLock) {
      return capturedListener != null && listenerAttached;
    }
  }

  boolean isLiveFramePending() {
    synchronized (gateLock) {
      return liveFramePending;
    }
  }

  void markTextureUpdated() {
    synchronized (gateLock) {
      liveFramePending = false;
    }
  }

  GateState getGateState() {
    synchronized (gateLock) {
      return state;
    }
  }

  /**
   * Arms the one-shot reveal gate before {@code eglSwapBuffers()}.
   * <p>
   * When native {@code postEventFromNative} delivers {@code onFrameAvailable}, the gate
   * transitions to {@link GateState#FRAME_INTERCEPTED} and invokes {@code onFrameIntercepted}
   * on the main thread (never before {@code onFrameAvailable} is actually intercepted, B4).
   * If neither interception nor flush completes within {@code timeoutMs}, the gate auto-releases
   * and invokes {@code onTimeout} on the main thread.
   */
  void armRevealGate(long timeoutMs,
                     @Nullable Runnable onFrameIntercepted,
                     @Nullable Runnable onTimeout) {
    Runnable previousTimeout;
    final Runnable scheduledTimeout;
    synchronized (gateLock) {
      previousTimeout = timeoutRunnable;
      activeGateToken++;
      final int token = activeGateToken;
      state = GateState.GATE_ARMED;
      pendingOnFrameIntercepted = onFrameIntercepted;
      pendingOnTimeout = onTimeout;
      scheduledTimeout = () -> handleGateTimeout(token);
      timeoutRunnable = scheduledTimeout;
    }
    if (previousTimeout != null) {
      mainHandler.removeCallbacks(previousTimeout);
    }
    mainHandler.postDelayed(scheduledTimeout, timeoutMs);
  }

  /**
   * Cancels the gate safety timeout, verifies {@link GateState#FRAME_INTERCEPTED}, transitions
   * back to {@link GateState#PASS_THROUGH}, and synchronously invokes the captured
   * {@link android.view.TextureView} listener on the main thread.
   */
  boolean flushRevealToTextureView() {
    OnFrameAvailableListener target;
    Runnable timeoutToCancel;
    synchronized (gateLock) {
      if (state != GateState.FRAME_INTERCEPTED) {
        return false;
      }
      state = GateState.PASS_THROUGH;
      timeoutToCancel = timeoutRunnable;
      timeoutRunnable = null;
      pendingOnFrameIntercepted = null;
      pendingOnTimeout = null;
      activeGateToken++;
      target = listenerAttached ? capturedListener : null;
      if (target != null) {
        liveFramePending = true;
      }
    }
    if (timeoutToCancel != null) {
      mainHandler.removeCallbacks(timeoutToCancel);
    }
    if (target != null) {
      deliverToListener(target);
      return true;
    }
    return false;
  }

  /**
   * Clears {@code liveFramePending} when a latch watchdog times out or presentation is released
   * while invisible/resized so the next armed reveal does not stall waiting for a latch that will
   * never arrive.
   */
  void clearLiveFramePending() {
    synchronized (gateLock) {
      liveFramePending = false;
    }
  }

  /**
   * Idempotent abort / escape hatch. Cancels any pending safety timeout.
   * <ul>
   *   <li>If {@link GateState#FRAME_INTERCEPTED}: transitions to {@link GateState#PASS_THROUGH}
   *       and flushes {@code capturedListener} (marshaled to main thread if called off-main, A6).</li>
   *   <li>If {@link GateState#GATE_ARMED}: transitions to {@link GateState#CONSUME_ONE_STALE_EVENT}
   *       so the delayed native callback cannot trigger a duplicate update (A10).</li>
   * </ul>
   */
  void releaseGateAndFlush() {
    OnFrameAvailableListener flushTarget = null;
    Runnable timeoutToCancel;
    synchronized (gateLock) {
      timeoutToCancel = timeoutRunnable;
      timeoutRunnable = null;
      pendingOnFrameIntercepted = null;
      pendingOnTimeout = null;
      activeGateToken++;

      if (state == GateState.FRAME_INTERCEPTED) {
        state = GateState.PASS_THROUGH;
        if (listenerAttached && capturedListener != null) {
          liveFramePending = true;
          flushTarget = capturedListener;
        }
      } else if (state == GateState.GATE_ARMED) {
        state = GateState.CONSUME_ONE_STALE_EVENT;
      }
    }
    if (timeoutToCancel != null) {
      mainHandler.removeCallbacks(timeoutToCancel);
    }
    if (flushTarget != null) {
      deliverToListener(flushTarget);
    }
  }

  @Override
  public void release() {
    Runnable timeoutToCancel;
    synchronized (gateLock) {
      timeoutToCancel = timeoutRunnable;
      timeoutRunnable = null;
      pendingOnFrameIntercepted = null;
      pendingOnTimeout = null;
      liveFramePending = false;
      listenerAttached = false;
      capturedListener = null;
      activeGateToken++;
      state = GateState.PASS_THROUGH;
    }
    if (timeoutToCancel != null) {
      mainHandler.removeCallbacks(timeoutToCancel);
    }
    super.release();
  }

  /**
   * Package-private entry point used by {@link #frameAvailableWrapper} and JVM unit tests
   * simulating native {@code postEventFromNative} delivery.
   */
  void handleFrameAvailable(@NonNull SurfaceTexture surfaceTexture) {
    OnFrameAvailableListener passThroughTarget = null;
    Runnable interceptedCallback = null;

    synchronized (gateLock) {
      switch (state) {
        case PASS_THROUGH:
          if (listenerAttached && capturedListener != null) {
            liveFramePending = true;
            passThroughTarget = capturedListener;
          }
          break;
        case GATE_ARMED:
          state = GateState.FRAME_INTERCEPTED;
          interceptedCallback = pendingOnFrameIntercepted;
          pendingOnFrameIntercepted = null;
          break;
        case FRAME_INTERCEPTED:
          // Already holding an intercepted reveal frame; wait for flush or timeout.
          break;
        case CONSUME_ONE_STALE_EVENT:
          // A10: swallow the single delayed callback from an aborted/timed-out GATE_ARMED swap.
          state = GateState.PASS_THROUGH;
          break;
      }
    }

    if (interceptedCallback != null) {
      final Runnable callback = interceptedCallback;
      if (isMainThread()) {
        callback.run();
      } else {
        mainHandler.post(callback);
      }
      return;
    }

    if (passThroughTarget != null) {
      passThroughTarget.onFrameAvailable(surfaceTexture);
    }
  }

  private void handleGateTimeout(int token) {
    OnFrameAvailableListener flushTarget = null;
    Runnable timeoutCallback;
    synchronized (gateLock) {
      if (token != activeGateToken) {
        return;
      }
      timeoutRunnable = null;
      pendingOnFrameIntercepted = null;
      timeoutCallback = pendingOnTimeout;
      pendingOnTimeout = null;
      activeGateToken++;

      if (state == GateState.FRAME_INTERCEPTED) {
        state = GateState.PASS_THROUGH;
        if (listenerAttached && capturedListener != null) {
          liveFramePending = true;
          flushTarget = capturedListener;
        }
      } else if (state == GateState.GATE_ARMED) {
        state = GateState.CONSUME_ONE_STALE_EVENT;
      } else {
        return;
      }
    }

    if (flushTarget != null) {
      flushTarget.onFrameAvailable(this);
    }
    if (timeoutCallback != null) {
      timeoutCallback.run();
    }
  }

  private void deliverToListener(@NonNull final OnFrameAvailableListener listener) {
    if (isMainThread()) {
      listener.onFrameAvailable(this);
    } else {
      mainHandler.post(() -> listener.onFrameAvailable(GatedSurfaceTexture.this));
    }
  }

  private boolean isMainThread() {
    Looper mainLooper = mainHandler.getLooper();
    return mainLooper != null && mainLooper.isCurrentThread();
  }
}
