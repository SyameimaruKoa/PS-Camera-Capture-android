package com.syameimarukoa.pscam_recorder

import android.content.ComponentName
import android.content.Intent
import android.content.ServiceConnection
import android.graphics.Color
import android.os.Build
import android.os.Bundle
import android.os.IBinder
import android.view.Display
import android.view.Gravity
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.TextView
import androidx.appcompat.app.AppCompatActivity
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import com.topjohnwu.superuser.ipc.RootService

class PreviewActivity : AppCompatActivity() {

    private var captureService: ICaptureService? = null
    private var previewMode = 0
    private lateinit var surfaceView: SurfaceView
    private lateinit var modeLabel: TextView

    private val connection = object : ServiceConnection {
        override fun onServiceConnected(name: ComponentName?, service: IBinder?) {
            captureService = ICaptureService.Stub.asInterface(service)
            applyPreview()
        }

        override fun onServiceDisconnected(name: ComponentName?) {
            captureService = null
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        WindowCompat.setDecorFitsSystemWindows(window, false)
        WindowInsetsControllerCompat(window, window.decorView).apply {
            hide(WindowInsetsCompat.Type.systemBars())
            systemBarsBehavior =
                WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        }

        val root = FrameLayout(this)
        surfaceView = SurfaceView(this)
        modeLabel = TextView(this).apply {
            textSize = 18f
            setTextColor(Color.WHITE)
            setBackgroundColor(0x80000000.toInt())
            setPadding(24, 12, 24, 12)
        }
        root.addView(surfaceView)
        val labelParams = FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT,
            FrameLayout.LayoutParams.WRAP_CONTENT
        )
        labelParams.gravity = Gravity.TOP or Gravity.START
        modeLabel.layoutParams = labelParams
        root.addView(modeLabel)
        setContentView(root)

        surfaceView.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(holder: SurfaceHolder) {
                val targetRate = minOf(120f, display()?.refreshRate ?: 60f)
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                    holder.surface.setFrameRate(
                        targetRate, Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE
                    )
                }
                applyPreview()
            }

            override fun surfaceChanged(
                holder: SurfaceHolder, format: Int, width: Int, height: Int
            ) {
                updateLayout()
            }

            override fun surfaceDestroyed(holder: SurfaceHolder) = Unit
        })

        surfaceView.setOnClickListener {
            previewMode = (previewMode + 1) % 3
            applyPreview()
            updateLayout()
        }

        updateLayout()
        RootService.bind(Intent(this, RootCaptureService::class.java), connection)
    }

    private fun display(): Display? =
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window.decorView.display
        } else {
            @Suppress("DEPRECATION")
            (getSystemService(WINDOW_SERVICE) as WindowManager).defaultDisplay
        }

    private fun applyPreview() {
        val service = captureService ?: return
        modeLabel.text = when (previewMode) {
            1 -> "左目"
            2 -> "右目"
            else -> "SBS"
        }
        val surface = surfaceView.holder.surface
        Thread {
            service.setPreviewMode(previewMode, true)
            service.setPreviewSurface(surface)
        }.start()
    }

    private fun updateLayout() {
        val screen = display() ?: return
        val metrics = android.util.DisplayMetrics()
        @Suppress("DEPRECATION")
        screen.getRealMetrics(metrics)
        val aspect = if (previewMode == 0) 3.2f else 1.6f
        var width = metrics.widthPixels
        var height = (width / aspect).toInt()
        if (height > metrics.heightPixels) {
            height = metrics.heightPixels
            width = (height * aspect).toInt()
        }
        val params = FrameLayout.LayoutParams(width, height)
        params.gravity = Gravity.CENTER
        surfaceView.layoutParams = params
    }

    override fun onDestroy() {
        RootService.unbind(connection)
        super.onDestroy()
    }
}
