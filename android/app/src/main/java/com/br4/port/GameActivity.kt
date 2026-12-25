package com.br4.port

import android.app.NativeActivity
import android.graphics.PixelFormat
import android.hardware.input.InputManager
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.ParcelFileDescriptor
import android.os.Process
import android.system.Os
import android.view.InputDevice
import android.view.View
import android.view.WindowInsets
import android.view.WindowManager
import java.io.File

/**
 * The game: raylib's NativeActivity running the recompiled Bloody Roar 4 (libps2EntryRunner.so), in its own process.
 * Everything the native side needs is handed over as environment variables before the library starts.
 */
class GameActivity : NativeActivity() {
    companion object {
        init {
            // NativeActivity dlopens the library itself; loading it here too registers nativeSetInsets for JNI.
            System.loadLibrary("ps2EntryRunner")
        }

        @JvmStatic external fun nativeSetInsets(left: Int, top: Int, right: Int, bottom: Int)
        @JvmStatic external fun nativeSetButtons(mask: Int)
        /** Running totals: 0 different pictures shown, 2 Back presses. */
        @JvmStatic external fun nativeCounter(which: Int): Int
    }

    private var iso: ParcelFileDescriptor? = null

    override fun onCreate(savedInstanceState: Bundle?) {
        val prefs = getSharedPreferences("br4", MODE_PRIVATE)
        val isoUri = prefs.getString("iso", null)
        if (isoUri != null) {
            iso = try { contentResolver.openFileDescriptor(Uri.parse(isoUri), "r") } catch (e: Exception) { null }
        }
        iso?.let { Os.setenv("PS2X_CD_IMAGE", "/proc/self/fd/${it.fd}", true) }
        Os.setenv("PS2X_BOOT_ELF", IsoDisc.elfFile(this).absolutePath, true)
        Os.setenv("PS2X_PAD_ANALOG", "1", true)
        Os.setenv("PS2X_BR4_WIDESCREEN", if (prefs.getBoolean("wide", true)) "1" else "0", true)
        val smooth = prefs.getBoolean("fps120", true)
        Os.setenv("PS2X_FPS120", if (smooth) "1" else "0", true)
        Os.setenv("PS2X_TOUCH", "0", true) // the native side's plain controls; PadOverlay replaces them

        Os.setenv("PS2X_MC_ROOT", File(filesDir, "mc0").apply { mkdirs() }.absolutePath, true)

        // for tests: NAME=value lines in Android/data/com.br4.port/files/env.txt
        getExternalFilesDir(null)?.let { d ->
            val f = File(d, "env.txt")
            if (f.isFile) f.forEachLine { l -> val k = l.indexOf('='); if (k > 0) Os.setenv(l.substring(0, k).trim(), l.substring(k + 1).trim(), true) }
        }

        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        if (Build.VERSION.SDK_INT >= 28) {
            window.attributes = window.attributes.apply {
                layoutInDisplayCutoutMode = if (Build.VERSION.SDK_INT >= 30)
                    WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS
                else WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
            }
        }
        if (smooth) {
            // the fastest mode of the screen at its current size
            @Suppress("DEPRECATION") val d = windowManager.defaultDisplay
            val m = d.mode
            val best = d.supportedModes.filter { it.physicalWidth == m.physicalWidth && it.physicalHeight == m.physicalHeight && it.refreshRate < 125f }.maxByOrNull { it.refreshRate }
            if (best != null) window.attributes = window.attributes.apply { preferredDisplayModeId = best.modeId; preferredRefreshRate = best.refreshRate }
        }
        super.onCreate(savedInstanceState)
        hideSystemBars()
        // The Back swipe comes straight here; as a key it is pressed and let go between two frames and the game can miss it.
        if (Build.VERSION.SDK_INT >= 33)
            onBackInvokedDispatcher.registerOnBackInvokedCallback(android.window.OnBackInvokedDispatcher.PRIORITY_DEFAULT) { showMenu() }
        (getSystemService(INPUT_SERVICE) as InputManager).registerInputDeviceListener(padListener, null)
        window.decorView.setOnApplyWindowInsetsListener { v, insets -> sendInsets(insets); v.onApplyWindowInsets(insets) }
    }

    /** Safe area for the picture: the notch / punch hole and rounded corners. */
    private fun sendInsets(insets: WindowInsets) {
        val s = safeInsets(insets)
        try { nativeSetInsets(s[0], s[1], s[2], s[3]) } catch (_: UnsatisfiedLinkError) {}
    }

    // ---- on-screen controls: a transparent window over the native surface ------------------------------------------
    private var overlay: PadOverlay? = null
    private val padListener = object : InputManager.InputDeviceListener {
        override fun onInputDeviceAdded(id: Int) = updateOverlay()
        override fun onInputDeviceRemoved(id: Int) = updateOverlay()
        override fun onInputDeviceChanged(id: Int) = updateOverlay()
    }

    private fun gamepadConnected() = InputDevice.getDeviceIds().any { id ->
        val d = InputDevice.getDevice(id)
        d != null && !d.isVirtual && d.isExternal29() &&
            (d.supportsSource(InputDevice.SOURCE_GAMEPAD) || d.supportsSource(InputDevice.SOURCE_JOYSTICK)) // simple pads only say "joystick"
    }
    private fun InputDevice.isExternal29() = Build.VERSION.SDK_INT < 29 || isExternal

    /** Hidden while a gamepad is connected. */
    private fun updateOverlay() {
        val hide = gamepadConnected()
        if (hide) try { nativeSetButtons(0) } catch (_: UnsatisfiedLinkError) {}
        overlay?.pad?.visibility = if (hide) View.GONE else View.VISIBLE
    }

    private fun addOverlay() {
        if (overlay != null || isFinishing) return
        val token = window.decorView.windowToken ?: return
        val o = PadOverlay(this, PadLayout(this), true, { b -> try { nativeSetButtons(b) } catch (_: UnsatisfiedLinkError) {} })
        val lp = WindowManager.LayoutParams(
            WindowManager.LayoutParams.MATCH_PARENT, WindowManager.LayoutParams.MATCH_PARENT, WindowManager.LayoutParams.TYPE_APPLICATION_PANEL,
            WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE or WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN or
                WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS or WindowManager.LayoutParams.FLAG_HARDWARE_ACCELERATED,
            PixelFormat.TRANSLUCENT)
        lp.token = token
        lp.layoutInDisplayCutoutMode = window.attributes.layoutInDisplayCutoutMode
        if (Build.VERSION.SDK_INT >= 30) lp.fitInsetsTypes = 0
        windowManager.addView(o, lp)
        overlay = o
        window.decorView.rootWindowInsets?.let { val s = safeInsets(it); o.setSafeArea(s[0], s[1], s[2], s[3]) }
        updateOverlay()
        lastBack = nativeCounter(2)
        o.onEdgeSwipe = { if (android.os.SystemClock.elapsedRealtime() - menuAt > 800) showMenu() }
        o.requestLayout()
        o.post(ticker)
    }

    // ---- FPS on the screen and the menu of the Back gesture ---------------------------------------------------------
    private var lastBack = 0
    private var lastShown = 0
    private var lastTime = 0L
    private val ticker = object : Runnable {
        override fun run() {
            val o = overlay ?: return
            val back = nativeCounter(2)
            if (back != lastBack) { lastBack = back; if (android.os.SystemClock.elapsedRealtime() - menuAt > 800) showMenu() }
            val now = android.os.SystemClock.elapsedRealtime()
            if (now - lastTime >= 1000) {
                val shown = nativeCounter(0); val s = (now - lastTime) / 1000f
                val on = getSharedPreferences("br4", MODE_PRIVATE).getBoolean("showFps", true)
                o.fps.visibility = if (on && lastTime != 0L) View.VISIBLE else View.GONE
                o.fps.text = "${Math.round((shown - lastShown) / s)} FPS"
                lastShown = shown; lastTime = now
            }
            o.postDelayed(this, 100)
        }
    }

    private var menuAt = 0L
    private fun showMenu() {
        menuAt = android.os.SystemClock.elapsedRealtime()
        val prefs = getSharedPreferences("br4", MODE_PRIVATE)
        val on = prefs.getBoolean("showFps", true)
        overlay?.openMenu(listOf(
            "Continuar jogando" to {},
            (if (on) "Esconder contador de FPS" else "Mostrar contador de FPS") to { prefs.edit().putBoolean("showFps", !on).apply(); lastTime = 0L },
            "Voltar para a tela inicial" to {
                startActivity(android.content.Intent(this, LauncherActivity::class.java).addFlags(android.content.Intent.FLAG_ACTIVITY_CLEAR_TOP or android.content.Intent.FLAG_ACTIVITY_SINGLE_TOP))
                finish()
            }))
    }

    private fun hideSystemBars() = hideBars(window)

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) { hideSystemBars(); addOverlay() }
    }

    override fun onDestroy() {
        (getSystemService(INPUT_SERVICE) as InputManager).unregisterInputDeviceListener(padListener)
        overlay?.let { try { windowManager.removeViewImmediate(it) } catch (_: Exception) {} }
        // The runtime is not made to be restarted inside one process, and NativeActivity's own onDestroy waits for the
        // game's thread, which does not end: "Jogar" would then open this stuck process. Only a save is waited for.
        val saving = File(filesDir, "mc0_saving")
        for (i in 0 until 40) { if (!saving.exists()) break; Thread.sleep(100) }
        Process.killProcess(Process.myPid())
    }
}
