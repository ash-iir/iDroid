package dev.idroid.panel;

import android.view.Surface;

/**
 * The panel's pictures with no copy (app/jni/display.c, kernel/display_link.h): the buffers the
 * GPU drew them into, set on a layer over the panel's view. Where the device or the system
 * has none of it (no library, Android before 10), nothing here does anything and the panel
 * shows the frames the panel link brings.
 */
final class DisplayLink {
    /** Whether this device has it. */
    static final boolean LOADED = load();

    private static boolean load() {
        try {
            System.loadLibrary("idroidpanel");
            return true;
        } catch (Throwable t) {
            return false;
        }
    }

    /** The surface the layer lies on, or null when there is none. */
    static void surface(Surface surface) {
        if (LOADED) setSurface(surface);
    }

    /** The panel's rectangle on that surface, and whether the panel is on. */
    static void panel(int left, int top, int width, int height, boolean on) {
        if (LOADED) setPanel(left, top, width, height, on);
    }

    /** How much the layer shows, from 0 (hidden: what is under it shows) to 1. */
    static void alpha(float alpha) {
        if (LOADED) setAlpha(alpha);
    }

    /** How many frames the layer has been given, all told (0 where there is no layer). */
    static long frames() {
        return LOADED ? frameCount() : 0;
    }

    /**
     * The view under the layer has a newer picture than the layer (one the panel link brought,
     * which the GPU's host does not show): the layer steps aside until the host's next frame.
     */
    static void uncover() {
        if (LOADED) uncoverLayer();
    }

    /** How many pictures a second the layer gets at most: what it asks the screen to refresh at. */
    static void frameRate(float hz) {
        if (LOADED) setFrameRate(hz);
    }

    private static native void setSurface(Surface surface);

    private static native void setFrameRate(float hz);

    private static native void setAlpha(float alpha);

    private static native long frameCount();

    private static native void uncoverLayer();

    private static native void setPanel(int left, int top, int width, int height, boolean on);

    private DisplayLink() {}
}
