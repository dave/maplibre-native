package org.maplibre.android.maps.renderer.textureview;

import android.graphics.SurfaceTexture;
import android.os.Handler;
import android.os.Looper;

import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.robolectric.RobolectricTestRunner;
import org.robolectric.Shadows;
import org.robolectric.annotation.Config;

import java.time.Duration;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertSame;
import static org.junit.Assert.assertTrue;

@RunWith(RobolectricTestRunner.class)
@Config(sdk = 33)
public class GatedSurfaceTextureTest {

  private Handler mainHandler;
  private GatedSurfaceTexture gated;

  @Before
  public void setUp() {
    mainHandler = new Handler(Looper.getMainLooper());
    gated = new GatedSurfaceTexture(false, mainHandler);
  }

  @After
  public void tearDown() {
    gated.release();
  }

  @Test
  public void passThroughForwardsAndTracksLiveFramePending() {
    AtomicInteger firstCapturedCount = new AtomicInteger();
    AtomicInteger forwardedCount = new AtomicInteger();
    AtomicReference<SurfaceTexture> forwardedTexture = new AtomicReference<>();

    gated.setOnFirstListenerCaptured(firstCapturedCount::incrementAndGet);
    assertFalse(gated.isListenerCaptured());

    gated.setOnFrameAvailableListener(st -> {
      forwardedCount.incrementAndGet();
      forwardedTexture.set(st);
    });

    assertTrue(gated.isListenerCaptured());
    assertEquals(1, firstCapturedCount.get());
    assertEquals(GatedSurfaceTexture.GateState.PASS_THROUGH, gated.getGateState());
    assertFalse(gated.isLiveFramePending());

    gated.handleFrameAvailable(gated);

    assertEquals(1, forwardedCount.get());
    assertSame(gated, forwardedTexture.get());
    assertTrue(gated.isLiveFramePending());

    gated.markTextureUpdated();
    assertFalse(gated.isLiveFramePending());
  }

  @Test
  public void oneArgAndTwoArgOverloadsDoNotRecurseAndNullListenerReleasesCleanly() {
    AtomicInteger firstCapturedCount = new AtomicInteger();
    AtomicInteger detachedCount = new AtomicInteger();
    AtomicInteger forwardedCount = new AtomicInteger();
    AtomicInteger timeoutCount = new AtomicInteger();

    gated.setOnFirstListenerCaptured(firstCapturedCount::incrementAndGet);
    gated.setOnListenerDetached(detachedCount::incrementAndGet);

    // 1-arg delegates to 2-arg without virtual-dispatch recursion (A9).
    gated.setOnFrameAvailableListener(st -> forwardedCount.incrementAndGet());
    assertTrue(gated.isListenerCaptured());
    assertEquals(1, firstCapturedCount.get());

    // 2-arg re-registration does not recurse or re-fire onFirstListenerCaptured.
    gated.setOnFrameAvailableListener(st -> forwardedCount.incrementAndGet(), mainHandler);
    assertTrue(gated.isListenerCaptured());
    assertEquals(1, firstCapturedCount.get());

    // Arm gate, then detach listener with null (TextureView.onVisibilityChanged(INVISIBLE)).
    gated.armRevealGate(250L, null, timeoutCount::incrementAndGet);
    assertEquals(GatedSurfaceTexture.GateState.GATE_ARMED, gated.getGateState());

    gated.setOnFrameAvailableListener(null);

    assertFalse(gated.isListenerCaptured());
    assertEquals(1, detachedCount.get());
    assertEquals(GatedSurfaceTexture.GateState.PASS_THROUGH, gated.getGateState());
    assertFalse(gated.isLiveFramePending());

    // Stale native callback while detached must not NPE or forward.
    gated.handleFrameAvailable(gated);
    assertEquals(0, forwardedCount.get());

    // Cancelled timeout must not fire.
    Shadows.shadowOf(Looper.getMainLooper()).idleFor(Duration.ofMillis(300L));
    assertEquals(0, timeoutCount.get());

    // Re-attaching when visible restores capture without re-firing firstCaptured.
    gated.setOnFrameAvailableListener(st -> forwardedCount.incrementAndGet());
    assertTrue(gated.isListenerCaptured());
    assertEquals(1, firstCapturedCount.get());
  }

  @Test
  public void armInterceptAndFlushDeliversSynchronouslyAndCancelsTimeout() {
    AtomicInteger forwardedCount = new AtomicInteger();
    AtomicInteger interceptedCount = new AtomicInteger();
    AtomicInteger timeoutCount = new AtomicInteger();

    gated.setOnFrameAvailableListener(st -> forwardedCount.incrementAndGet());

    gated.armRevealGate(250L, interceptedCount::incrementAndGet, timeoutCount::incrementAndGet);
    assertEquals(GatedSurfaceTexture.GateState.GATE_ARMED, gated.getGateState());
    assertFalse(gated.flushRevealToTextureView());

    // Intercept the reveal frame before flushing.
    gated.handleFrameAvailable(gated);

    assertEquals(GatedSurfaceTexture.GateState.FRAME_INTERCEPTED, gated.getGateState());
    assertEquals(1, interceptedCount.get());
    assertEquals(0, forwardedCount.get());

    // Flush synchronously to TextureView on main thread.
    assertTrue(gated.flushRevealToTextureView());
    assertEquals(GatedSurfaceTexture.GateState.PASS_THROUGH, gated.getGateState());
    assertEquals(1, forwardedCount.get());
    assertTrue(gated.isLiveFramePending());

    // Second flush is a no-op.
    assertFalse(gated.flushRevealToTextureView());
    assertEquals(1, forwardedCount.get());

    // Timeout was cancelled by flush.
    Shadows.shadowOf(Looper.getMainLooper()).idleFor(Duration.ofMillis(300L));
    assertEquals(0, timeoutCount.get());
  }

  @Test
  public void releaseWhileGateArmedTransitionsToConsumeOneStaleEvent() {
    AtomicInteger forwardedCount = new AtomicInteger();
    AtomicInteger interceptedCount = new AtomicInteger();
    AtomicInteger timeoutCount = new AtomicInteger();

    gated.setOnFrameAvailableListener(st -> forwardedCount.incrementAndGet());
    gated.armRevealGate(250L, interceptedCount::incrementAndGet, timeoutCount::incrementAndGet);

    // Abort while still GATE_ARMED (A10).
    gated.releaseGateAndFlush();
    assertEquals(GatedSurfaceTexture.GateState.CONSUME_ONE_STALE_EVENT, gated.getGateState());

    // Idempotent second release.
    gated.releaseGateAndFlush();
    assertEquals(GatedSurfaceTexture.GateState.CONSUME_ONE_STALE_EVENT, gated.getGateState());

    // Delayed native event is swallowed instead of forwarding.
    gated.handleFrameAvailable(gated);
    assertEquals(0, forwardedCount.get());
    assertEquals(0, interceptedCount.get());
    assertEquals(GatedSurfaceTexture.GateState.PASS_THROUGH, gated.getGateState());

    // Subsequent live frame passes through normally.
    gated.handleFrameAvailable(gated);
    assertEquals(1, forwardedCount.get());

    // Cancelled timeout must not fire.
    Shadows.shadowOf(Looper.getMainLooper()).idleFor(Duration.ofMillis(300L));
    assertEquals(0, timeoutCount.get());
  }

  @Test
  public void offMainThreadReleaseGateAndFlushMarshalsToMainThread() throws InterruptedException {
    AtomicInteger forwardedCount = new AtomicInteger();
    AtomicBoolean ranOnMainThread = new AtomicBoolean(false);
    AtomicInteger timeoutCount = new AtomicInteger();

    gated.setOnFrameAvailableListener(st -> {
      forwardedCount.incrementAndGet();
      ranOnMainThread.set(Looper.getMainLooper().isCurrentThread());
    });

    gated.armRevealGate(250L, null, timeoutCount::incrementAndGet);
    gated.handleFrameAvailable(gated);
    assertEquals(GatedSurfaceTexture.GateState.FRAME_INTERCEPTED, gated.getGateState());

    CountDownLatch workerDone = new CountDownLatch(1);
    Thread worker = new Thread(() -> {
      gated.releaseGateAndFlush();
      workerDone.countDown();
    });
    worker.start();
    assertTrue(workerDone.await(5L, TimeUnit.SECONDS));

    // Must not have executed on the worker thread (A6).
    assertEquals(0, forwardedCount.get());
    assertEquals(GatedSurfaceTexture.GateState.PASS_THROUGH, gated.getGateState());

    // Draining main Looper delivers on main thread.
    Shadows.shadowOf(Looper.getMainLooper()).idle();
    assertEquals(1, forwardedCount.get());
    assertTrue(ranOnMainThread.get());

    // Timeout was cancelled.
    Shadows.shadowOf(Looper.getMainLooper()).idleFor(Duration.ofMillis(300L));
    assertEquals(0, timeoutCount.get());
  }

  @Test
  public void gateTimeoutWhileArmedAutoReleasesToConsumeOneStaleEvent() {
    AtomicInteger forwardedCount = new AtomicInteger();
    AtomicInteger timeoutCount = new AtomicInteger();

    gated.setOnFrameAvailableListener(st -> forwardedCount.incrementAndGet());
    gated.armRevealGate(250L, null, timeoutCount::incrementAndGet);

    Shadows.shadowOf(Looper.getMainLooper()).idleFor(Duration.ofMillis(250L));

    assertEquals(1, timeoutCount.get());
    assertEquals(GatedSurfaceTexture.GateState.CONSUME_ONE_STALE_EVENT, gated.getGateState());
    assertEquals(0, forwardedCount.get());

    // One stale event is swallowed; next passes through.
    gated.handleFrameAvailable(gated);
    assertEquals(0, forwardedCount.get());
    assertEquals(GatedSurfaceTexture.GateState.PASS_THROUGH, gated.getGateState());

    gated.handleFrameAvailable(gated);
    assertEquals(1, forwardedCount.get());
  }

  @Test
  public void gateTimeoutWhileInterceptedAutoFlushesAndNotifies() {
    AtomicInteger forwardedCount = new AtomicInteger();
    AtomicInteger interceptedCount = new AtomicInteger();
    AtomicInteger timeoutCount = new AtomicInteger();

    gated.setOnFrameAvailableListener(st -> forwardedCount.incrementAndGet());
    gated.armRevealGate(250L, interceptedCount::incrementAndGet, timeoutCount::incrementAndGet);

    gated.handleFrameAvailable(gated);
    assertEquals(1, interceptedCount.get());
    assertEquals(0, forwardedCount.get());

    Shadows.shadowOf(Looper.getMainLooper()).idleFor(Duration.ofMillis(250L));

    assertEquals(1, timeoutCount.get());
    assertEquals(1, forwardedCount.get());
    assertEquals(GatedSurfaceTexture.GateState.PASS_THROUGH, gated.getGateState());
  }

  @Test
  public void clearLiveFramePendingResetsFlagAfterFlush() {
    AtomicInteger forwardedCount = new AtomicInteger();
    gated.setOnFrameAvailableListener(st -> forwardedCount.incrementAndGet());
    gated.armRevealGate(250L, null, null);
    gated.handleFrameAvailable(gated);
    assertTrue(gated.flushRevealToTextureView());
    assertTrue(gated.isLiveFramePending());

    gated.clearLiveFramePending();
    assertFalse(gated.isLiveFramePending());
  }
}
