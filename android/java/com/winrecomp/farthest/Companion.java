package com.winrecomp.farthest;

/** Native side of the companion display (src/companion_jni.cpp). */
final class Companion {
    private Companion() { }
    /** "serial\ttext" entries newer than {@code after}, oldest first. */
    static native String[] nativeLines(long after);
    /** >0: WM_COMMAND id; -1 click, -2 right click, -3/-4 skip on/off; below -1000000: click at (x,y). */
    static native void nativeAction(int action);
    /** Gamepad Select presses since the last call (switch to the next tab). */
    static native int nativeTakeTabRequests();
}
