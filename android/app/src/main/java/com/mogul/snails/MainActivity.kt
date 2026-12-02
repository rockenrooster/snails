package com.mogul.snails

import android.app.Activity
import android.content.res.AssetManager
import android.graphics.Color
import android.hardware.display.DisplayManager
import android.media.AudioAttributes
import android.media.AudioFocusRequest
import android.media.AudioManager
import android.os.Build
import android.os.Bundle
import android.view.Gravity
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.ViewGroup
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.TextView

/** JNI entry points (app/src/main/cpp/android_main.cpp). */
object Native {
    init {
        System.loadLibrary("snails")
    }

    /** Starts the engine thread; returns an error message, or null on success. */
    external fun create(activity: MainActivity, assets: AssetManager, saveDir: String): String?
    external fun setSurface(surface: Surface?)
    /** Display rotation (Surface.ROTATION_*), so the screen can be written pre-rotated. */
    external fun setRotation(rotation: Int)
    external fun resume()
    external fun pause()
    external fun destroy()
    /** Palm pen event in 480x320 screen coordinates: 1 down, 2 up, 4 move. */
    external fun pen(x: Int, y: Int, kind: Int)
    /** Game key (1 up, 2 down, 3 left, 4 right, 5 select, 7..10 hard buttons). */
    external fun key(key: Int, down: Boolean)
    external fun setMuted(muted: Boolean)
}

/**
 * The whole UI is one SurfaceView with a fixed 480x320 buffer: the engine writes the Palm
 * screen into it and the compositor scales it to a 3:2 area inside the safe insets.
 */
class MainActivity : Activity(), SurfaceHolder.Callback {
    private lateinit var surface: SurfaceView
    private lateinit var message: TextView
    private var started = false
    private var penId = -1
    private val audioManager by lazy { getSystemService(AUDIO_SERVICE) as AudioManager }
    private var focus: AudioFocusRequest? = null

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        surface = object : SurfaceView(this) {
            override fun onMeasure(widthSpec: Int, heightSpec: Int) {
                val w = MeasureSpec.getSize(widthSpec)
                val h = MeasureSpec.getSize(heightSpec)
                if (w * HEIGHT <= h * WIDTH) setMeasuredDimension(w, w * HEIGHT / WIDTH)
                else setMeasuredDimension(h * WIDTH / HEIGHT, h)
            }
        }
        message = TextView(this).apply {
            setTextColor(Color.WHITE)
            textSize = 16f
            gravity = Gravity.CENTER
            visibility = View.GONE
        }
        val root = FrameLayout(this).apply {
            setBackgroundColor(Color.BLACK)
            addView(surface, FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.CENTER))
            addView(message, FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT))
        }
        setContentView(root)
        applySafeInsets(root)
        hideSystemUi()
        surface.holder.setFixedSize(WIDTH, HEIGHT)
        surface.holder.addCallback(this)
        surface.setOnTouchListener { v, e -> onTouch(v, e) }
        val error = Native.create(this, assets, filesDir.absolutePath)
        started = error == null
        if (error != null) showMessage(error)
    }

    /** Keeps the screen (top HUD included) clear of cutouts and system bars. */
    private fun applySafeInsets(root: FrameLayout) {
        root.setOnApplyWindowInsetsListener { v, insets ->
            val density = resources.displayMetrics.density
            val margin = (8 * density).toInt()
            val cut = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) insets.displayCutout else null
            @Suppress("DEPRECATION")
            v.setPadding(
                maxOf(insets.stableInsetLeft, cut?.safeInsetLeft ?: 0) + margin,
                maxOf(insets.stableInsetTop, cut?.safeInsetTop ?: 0) + margin,
                maxOf(insets.stableInsetRight, cut?.safeInsetRight ?: 0) + margin,
                maxOf(insets.stableInsetBottom, cut?.safeInsetBottom ?: 0) + margin)
            insets
        }
        root.requestApplyInsets()
    }

    @Suppress("DEPRECATION")
    private fun hideSystemUi() {
        window.decorView.systemUiVisibility = (View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY or
            View.SYSTEM_UI_FLAG_FULLSCREEN or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or
            View.SYSTEM_UI_FLAG_LAYOUT_STABLE)
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) hideSystemUi()
    }

    override fun surfaceCreated(holder: SurfaceHolder) = Unit
    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        if (started) {
            Native.setRotation(displayRotation())
            Native.setSurface(holder.surface)
        }
    }

    @Suppress("DEPRECATION")
    private fun displayRotation(): Int =
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) display?.rotation ?: 0
        else windowManager.defaultDisplay.rotation

    // A 180-degree turn (landscape <-> reverse landscape) changes no configuration: listen for it.
    private val displayListener = object : DisplayManager.DisplayListener {
        override fun onDisplayAdded(displayId: Int) = Unit
        override fun onDisplayRemoved(displayId: Int) = Unit
        override fun onDisplayChanged(displayId: Int) {
            if (started) Native.setRotation(displayRotation())
        }
    }
    override fun surfaceDestroyed(holder: SurfaceHolder) {
        if (started) Native.setSurface(null)
    }

    override fun onResume() {
        super.onResume()
        (getSystemService(DISPLAY_SERVICE) as DisplayManager).registerDisplayListener(displayListener, null)
        if (started) Native.setRotation(displayRotation())
        hideSystemUi()
        requestAudioFocus()
        if (started) Native.resume()
    }

    override fun onPause() {
        (getSystemService(DISPLAY_SERVICE) as DisplayManager).unregisterDisplayListener(displayListener)
        if (started) Native.pause()
        abandonAudioFocus()
        super.onPause()
    }

    override fun onDestroy() {
        if (started) {
            Native.destroy()
            started = false
        }
        super.onDestroy()
    }

    // The Palm had no back key: leave the game running in the background, like Home.
    @Deprecated("Deprecated in Java")
    override fun onBackPressed() {
        moveTaskToBack(true)
    }

    private fun onTouch(v: View, e: MotionEvent): Boolean {
        if (!started) return true
        fun send(index: Int, kind: Int) {
            val x = (e.getX(index) * WIDTH / v.width).toInt()
            val y = (e.getY(index) * HEIGHT / v.height).toInt()
            Native.pen(x, y, kind)
        }
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                penId = e.getPointerId(0)
                send(0, PEN_DOWN)
            }
            MotionEvent.ACTION_MOVE -> {
                val i = e.findPointerIndex(penId)
                if (i >= 0) send(i, PEN_MOVE)
            }
            MotionEvent.ACTION_POINTER_UP -> {
                if (e.getPointerId(e.actionIndex) == penId) {
                    send(e.actionIndex, PEN_UP)
                    penId = -1
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                val i = e.findPointerIndex(penId)
                if (i >= 0) send(i, PEN_UP)
                penId = -1
            }
        }
        return true
    }

    private fun gameKey(keyCode: Int): Int = when (keyCode) {
        KeyEvent.KEYCODE_DPAD_UP, KeyEvent.KEYCODE_W -> 1
        KeyEvent.KEYCODE_DPAD_DOWN, KeyEvent.KEYCODE_S -> 2
        KeyEvent.KEYCODE_DPAD_LEFT, KeyEvent.KEYCODE_A -> 3
        KeyEvent.KEYCODE_DPAD_RIGHT, KeyEvent.KEYCODE_D -> 4
        KeyEvent.KEYCODE_DPAD_CENTER, KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_SPACE,
        KeyEvent.KEYCODE_BUTTON_A -> 5
        KeyEvent.KEYCODE_BUTTON_X, KeyEvent.KEYCODE_1 -> 7
        KeyEvent.KEYCODE_BUTTON_Y, KeyEvent.KEYCODE_2 -> 8
        KeyEvent.KEYCODE_BUTTON_L1, KeyEvent.KEYCODE_3 -> 9
        KeyEvent.KEYCODE_BUTTON_R1, KeyEvent.KEYCODE_4 -> 10
        else -> 0
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean {
        val k = gameKey(keyCode)
        if (k == 0 || !started) return super.onKeyDown(keyCode, event)
        if (event.repeatCount == 0) Native.key(k, true)
        return true
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean {
        val k = gameKey(keyCode)
        if (k == 0 || !started) return super.onKeyUp(keyCode, event)
        Native.key(k, false)
        return true
    }

    private fun requestAudioFocus() {
        val req = focus ?: AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
            .setAudioAttributes(AudioAttributes.Builder()
                .setUsage(AudioAttributes.USAGE_GAME)
                .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC).build())
            .setOnAudioFocusChangeListener { change ->
                if (started) Native.setMuted(change != AudioManager.AUDIOFOCUS_GAIN)
            }
            .build().also { focus = it }
        val granted = audioManager.requestAudioFocus(req) == AudioManager.AUDIOFOCUS_REQUEST_GRANTED
        if (started) Native.setMuted(!granted)
    }

    private fun abandonAudioFocus() {
        focus?.let { audioManager.abandonAudioFocusRequest(it) }
    }

    private fun showMessage(text: String) {
        message.text = text
        message.visibility = View.VISIBLE
    }

    /** Called by the engine thread when the game's own Exit was chosen. */
    @Suppress("unused")
    fun onGameQuit() = runOnUiThread { finishAndRemoveTask() }

    /** Called by the engine thread if the engine stops with an error. */
    @Suppress("unused")
    fun onGameError(text: String) = runOnUiThread { showMessage("Snails stopped: $text") }

    companion object {
        const val WIDTH = 480
        const val HEIGHT = 320
        const val PEN_DOWN = 1
        const val PEN_UP = 2
        const val PEN_MOVE = 4
    }
}
