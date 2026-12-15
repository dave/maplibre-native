package org.maplibre.android.maps.renderer.textureview;

import android.graphics.SurfaceTexture;
import android.os.Build;
import android.view.TextureView;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.annotation.RequiresApi;
import androidx.annotation.UiThread;

import org.maplibre.android.maps.MapView;

import java.lang.ref.WeakReference;
import java.util.LinkedList;

/**
 * The render thread is responsible for managing the communication between the
 * ui thread and the render thread it creates
 */
abstract class TextureViewRenderThread extends Thread implements TextureView.SurfaceTextureListener {

  protected static final String TAG = "Mbgl-TextureViewRenderThread";

  @NonNull
  protected final TextureViewMapRenderer mapRenderer;

  @NonNull
  protected final WeakReference<TextureView> textureViewWeakRef;

  // Lock used for synchronization
  protected final Object lock = new Object();

  // Guarded by lock
  protected final LinkedList<Runnable> eventQueue = new LinkedList<>();
  @Nullable
  protected SurfaceTexture surfaceTexture;
  @Nullable
  protected GatedSurfaceTexture gatedSurfaceTexture;
  protected boolean hasNativeSurface;
  protected int width;
  protected int height;
  protected boolean requestRender;
  protected boolean sizeChanged;
  protected boolean paused;
  protected boolean destroySurface;
  protected boolean shouldExit;
  protected boolean exited;

  /**
   * Create a render thread for the given TextureView / Maprenderer combination.
   *
   * @param textureView the TextureView
   * @param mapRenderer the MapRenderer
   */
  @UiThread
  TextureViewRenderThread(@NonNull TextureView textureView, @NonNull TextureViewMapRenderer mapRenderer) {
    this.textureViewWeakRef = new WeakReference<>(textureView);
    textureView.setOpaque(!mapRenderer.isTranslucentSurface());
    textureView.setSurfaceTextureListener(this);
    this.mapRenderer = mapRenderer;
    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
      installGatedSurfaceTexture(textureView, 0, 0);
    }
  }

  @RequiresApi(Build.VERSION_CODES.O)
  @UiThread
  private void installGatedSurfaceTexture(@NonNull final TextureView textureView,
                                          final int fallbackWidth,
                                          final int fallbackHeight) {
    final GatedSurfaceTexture fresh = new GatedSurfaceTexture(false);
    synchronized (lock) {
      if (gatedSurfaceTexture != null) {
        gatedSurfaceTexture.setOnFirstListenerCaptured(null);
        gatedSurfaceTexture.setOnListenerDetached(null);
      }
      gatedSurfaceTexture = fresh;
    }

    fresh.setOnListenerDetached(() -> releasePresentation(false));
    fresh.setOnFirstListenerCaptured(() -> {
      TextureView view = textureViewWeakRef.get();
      int targetWidth = (view != null && view.getWidth() > 0) ? view.getWidth() : fallbackWidth;
      int targetHeight = (view != null && view.getHeight() > 0) ? view.getHeight() : fallbackHeight;
      if (targetWidth > 0 && targetHeight > 0) {
        fresh.setDefaultBufferSize(targetWidth, targetHeight);
        onSurfaceTextureAvailable(fresh, targetWidth, targetHeight);
      }
    });

    textureView.setSurfaceTexture(fresh);
  }

  // SurfaceTextureListener methods

  @UiThread
  @Override
  public void onSurfaceTextureAvailable(final SurfaceTexture surfaceTexture, final int width, final int height) {
    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && !(surfaceTexture instanceof GatedSurfaceTexture)) {
      // A4: TextureView.destroyHardwareResources() (e.g. after TRIM_MEMORY_UI_HIDDEN) recreated a
      // stock SurfaceTexture while still attached; replace it with a fresh GatedSurfaceTexture.
      TextureView view = textureViewWeakRef.get();
      if (view != null) {
        installGatedSurfaceTexture(view, width, height);
        return;
      }
    }

    synchronized (lock) {
      if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && surfaceTexture instanceof GatedSurfaceTexture) {
        this.gatedSurfaceTexture = (GatedSurfaceTexture) surfaceTexture;
        this.gatedSurfaceTexture.markTextureUpdated();
      }
      this.surfaceTexture = surfaceTexture;
      this.width = width;
      this.height = height;
      this.requestRender = true;
      lock.notifyAll();
    }
  }

  @Override
  @UiThread
  public void onSurfaceTextureSizeChanged(SurfaceTexture surfaceTexture, final int width, final int height) {
    releasePresentation(false);
    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && surfaceTexture instanceof GatedSurfaceTexture) {
      ((GatedSurfaceTexture) surfaceTexture).setDefaultBufferSize(width, height);
    }
    synchronized (lock) {
      if (this.surfaceTexture == null && surfaceTexture != null && width > 0 && height > 0) {
        this.surfaceTexture = surfaceTexture;
      }
      this.width = width;
      this.height = height;
      this.sizeChanged = true;
      this.requestRender = true;
      lock.notifyAll();
    }
  }

  @Override
  @UiThread
  public boolean onSurfaceTextureDestroyed(SurfaceTexture surfaceTexture) {
    releasePresentation(false);
    synchronized (lock) {
      if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && gatedSurfaceTexture != null) {
        gatedSurfaceTexture.setOnFirstListenerCaptured(null);
        gatedSurfaceTexture.setOnListenerDetached(null);
        gatedSurfaceTexture.markTextureUpdated();
        gatedSurfaceTexture = null;
      }
      this.surfaceTexture = null;
      this.destroySurface = true;
      this.requestRender = false;
      lock.notifyAll();

      while (this.hasNativeSurface && !this.exited) {
        try {
          lock.wait();
        } catch (InterruptedException ex) {
          Thread.currentThread().interrupt();
        }
      }
    }
    return true;
  }

  @Override
  @UiThread
  public void onSurfaceTextureUpdated(SurfaceTexture surfaceTexture) {
    synchronized (lock) {
      if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && gatedSurfaceTexture != null) {
        gatedSurfaceTexture.markTextureUpdated();
      }
    }
  }

  // Presentation control hooks (default no-op for non-GL backends such as Vulkan/WebGPU, A13)

  @UiThread
  void holdPresentation() {
    // Implemented by GLTextureViewRenderThread
  }

  @UiThread
  void returnToPresentationHold() {
    // Implemented by GLTextureViewRenderThread
  }

  @UiThread
  void armRevealSwap(long armedGen, @NonNull MapView.RevealSwapListener listener) {
    // Implemented by GLTextureViewRenderThread
  }

  @UiThread
  boolean flushRevealToTextureView() {
    return false;
  }

  void releasePresentation(boolean requestRepaint) {
    // Implemented by GLTextureViewRenderThread
  }

  @UiThread
  boolean isPresentationGateCaptured() {
    return false;
  }

  // MapRenderer delegate methods

  /**
   * May be called from any thread
   */
  void requestRender() {
    synchronized (lock) {
      requestRender = true;
      lock.notifyAll();
    }
  }

  /**
   * May be called from any thread
   */
  void queueEvent(@NonNull Runnable runnable) {
    if (runnable == null) {
      throw new IllegalArgumentException("runnable must not be null");
    }
    synchronized (lock) {
      eventQueue.add(runnable);
      lock.notifyAll();
    }
  }

  /**
   * Wait for the queue to be empty.
   * @return The number of items remaining in the queue
   */
  @UiThread
  void waitForEmpty() {
    synchronized (lock) {
      // Wait for the queue to be empty
      while (!this.eventQueue.isEmpty()) {
        try {
          lock.wait(0);
        } catch (InterruptedException ex) {
          Thread.currentThread().interrupt();
        }
      }
    }
  }

  @UiThread
  void onPause() {
    releasePresentation(false);
    synchronized (lock) {
      this.paused = true;
      lock.notifyAll();
    }
  }

  @UiThread
  void onResume() {
    synchronized (lock) {
      this.paused = false;
      lock.notifyAll();
    }
  }

  @UiThread
  void onDestroy() {
    releasePresentation(false);
    synchronized (lock) {
      this.shouldExit = true;
      lock.notifyAll();

      // Wait for the thread to exit
      while (!this.exited) {
        try {
          lock.wait();
        } catch (InterruptedException ex) {
          Thread.currentThread().interrupt();
        }
      }
    }
  }
}
