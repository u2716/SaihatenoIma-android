package com.winrecomp.farthest;

import android.app.NativeActivity;
import android.content.Context;
import android.hardware.display.DisplayManager;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Display;

/**
 * NativeActivity running the recompiled game on the main display, plus the
 * companion Presentation on a secondary display (AYN Thor lower screen).
 */
public class MainActivity extends NativeActivity {
    static final String TAG = "WinRecomp";
    static { System.loadLibrary("farthest"); }

    private CompanionPresentation presentation;
    private DisplayManager displays;
    private boolean resumed;

    private final DisplayManager.DisplayListener listener = new DisplayManager.DisplayListener() {
        @Override public void onDisplayAdded(int id) { if (resumed) showPresentation(); }
        @Override public void onDisplayRemoved(int id) {
            if (presentation != null && presentation.getDisplay().getDisplayId() == id) dismissPresentation();
        }
        @Override public void onDisplayChanged(int id) { }
    };

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        displays = (DisplayManager) getSystemService(Context.DISPLAY_SERVICE);
        displays.registerDisplayListener(listener, new Handler(Looper.getMainLooper()));
    }

    @Override protected void onResume() { super.onResume(); resumed = true; showPresentation(); }
    @Override protected void onPause() { resumed = false; dismissPresentation(); super.onPause(); }
    @Override protected void onDestroy() { displays.unregisterDisplayListener(listener); dismissPresentation(); super.onDestroy(); }

    private Display companionDisplay() {
        Display own = getWindowManager().getDefaultDisplay();
        int ownId = own != null ? own.getDisplayId() : Display.DEFAULT_DISPLAY;
        for (Display d : displays.getDisplays(DisplayManager.DISPLAY_CATEGORY_PRESENTATION)) {
            if (d.getDisplayId() != ownId && (d.getFlags() & Display.FLAG_PRIVATE) == 0) return d;
        }
        return null;
    }

    private void showPresentation() {
        if (presentation != null) return;
        Display d = companionDisplay();
        if (d == null) return;
        try {
            presentation = new CompanionPresentation(this, d);
            presentation.show();
            Log.i(TAG, "companion on display " + d.getDisplayId());
        } catch (RuntimeException e) {
            Log.w(TAG, "companion presentation failed", e);
            presentation = null;
        }
    }

    private void dismissPresentation() {
        if (presentation != null) { presentation.dismiss(); presentation = null; }
    }
}
