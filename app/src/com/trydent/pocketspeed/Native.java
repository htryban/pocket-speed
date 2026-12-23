package com.trydent.pocketspeed;

/** JNI bridge to libpocketspeed.so (app/jni/pocketspeed.c). */
final class Native {
    private Native() {}

    /** Sets the speed multiplier; Unity picks it up on its next Time call. */
    static native void setSpeed(float speed);

    /** Whether Unity's Time.timeScale calls were wrapped (i.e. the speed can take effect). */
    static native boolean isActive();

    /** Logs the current state to logcat (tag PocketSpeed). */
    static native void dump();

    /** Research: writes a listing of every il2cpp class to {@code path}. Call off the main thread. */
    static native void dumpIl2cpp(String path);

    /** Dark mode on/off: darkens the game's light backgrounds and panels (applied on Unity's main thread). */
    static native void setDark(boolean on);

    /** Research: writes the UI color palettes and live UI graphics to {@code path} on Unity's next frame. */
    static native void dumpUi(String path);

    /** Dumps the UI to numbered files once an object with this name appears (research). */
    static native void watchUi(String name, String path);

    /** Overrides a 3D material property: "object|property|r,g,b,a" (research). */
    static native void tweakMaterial(String request);

    /** Shows or hides every UI object with this name while dark mode is on (research). */
    static native void showUi(String name, boolean on);

    /** Battle reveal on/off (solo battles against the CPU only). */
    static native void setReveal(boolean on);

    /** Solo-battle frames seen so far; stops changing when no solo battle is running. */
    static native int revealFrames();

    /** Latest battle state: lines "deck", "cpu", "cpudeck", each followed by tab-separated card names. */
    static native String revealText();
}
